#include "fastarm/cpu.h"

#include "compact.h"
#include "hook_scope.h"
#include "reference.h"
#include "translator.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <stdexcept>

namespace fastarm {
namespace {

// Instructions between two checks of the halt flag.
constexpr std::uint64_t kSliceInstructions = 1U << 18;
constexpr std::uint32_t kThumbBit = 1U << 5;  // of the CPSR
// What an entry in the jump cache has on top of one from the translator.
constexpr std::uint32_t kJumpCacheBytes = kJumpCacheSize * sizeof(JumpEntry);

const Kernel& SelectKernel(Backend backend) {
    switch (backend) {
#if FASTARM_HAS_ARM64_KERNEL
    case Backend::Arm64Threaded: return Arm64Kernel();
#endif
    case Backend::TailCall: return TailCallKernel();
    default: return GotoKernel();
    }
}

// Lets the C entry point reach the private Cpu::Impl. Context must stay the first base.
struct KernelOwner : Context {
    std::uint64_t* (*execute_slow)(KernelOwner* owner, std::uint64_t* op);
};

}  // namespace

struct Cpu::Impl : KernelOwner {
    Impl(AddressSpace& address_space, Host* host_hooks, CpuOptions cpu_options)
        : KernelOwner{}, memory(address_space), host(host_hooks), options(cpu_options),
          kernel(SelectKernel(options.backend)), instructions(options.instructions ? *options.instructions : memory),
          translator(instructions, kernel, options.code_cache_ops, stats) {
        execute_slow = [](KernelOwner* owner, std::uint64_t* op) { return static_cast<Impl*>(owner)->ExecuteSlow(op); };
        static_assert(AddressSpace::kMonitorSlots == 1 << FA_MONITOR_BITS);
        integer_divide = options.integer_divide;
        exclusive.versions = memory.monitor_.get();
        read_table = memory.ReadTable();
        write_table = memory.WriteTable();
        permissions = memory.permissions_.get();
        direct_base = &memory.direct_base_;
        jump_cache = translator.JumpCache();
        ops = translator.Ops();
        generation = memory.Generation();
        resume_pc = kNoResume;
        for (unsigned condition = 0; condition < 16; ++condition)
            conditions[condition] = static_cast<std::uint16_t>(ConditionMask(condition));
        ClearJumpCache();
    }

    void ClearJumpCache() {
        // A tag whose index bits name another slot can never match.
        for (std::size_t i = 0; i < kJumpCacheSize; ++i)
            jump_cache[i] = {i == 0 ? 4U : 0U, 0};
    }

    void ForgetJump(std::uint32_t pc) {
        const std::uint32_t index = JumpSlot(pc);
        if (jump_cache[index].pc == pc) jump_cache[index] = {index == 0 ? 4U : 0U, 0};
    }

    // Hooks run in the middle of a trace, so there the range has to wait until the kernel has been left.
    void Invalidate(std::uint64_t start, std::uint64_t end) {
        if (range_count < ranges.size()) ranges[range_count] = {start, end};
        ++range_count;
        if (!running) ApplyCodeChanges();  // what a hook left behind at the end of Run is still in the list
    }

    void ApplyCodeChanges() {
        if (range_count > ranges.size() || generation != memory.Generation()) {
            if (generation != memory.Generation()) exclusive.size = 0;
            translator.Flush();
            ClearJumpCache();
            generation = memory.Generation();
        } else {
            for (std::size_t i = 0; i < range_count; ++i) {
                for (const std::uint32_t pc : translator.Invalidate(ranges[i].start, ranges[i].end)) {
                    ForgetJump(pc);
                }
            }
        }
        range_count = 0;
    }

    [[nodiscard]] bool CodeChanged() const { return range_count != 0 || generation != memory.Generation(); }

    void Export() {
        std::memcpy(state.regs.data(), regs, sizeof(regs));
        state.regs[15] &= ~1U;
        state.cpsr = nzcv | ((regs[15] & 1) != 0 ? kThumbBit : 0);
    }

    void Import() {
        std::memcpy(regs, state.regs.data(), sizeof(regs));
        const bool thumb = (state.cpsr & kThumbBit) != 0;
        regs[15] = (regs[15] & ~1U) | (thumb ? 1 : 0);
        nzcv = state.cpsr & ~(thumb ? kThumbBit : kThumbBit | kItMask);
    }

    void Stop(StopReason reason) {
        stopped = true;
        result.reason = reason;
    }

