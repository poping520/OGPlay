#include "fastarm/jit.h"

#include "code.h"
#include "hook_scope.h"
#include "reference.h"

#include <algorithm>
#include <cstring>
#include <deque>
#include <mutex>
#include <stdexcept>
#include <unordered_map>

namespace fastarm {
namespace {

constexpr std::uint32_t kThumb = 1U << 5;
constexpr std::uint64_t kSlice = 1U << 18;

// End before an unproven return's predicted successor. A back edge to the entry gets a local conditional
// branch and needs no refund. SVC always leaves the generated stack, even when the hook continues.
void Trim(Trace& trace) {
    for (unsigned i = 0; i < trace.count; ++i) {
        auto& insn = trace.instructions[i];
        if (insn.flow == Flow::Return) {
            insn.flow = Flow::Indirect;
            trace.fall_through = false;
        } else if ((insn.flow == Flow::SideExit && insn.target == trace.instructions[0].pc) ||
                   insn.word >> 24 == 0xEF) {
            trace.fall_through = true;
            trace.resume_pc = insn.next;
        } else {
            continue;
        }
        trace.count = i + 1;
        return;
    }
}

}  // namespace

struct JitCache::Impl final : InstructionSource {
    Impl(AddressSpace& memory, CodeMemory& code, GuestAddress first, std::uint64_t end)
        : memory(memory), code(code), first(Value(first)), end(end), generation(memory.Generation()) {
        // B and BL reach +/-128 MiB. Keep both aliases at the same byte offset throughout.
        if (code.Size() < 1024 || code.Size() > (128U << 20)) throw std::invalid_argument("invalid JIT buffer size");
        sites = std::make_unique_for_overwrite<const jit::Site*[]>(code.Size() / 4);
        std::vector<std::uint32_t> words;
        stubs = jit::EmitStubs(words);
        Publish(words);
        header = used;
    }

    bool Fetch(std::uint32_t pc, std::uint32_t& raw) const noexcept override {
        const std::uint64_t address = pc & ~1U;
        if (address < first || address >= end || !memory.Fetch(pc, raw)) return false;
        return address + ((pc & 1) && raw <= 0xFFFF ? 2 : 4) <= end;
    }

    void Publish(std::span<const std::uint32_t> words) {
        code.BeginWrite();
        std::memcpy(code.WriteAddress() + used / 4, words.data(), words.size_bytes());
        code.EndWrite(used, words.size_bytes());
        used += words.size_bytes();
    }

    // Only at a quiescent point. Keep the stubs, which contain no trace addresses.
    void Reset(CpuStats& stats) {
        used = header;
        entries.clear();
        records.clear();
        for (auto& slot : jumps)
            slot.store(0, std::memory_order_relaxed);
        generation = memory.Generation();
        ++epoch;
        ++stats.flushes;
    }

    std::uint32_t Translate(std::uint32_t pc, CpuStats& stats) {
        Trace trace;
        if (!Collect(trace, *this, pc)) return 0;
        Trim(trace);
        FindDeadLinks(trace);
        std::vector<FlagRecipe> recipes;
        AnalyzeFlags(trace, &recipes,
                     [](void* p) -> FlagRecipe& { return static_cast<std::vector<FlagRecipe>*>(p)->emplace_back(); });
        // Even the trial emission below must reach the common stubs. TBNZ's local span bounds a trace.
        if (used > (128U << 20) - (32U << 10)) Reset(stats);
        auto block = jit::Emit(trace, recipes, stubs, used);
        const auto size = block.words.size() * 4;
        if (size > code.Size() - header) return 0;  // a single trace does not fit even after reset
        if (used + size > code.Size()) {
            Reset(stats);
            block = jit::Emit(trace, recipes, stubs, used);
        }
        const auto entry = used;
        for (const auto& site : block.sites)
            sites[site.offset / 4] = &records.emplace_back(site);
        Publish(block.words);
        entries.emplace(pc, entry);
        ++stats.traces;
        stats.translated_instructions += trace.count;
        stats.translated_bytes += size;
        return entry;
    }

