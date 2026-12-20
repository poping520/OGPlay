#include "fastarm/cpu.h"

#include "reference.h"
#include "translator.h"

#include <algorithm>
#include <atomic>
#include <cstring>

namespace fastarm {
namespace {

// Instructions between two checks of the halt flag.
constexpr std::uint64_t kSliceInstructions = 1U << 18;
// Instructions between two reviews of the form of the trace that happens to run, see Translator::Demote.
constexpr std::uint64_t kReviewInterval = 1U << 22;
// The slice before a review ends after a varying number of instructions below this, to pick a random trace.
constexpr std::uint32_t kReviewSpread = 1024;
constexpr std::uint32_t kThumbBit = 1U << 5;  // of the CPSR
constexpr std::size_t kJumpCacheSize = std::size_t{1} << FA_JUMP_CACHE_BITS;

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
          kernel(SelectKernel(options.backend)), translator(memory, kernel, options.code_cache_ops, stats),
          jump_entries(new JumpEntry[kJumpCacheSize]) {
        execute_slow = [](KernelOwner* owner, std::uint64_t* op) { return static_cast<Impl*>(owner)->ExecuteSlow(op); };
        read_table = memory.ReadTable();
        write_table = memory.WriteTable();
        jump_cache = jump_entries.get();
        ops = translator.Ops();
        generation = memory.Generation();
        ClearJumpCache();
    }

    void ClearJumpCache() {
        // A tag whose index bits name another slot can never match.
        for (std::size_t i = 0; i < kJumpCacheSize; ++i)
            jump_entries[i] = {i == 0 ? 4U : 0U, 0};
    }

    void FlushIfRequested() {
        if (!flush_pending && generation == memory.Generation()) return;
        translator.Flush();
        ClearJumpCache();
        flush_pending = false;
        generation = memory.Generation();
    }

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

    // Finishes an instruction executed by the reference interpreter. regs[15] becomes the next pc.
    // Returns whether the instruction retired.
    bool Finish(const StepResult& step, std::uint32_t address) {
        regs[15] = step.next_pc;
        switch (step.status) {
        case StepStatus::Ok: return true;
        case StepStatus::Supervisor: {
            SupervisorAction action = SupervisorAction::Stop;
            if (host != nullptr) {
                Export();
                action = host->OnSupervisorCall(state, step.svc_immediate);
                Import();
            }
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
        while (true) {
            const OpInfo& info = translator.Info(index);
            if (info.end) {  // end of the trace; folded jumps may lie before it
                regs[15] = info.pc;
                budget -= info.ordinal;
                return nullptr;
            }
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
            // An IT instruction only gets here if the trace ends in front of its block.
            const bool leaves = info.batch ? info.tail && step.wrote_pc
                                           : step.wrote_pc || regs[15] != next || ItOf(nzcv) != next_it ||
                                                 (info.it == 0 && next_it != 0);
            if (stopped || leaves || flush_pending || generation != memory.Generation()) {
                // Registers and flags change together only in hooks, where no flags are missing.
                if (info.stale) translator.RecoverFlags(index, before, nzcv);
                budget -= info.ordinal + (retired ? 1 : 0);
                return nullptr;
            }
            nzcv = WithIt(nzcv, 0);
            // After a fault inside a batch its remaining instructions run here as well. Their order in the trace may
            // differ from program order, but never across an instruction that can stop.
            while (!translator.Info(index).last && translator.Info(index + 1).ordinal == info.ordinal)
                ++index;
            if (translator.Info(index).last) return ops + index;
            ++index;
        }
    }

    // Executes one instruction at regs[15] without the code cache. `jumped`: the next one is not the one behind it.
    std::uint64_t StepOnce(bool& jumped) {
        const std::uint32_t address = regs[15];
        std::uint32_t raw = 0;
        if (!memory.Fetch(address, raw)) {
            Stop(StopReason::FetchFault);
            return 0;
        }
        const Decoded insn = Decode(address, raw, (address & 1) != 0 ? ItOf(nzcv) : 0);
        const std::uint64_t retired = Finish(ReferenceStep(*this, host, insn), address) ? 1 : 0;
        jumped = regs[15] != insn.next;
        return retired;
    }

    // Traces start outside of IT blocks.
    [[nodiscard]] bool InItBlock() const { return (nzcv & kItMask) != 0; }

    // A budget can end anywhere. Resuming there must not translate a trace per resume address, so step to the next
    // taken branch, where a trace is likely to exist or worth having. Only for such a resume: any other address the
    // embedder runs from is worth a trace.
    std::uint64_t StepToTrace() {
        std::uint64_t executed = 0;
        bool jumped = false;
        while (executed < kMaxTraceInstructions && !stopped && !jumped &&
               (InItBlock() || !translator.Contains(regs[15]))) {
            executed += StepOnce(jumped);
        }
        return executed;
    }

    void SetEntry() {
        ip = ops + entry / 8;
        exit = entry & 1;
    }

    bool Enter(std::uint32_t address) {
        regs[15] = address;
        JumpEntry& slot = jump_entries[JumpSlot(address)];
        if (slot.pc == address) {
            entry = slot.entry;
        } else {
            bool flushed = false;
            const bool found = translator.FindOrTranslate(address, entry, flushed);
            if (flushed) ClearJumpCache();
            if (!found) return false;
            slot = {address, entry};
        }
        SetEntry();
        return true;
    }

    void UpdateJumpEntry(std::uint32_t target, std::uint32_t entry) {
        JumpEntry& slot = jump_entries[JumpSlot(target)];
        if (slot.pc == target) slot.entry = entry;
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
            } else if (exit == FA_EXIT_PROMOTE) {
                const std::uint32_t address = translator.Info(index).pc;
                bool flushed = false;
                if (!translator.Promote(address, entry, flushed)) {
                    regs[15] = address;
                    break;
                }
                if (flushed) ClearJumpCache();
                UpdateJumpEntry(address, entry);
                SetEntry();
            } else {
                if (exit == FA_EXIT_GUARD) translator.RecoverFlags(index, regs, nzcv);
                ++stats.indirect_misses;
                const auto target = static_cast<std::uint32_t>(temp);
                if (!Enter(target)) break;
            }
        } while (budget >= 0);
        return static_cast<std::uint64_t>(limit - budget);
    }