    // Apart, so that Finish stays small enough to be inlined.
#if defined(_MSC_VER)
    __declspec(noinline)
#else
    [[gnu::noinline]]
#endif
    SupervisorAction CallSupervisor(std::uint32_t immediate) {
        if (options.register_svc) {
            const HookScope scope(*this, HookScope::After::Host);
            const auto thumb = regs[15] & 1U;
            regs[15] &= ~1U;
            const auto action = options.register_svc(*host, regs, nzcv | (thumb * kThumbBit), immediate);
            regs[15] = (regs[15] & ~1U) | thumb;
            return action;
        }
        Export();
        SupervisorAction action{};
        {
            const HookScope scope(*this, HookScope::After::Host);
            action = host->OnSupervisorCall(state, immediate);
        }
        Import();
        return action;
    }

    // Finishes an instruction executed by the reference interpreter. regs[15] becomes the next pc.
    // Returns whether the instruction retired.
    bool Finish(const StepResult& step, std::uint32_t address) {
        regs[15] = step.next_pc;
        switch (step.status) {
        case StepStatus::Ok: return true;
        case StepStatus::Supervisor: {
            const SupervisorAction action =
                host != nullptr ? CallSupervisor(step.svc_immediate) : SupervisorAction::Stop;
            if (action == SupervisorAction::Stop) {
                result.svc_immediate = step.svc_immediate;
                Stop(StopReason::SupervisorCall);
            }
            return true;
        }
        case StepStatus::MemoryFault:
            result.fault_address = GuestAddress{step.fault_address};
            result.fault_access = step.fault_access;
            Stop(StopReason::MemoryFault);
            break;
        case StepStatus::Breakpoint:
            result.svc_immediate = step.svc_immediate;
            Stop(StopReason::Breakpoint);
            break;
        case StepStatus::Unsupported: Stop(StopReason::UnsupportedInstruction); break;
        }
        regs[15] = address;
        return false;
    }

    std::uint64_t* ExecuteSlow(std::uint64_t* op) {
        ++stats.slow_executions;
        auto index = static_cast<std::uint32_t>(op - ops);
        const OpInfo& info = translator.Info(index);
        if (info.absorbs) {
            const Decoded earlier = translator.AbsorbedBy(index);
            nzcv = WithIt(nzcv, info.it);
            (void)ReferenceStep(*this, host, earlier);  // registers only, it cannot stop
        }
        std::uint32_t before[15];
        StepResult step;
        std::uint32_t next = 0;
        std::uint32_t next_it = 0;
        if (const bool thumb = (info.pc & 1) != 0;
            thumb ? info.insn >> 8 == 0xDF && info.it == 0 : info.insn >> 24 == 0xEF) {
            // An unconditional SVC, which is how the guest calls the embedder: worth a shortcut.
            next = info.pc + (thumb ? 2 : 4);
            step.status = StepStatus::Supervisor;
            step.next_pc = next;
            step.svc_immediate = info.insn & (thumb ? 0xFFU : 0xFFFFFFU);
        } else {
            const Decoded insn = Decode(info.pc, info.insn, info.it);
            next = insn.next;
            next_it = insn.it;
            if (info.stale) std::memcpy(before, regs, sizeof(before));
            nzcv = WithIt(nzcv, info.it);
            step = ReferenceStep(*this, host, insn);
        }
        const bool retired = Finish(step, info.pc);
        if (stopped) result.instruction = info.insn;
        // An IT instruction only gets here if the trace ends in front of its block.
        const bool leaves =
            step.wrote_pc || regs[15] != next || ItOf(nzcv) != next_it || (info.it == 0 && next_it != 0);
        if (stopped || leaves || CodeChanged() || VectorMode()) {
            // Registers and flags change together only in hooks, where no flags are missing.
            if (info.stale) translator.RecoverFlags(index, before, nzcv);
            budget -= info.ordinal + (retired ? 1 : 0);
            return nullptr;
        }
        nzcv = WithIt(nzcv, 0);
        while (!translator.Info(index).last)
            ++index;
        return ops + index;
    }

    // Executes one instruction at regs[15] without the code cache. `jumped`: the next one is not the one behind it.
    std::uint64_t StepOnce(bool& jumped) {
        const std::uint32_t address = regs[15];
        std::uint32_t raw = 0;
        if (!instructions.Fetch(address, raw)) {
            Stop(StopReason::FetchFault);
            return 0;
        }
        const Decoded insn = Decode(address, raw, (address & 1) != 0 ? ItOf(nzcv) : 0);
        const std::uint64_t retired = Finish(ReferenceStep(*this, host, insn), address) ? 1 : 0;
        if (stopped) result.instruction = raw;
        jumped = regs[15] != insn.next;
        return retired;
    }

    // Traces assume that VFP instructions are scalar.
    [[nodiscard]] bool VectorMode() const { return (vfp.fpscr & kFpscrLength) != 0; }

    // Traces start outside of IT blocks.
    [[nodiscard]] bool InItBlock() const { return (nzcv & kItMask) != 0; }