    std::uint32_t Lookup(std::uint32_t pc, std::uint32_t link, CpuStats& stats) {
        auto& slot = jumps[JumpSlot(pc)];
        const auto hit = slot.load(std::memory_order_acquire);
        if (!link && static_cast<std::uint32_t>(hit) == pc && hit) return hit >> 32;

        std::lock_guard guard(mutex);
        const auto before = epoch;
        const auto it = entries.find(pc);
        const auto entry = it == entries.end() ? Translate(pc, stats) : it->second;
        if (!entry) return 0;
        slot.store((std::uint64_t{entry} << 32) | pc, std::memory_order_release);
        if (link && before == epoch) {
            const auto branch = jit::DirectBranch(static_cast<std::int32_t>(entry) - static_cast<std::int32_t>(link));
            code.BeginWrite();
            std::atomic_ref(code.WriteAddress()[link / 4]).store(branch, std::memory_order_release);
            code.EndWrite(link, 4);
        }
        return entry;
    }

    AddressSpace& memory;
    CodeMemory& code;
    const std::uint32_t first;
    const std::uint64_t end;
    std::uint64_t generation;
    std::uint64_t epoch = 0;
    jit::Stubs stubs;
    std::uint32_t header = 0;
    std::uint32_t used = 0;
    std::mutex mutex;
    std::unordered_map<std::uint32_t, std::uint32_t> entries;
    // Stable records, indexed only at published BLs. Neither readers nor linked jumps take the translation lock.
    std::deque<jit::Site> records;
    std::unique_ptr<const jit::Site*[]> sites;
    static_assert(std::atomic<std::uint64_t>::is_always_lock_free);
    std::atomic<std::uint64_t> jumps[kJumpCacheSize]{};
};

struct JitCpu::Impl : Context {
    Impl(JitCache::Impl& cache, Host* host, decltype(CpuOptions::register_svc) svc, bool divide)
        : Context{}, cache(cache), host(host), register_svc(svc) {
        read_table = cache.memory.ReadTable();
        write_table = cache.memory.WriteTable();
        exclusive.versions = cache.memory.monitor_.get();
        integer_divide = divide;
        generation = cache.memory.Generation();
    }

    void Import() {
        std::copy(state.regs.begin(), state.regs.end(), regs);
        const bool thumb = state.cpsr & kThumb;
        regs[15] = (regs[15] & ~1U) | thumb;
        nzcv = state.cpsr & ~(thumb ? kThumb : kThumb | kItMask);
    }

    void Export() {
        std::copy_n(regs, 16, state.regs.begin());
        state.regs[15] &= ~1U;
        state.cpsr = nzcv | (regs[15] & 1) * kThumb;
    }

    SupervisorAction Supervisor(std::uint32_t imm) {
        if (!host) return SupervisorAction::Stop;
        const HookScope scope(*this, HookScope::After::Host);
        if (register_svc) {
            const auto thumb = regs[15] & 1;
            regs[15] &= ~1U;
            const auto action = register_svc(*host, regs, nzcv | thumb * kThumb, imm);
            regs[15] = (regs[15] & ~1U) | thumb;
            return action;
        }
        Export();
        const auto action = host->OnSupervisorCall(state, imm);
        Import();
        return action;
    }

    // Charges a single step. Even a continuing SVC must redispatch by guest PC.
    bool Step(const Decoded& insn, std::uint32_t raw) {
        const auto step = ReferenceStep(*this, host, insn);
        regs[15] = step.next_pc;
        switch (step.status) {
        case StepStatus::Ok: --budget; return !step.wrote_pc && step.next_pc == insn.next && ItOf(nzcv) == insn.it;
        case StepStatus::Supervisor:
            --budget;
            if (Supervisor(step.svc_immediate) == SupervisorAction::Continue) return false;
            result.svc_immediate = step.svc_immediate;
            result.reason = StopReason::SupervisorCall;
            break;
        case StepStatus::Breakpoint:
            result.svc_immediate = step.svc_immediate;
            result.reason = StopReason::Breakpoint;
            break;
        case StepStatus::MemoryFault:
            result.fault_address = GuestAddress{step.fault_address};
            result.fault_access = step.fault_access;
            result.reason = StopReason::MemoryFault;
            break;
        case StepStatus::Unsupported: result.reason = StopReason::UnsupportedInstruction; break;
        }
        stopped = true;
        result.instruction = raw;
        return false;
    }