    void RunSlice(std::uint64_t limit) {
        const bool review = since_review >= kReviewInterval;
        if (review) limit = std::min<std::uint64_t>(limit, (++reviews * 0x9E3779B1U >> 16) % kReviewSpread);
        const std::uint32_t start = regs[15];
        const std::uint64_t executed = RunKernel(static_cast<std::int64_t>(limit));
        result.executed += executed;
        since_review += executed;
        if (!review) return;
        since_review = 0;
        // A slice that used up its budget ends at the header of a trace.
        const std::uint32_t address = stopped ? start : regs[15];
        if (const std::uint32_t demoted = translator.Demote(address); demoted != 0) UpdateJumpEntry(address, demoted);
    }

    RunResult Run(std::uint64_t limit) {
        Import();
        result = {};
        stopped = false;
        bool resuming = regs[15] == resume_pc;
        bool jumped = false;
        resume_pc = kNoResume;
        while (!stopped) {
            FlushIfRequested();
            const std::uint64_t remaining = limit - result.executed;
            if (halt.load(std::memory_order_relaxed) && halt.exchange(false, std::memory_order_acquire)) {
                Stop(StopReason::HaltRequested);
            } else if (remaining == 0) {
                Stop(StopReason::BudgetExhausted);
            } else if (remaining <= kMaxTraceInstructions || InItBlock()) {
                result.executed += StepOnce(jumped);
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
        if (result.reason == StopReason::BudgetExhausted) resume_pc = regs[15];
        Export();
        return result;
    }

    AddressSpace& memory;
    Host* host;
    CpuOptions options;
    CpuStats stats;
    const Kernel& kernel;
    Translator translator;
    std::unique_ptr<JumpEntry[]> jump_entries;
    CpuState state;
    RunResult result;
    std::uint64_t generation = 0;
    std::uint64_t since_review = 0;  // instructions run by the kernel
    std::uint32_t reviews = 0;
    static constexpr std::uint32_t kNoResume = 2;  // never a pc that can run
    std::uint32_t resume_pc = kNoResume;           // where the last budget ended
    std::uint32_t entry = 0;                       // of the trace found by the last Enter
    std::atomic<bool> halt{false};
    bool flush_pending = false;
    bool stopped = false;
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

Cpu::Cpu(AddressSpace& memory, Host* host, CpuOptions options) : impl_(std::make_unique<Impl>(memory, host, options)) {}

Cpu::~Cpu() = default;

CpuState& Cpu::State() noexcept {
    return impl_->state;
}

RunResult Cpu::Run(std::uint64_t budget) {
    return impl_->Run(budget);
}

void Cpu::InvalidateCode(GuestAddress, std::size_t size) {
    if (size != 0) impl_->flush_pending = true;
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