    // A budget can end anywhere. Resuming there must not translate a trace per resume address, so step to the next
    // taken branch, where a trace is likely to exist or worth having. Only for such a resume: any other address the
    // embedder runs from is worth a trace.
    std::uint64_t StepToTrace() {
        std::uint64_t executed = 0;
        bool jumped = false;
        while (executed < kMaxTraceInstructions && !stopped && !jumped &&
               (InItBlock() || jump_cache[JumpSlot(regs[15])].pc != regs[15])) {
            executed += StepOnce(jumped);
        }
        return executed;
    }

    void SetEntry() {
        ip = reinterpret_cast<std::uint64_t*>(jump_cache) + entry / 8;
        exit = entry & 1;
    }

    bool Enter(std::uint32_t address) {
        regs[15] = address;
        JumpEntry& slot = jump_cache[JumpSlot(address)];
        if (slot.pc == address) {
            entry = slot.entry;
        } else {
            bool flushed = false;
            const bool found = translator.FindOrTranslate(address, entry, flushed);
            if (flushed) ClearJumpCache();
            if (!found) return false;
            entry += kJumpCacheBytes;
            slot = {address, entry};
        }
        SetEntry();
        return true;
    }

    void UpdateJumpEntry(std::uint32_t target, std::uint32_t changed) {
        JumpEntry& slot = jump_cache[JumpSlot(target)];
        if (slot.pc == target) slot.entry = changed;
    }

    // Runs traces until the budget is used up or the kernel stops; regs[15] is the resulting pc.
    std::uint64_t RunKernel(std::int64_t limit) {
        budget = limit;
        if (!Enter(regs[15])) {
            Stop(StopReason::FetchFault);
            return 0;
        }
        do {
            kernel.run(this);
#if defined(_M_X64) || defined(__x86_64__)
            HookScope::RestoreHost(*this);
#endif
            const auto index = static_cast<std::uint32_t>(ip - ops);
            if (exit == FA_EXIT_STOP) break;
            if (exit == FA_EXIT_BUDGET) {
                // ip is the header of the next trace, or the slot before an unresolved branch stub.
                const OpInfo& following = translator.Info(index + 1);
                regs[15] = following.link ? following.pc : translator.Info(index).pc;
                break;
            }
            if (exit == FA_EXIT_LINK) {
                ++stats.link_exits;
                const std::uint64_t flushes = stats.flushes;
                if (!Enter(translator.Info(index).pc)) break;
                if (stats.flushes == flushes) translator.Link(index);
            } else {
                if (exit == FA_EXIT_GUARD) translator.RecoverFlags(index, regs, nzcv);
                ++stats.indirect_misses;
                const auto target = static_cast<std::uint32_t>(temp);
                if (!Enter(target)) break;
            }
        } while (budget >= 0);
        return static_cast<std::uint64_t>(limit - budget);
    }

    // For the end of a budget: is there a trace at regs[15] that cannot exceed what is left?
    [[nodiscard]] bool TraceFits(std::uint64_t remaining) const {
        const JumpEntry& slot = jump_cache[JumpSlot(regs[15])];
        if (slot.pc != regs[15]) return false;
        const auto header = static_cast<std::uint32_t>((slot.entry - kJumpCacheBytes) / 8);
        return translator.Info(header).ordinal <= remaining;
    }

    void RunSlice(std::uint64_t limit) {
        const std::uint32_t start = regs[15];
        if (kernel.fused) {
            // Promotion can fetch instructions. A stopping SVC may have left the mapping barrier.
            // Consume the sample only on re-entry, after Run has applied pending code changes.
            if (until_sample <= 0) Sample(sample_pc);
            limit = std::min(limit, static_cast<std::uint64_t>(until_sample));
        }
        const std::uint64_t executed = RunKernel(static_cast<std::int64_t>(limit));
        result.executed += executed;
        if (!kernel.fused) return;
        until_sample -= static_cast<std::int64_t>(executed);
        // A slice that used up its budget ends at the header of a trace.
        if (until_sample <= 0) sample_pc = stopped ? start : regs[15];
    }

    void Sample(std::uint32_t address) {
        // Not always the same distance, which could be in step with a loop.
        const std::uint32_t interval = options.profile_interval;
        until_sample = interval / 2 + (++samples * 0x9E3779B1U >> 16) % interval + 1;
        bool flushed = false;
        const std::uint32_t changed = translator.Sample(address, flushed);
        if (flushed) ClearJumpCache();
        if (changed != 0) UpdateJumpEntry(address, changed + kJumpCacheBytes);
        for (const std::uint32_t pc : translator.Demoted())
            ForgetJump(pc);
        translator.Demoted().clear();
    }