    void Synchronize() {
        const auto current = cache.memory.Generation();
        if (generation != current) {
            generation = current;
            exclusive.size = 0;
        }
        if (cache.generation != current) cache.Reset(stats);
    }

    void RunSlice() {
        const auto* base = cache.code.ExecuteAddress();
        const auto enter = reinterpret_cast<jit::Enter>(reinterpret_cast<std::uintptr_t>(base));
        std::uint32_t resume = 0;
        std::uint32_t link = 0;
        bool tail = false;
        while (!stopped && (resume || budget > 0)) {
            if (!resume) {
                Synchronize();
                if (!tail && !ItOf(nzcv)) resume = cache.Lookup(regs[15], link, stats);
                link = 0;
                if (!resume) {
                    std::uint32_t raw;
                    if (!cache.memory.Fetch(regs[15], raw)) {
                        stopped = true;
                        result.reason = StopReason::FetchFault;
                        return;
                    }
                    Step(Decode(regs[15], raw, ItOf(nzcv)), raw);
                    continue;
                }
            }
            const auto* ret = enter(this, base + resume / 4, base, cache.jumps);
            resume = 0;
            if (!ret) {
                ++stats.indirect_misses;
                continue;
            }
            // No generated frame survives a hook. Copy the instruction before the hook can discard its cache.
            const auto& site = *cache.sites[ret - base - 1];
            budget += site.refund;
            if (site.exit == jit::Exit::Budget) {
                regs[15] = site.resume;
                tail = true;
            } else if (site.exit == jit::Exit::Link) {
                regs[15] = site.resume;
                link = site.offset;
                ++stats.link_exits;
            } else {
                ++stats.slow_executions;
                const auto insn = site.instruction;
                const auto epoch = cache.epoch;
                if (insn.stale_flags) RecoverFlags(site.recipe, regs, nzcv);
                nzcv = WithIt(nzcv, insn.it_state);
                regs[15] = insn.pc;
                if (Step(insn, insn.raw) && epoch == cache.epoch && generation == cache.memory.Generation() &&
                    !(insn.it_state == 0 && insn.it != 0)) {
                    nzcv = WithIt(nzcv, 0);
                    resume = site.resume;
                    budget -= site.refund - 1;
                }
            }
        }
    }

    RunResult Run(std::uint64_t limit) {
        Import();
        HookScope::Split(*this);
        result = {};
        stopped = false;
        while (!stopped) {
            Synchronize();
            if (halt.load(std::memory_order_relaxed) && halt.exchange(false, std::memory_order_acquire)) {
                result.reason = StopReason::HaltRequested;
                break;
            }
            if (result.executed == limit) break;
            const auto slice = std::min(limit - result.executed, kSlice);
            budget = slice;
            RunSlice();
            result.executed += slice - budget;
        }
        Export();
        vfp.fpscr |= fpscr_nzcv;
        return result;
    }

    JitCache::Impl& cache;
    Host* host;
    decltype(CpuOptions::register_svc) register_svc;
    std::atomic<bool> halt{false};
    CpuStats stats;
};

JitCache::JitCache(AddressSpace& memory, CodeMemory& code, GuestAddress first, std::uint64_t end)
    : impl_(std::make_unique<Impl>(memory, code, first, end)) {}

JitCache::~JitCache() = default;

JitCpu::JitCpu(JitCache& cache, Host* host, decltype(CpuOptions::register_svc) register_svc, bool integer_divide)
    : impl_(std::make_unique<Impl>(*cache.impl_, host, register_svc, integer_divide)) {}

JitCpu::~JitCpu() = default;

CpuState& JitCpu::State() noexcept {
    return impl_->state;
}

VfpState& JitCpu::Vfp() noexcept {
    return impl_->vfp;
}

RunResult JitCpu::Run(std::uint64_t budget) {
    return impl_->Run(budget);
}

void JitCpu::InvalidateCode(GuestAddress, std::size_t size) {
    if (size) impl_->cache.Reset(impl_->stats);
}

void JitCpu::ClearExclusive() noexcept {
    impl_->exclusive.size = 0;
}

void JitCpu::RequestHalt() noexcept {
    impl_->halt.store(true, std::memory_order_release);
}

const CpuStats& JitCpu::Stats() const noexcept {
    return impl_->stats;
}

}  // namespace fastarm