    RunResult Run(std::uint64_t limit) {
        Import();
        if ((vfp.fpscr | fpscr_nzcv) != 0) HookScope::Split(*this);
        result = {};
        stopped = false;
        bool resuming = regs[15] == resume_pc;
        bool jumped = false;
        resume_pc = kNoResume;
        running = true;
        while (!stopped) {
            if (CodeChanged()) ApplyCodeChanges();
            const std::uint64_t remaining = limit - result.executed;
            if (halt.load(std::memory_order_relaxed) && halt.exchange(false, std::memory_order_acquire)) {
                Stop(StopReason::HaltRequested);
            } else if (remaining == 0) {
                Stop(StopReason::BudgetExhausted);
            } else if (InItBlock() || VectorMode()) {
                result.executed += StepOnce(jumped);
            } else if (remaining <= kMaxTraceInstructions) {
                if (options.backend != Backend::Reference && TraceFits(remaining)) {
                    result.executed += RunKernel(0);
                } else {
                    result.executed += StepOnce(jumped);
                }
            } else if (options.backend == Backend::Reference) {
                // Batch the single steps so this baseline is not dominated by the loop above.
                for (unsigned i = 0; i < kMaxTraceInstructions && !stopped; ++i) {
                    result.executed += StepOnce(jumped);
                }
            } else if (resuming) {
                resuming = false;
                result.executed += StepToTrace();
            } else {
                RunSlice(std::min(remaining, kSliceInstructions) - kMaxTraceInstructions);
            }
        }
        running = false;
        if (result.reason == StopReason::BudgetExhausted) resume_pc = regs[15];
        Export();
        if (fpscr_nzcv != 0) vfp.fpscr |= fpscr_nzcv;
        return result;
    }

    AddressSpace& memory;
    Host* host;
    CpuOptions options;
    CpuStats stats;
    const Kernel& kernel;
    const InstructionSource& instructions;
    Translator translator;
    static constexpr std::uint32_t kNoResume = 2;  // never a pc that can run
    std::atomic<bool> halt{false};

    struct Range {
        std::uint64_t start;
        std::uint64_t end;
    };

    std::array<Range, 16> ranges;  // changed while running; more than that flush everything
};

bool IsBackendAvailable(Backend backend) noexcept {
    switch (backend) {
    case Backend::Arm64Threaded: return FASTARM_HAS_ARM64_KERNEL != 0;
    case Backend::TailCall:
#if __has_cpp_attribute(clang::musttail)
        return true;
#else
        return false;
#endif
    default: return true;
    }
}

Backend DefaultBackend() noexcept {
    return IsBackendAvailable(Backend::Arm64Threaded) ? Backend::Arm64Threaded : Backend::ComputedGoto;
}

const char* BackendName(Backend backend) noexcept {
    switch (backend) {
    case Backend::Reference: return "reference";
    case Backend::ComputedGoto: return "goto";
    case Backend::TailCall: return "tailcall";
    case Backend::Arm64Threaded: return "arm64";
    }
    return "unknown";
}

Cpu::Cpu(AddressSpace& memory, Host* host, CpuOptions options) {
    if (options.profile_interval == 0) throw std::invalid_argument("profile_interval must be positive");
    impl_ = std::make_unique<Impl>(memory, host, options);
}

Cpu::~Cpu() = default;

CpuState& Cpu::State() noexcept {
    return impl_->state;
}

VfpState& Cpu::Vfp() noexcept {
    return impl_->vfp;
}

RunResult Cpu::Run(std::uint64_t budget) {
    return impl_->Run(budget);
}

void Cpu::InvalidateCode(GuestAddress start, std::size_t size) {
    if (size == 0) return;
    constexpr std::uint64_t kEnd = std::uint64_t{1} << 32;
    const std::uint64_t first = Value(start);
    impl_->Invalidate(first, first + std::min<std::uint64_t>(size, kEnd - first));
}

void Cpu::ClearExclusive() noexcept {
    impl_->exclusive.size = 0;
}

void Cpu::RequestHalt() noexcept {
    impl_->halt.store(true, std::memory_order_release);
}

const CpuStats& Cpu::Stats() const noexcept {
    return impl_->stats;
}

}  // namespace fastarm

extern "C" bool fastarm_helper_exec(fastarm::Context* context, std::uint32_t insn) {
    return fastarm::ReferenceStep(*context, nullptr, fastarm::Decode(0, insn)).status == fastarm::StepStatus::Ok;
}

extern "C" std::uint64_t* fastarm_slow_exec(fastarm::Context* context, std::uint64_t* op) {
    auto* const owner = static_cast<fastarm::KernelOwner*>(context);
    return owner->execute_slow(owner, op);
}
