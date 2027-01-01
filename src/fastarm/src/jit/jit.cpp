#include "fastarm/jit.h"

#include "code.h"
#include "hook_scope.h"
#include "reference.h"

#include <algorithm>
#include <cstring>
#include <deque>
#include <map>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <unordered_map>

namespace fastarm {
namespace {

constexpr std::uint32_t kThumb = 1U << 5;
constexpr std::uint64_t kSlice = 1U << 18;

// The shared classifier leaves STM with PC and A32 PC-relative dual transfers
// to the interpreter. Both have a constant PC operand and preserve control flow.
void ClassifyPcTransfer(Instruction& insn) {
    const auto w = insn.word;
    if (insn.cls != Class::Slow || insn.Thumb() || w >> 28 == 15) return;
    const auto rn = Bits(w, 19, 16);
    if (Bits(w, 27, 25) == 4 && !Bit(w, 22) && !Bit(w, 20) && Bit(w, 15) && rn != 15) {
        if (Bit(w, 21) && Bit(w, rn) && (w & ((1U << rn) - 1))) return;
        insn.cls = Class::Multiple;
    } else if (Bits(w, 27, 25) == 0 && Bit(w, 24) && !Bit(w, 21) && !Bit(w, 20) && rn == 15 && (w & 0xD0) == 0xD0 &&
               (Bit(w, 22) || (w & 15) != 15)) {
        insn.cls = Class::Dual;
    }
}

// A trace can cover several disjoint runs (calls, returns and folded branches).
// No run is longer than 4 * kMaxTraceInstructions, so interval queries have a bounded look-behind.
struct Translation;

struct Span {
    std::uint32_t last;
    Translation* owner;
};

using Coverage = std::multimap<std::uint32_t, Span>;
using Entries = std::unordered_map<std::uint32_t, Translation*>;

struct Incoming {
    std::uint32_t offset;
    std::uint32_t original;
};

struct Translation {
    std::uint32_t pc;
    std::uint32_t entry;
    std::vector<jit::Site> sites;
    std::vector<Coverage::iterator> ranges;
    std::vector<Incoming> incoming;
};

struct Region {
    std::deque<Translation> records;
    std::size_t bytes{};
};

// Only the owner writes sequence. Odd values identify distinct visits, even values are quiescent.
// The writer remembers one visit per CPU for the single region awaiting reuse.
struct Visitor {
    std::atomic<std::uint64_t> sequence{0};
    std::uint64_t next = 0;
    std::uint64_t pending = 0;
    std::uint64_t epoch = 0;

    void Enter(const std::atomic<std::uint64_t>& published, const std::atomic<std::uint64_t>& code_change) {
        sequence.store(++next, std::memory_order_seq_cst);
        const auto current = published.load(std::memory_order_seq_cst);
        if (current != epoch) {
            // Discard prefetched branches to retired code before following any shared entry.
            if (epoch < code_change.load(std::memory_order_relaxed)) jit::SynchronizeInstructions();
            epoch = current;
        }
    }

    void Leave() { sequence.store(++next, std::memory_order_release); }
};

// Reuse an existing suffix outside inlined calls and IT blocks. A back edge to
// the entry gets a local conditional branch and needs no refund.
void Trim(Trace& trace, const Entries& entries, [[maybe_unused]] const Coverage& coverage) {
    unsigned depth = 0;
    for (unsigned i = 0; i < trace.count; ++i) {
        auto& insn = trace.instructions[i];
        if (i && !depth && !insn.it_state) {
            bool reuse = entries.contains(insn.pc);
#if defined(_M_X64) || defined(__x86_64__)
            // A second branch into an inlined run merits a standalone entry. Otherwise
            // every rewritten caller emits another copy of the same suffix.
            if (!reuse && trace.instructions[i - 1].flow == Flow::Follow) reuse = coverage.contains(insn.pc & ~1U);
#endif
            if (reuse) {
                trace.fall_through = true;
                trace.resume_pc = insn.pc;
                trace.count = i;
                return;
            }
        }
        ClassifyPcTransfer(insn);
        const auto w = insn.word;
        if (insn.flow == Flow::Follow && Bit(w, 24)) ++depth;
        if (insn.flow == Flow::KnownReturn || insn.flow == Flow::Return) --depth;
        const bool back_edge = insn.flow == Flow::SideExit && insn.target == trace.instructions[0].pc;
        if (!back_edge && w >> 24 != 0xEF) continue;
        trace.fall_through = true;
        trace.resume_pc = insn.next;
        trace.count = i + 1;
        return;
    }
}

}  // namespace

struct JitCache::Impl final : InstructionSource {
    Impl(AddressSpace& memory, CodeMemory& code, GuestAddress first, std::uint64_t end)
        : memory(memory), code(code), first(Value(first)), end(end), generation(memory.Generation()) {
        if (code.Size() < jit::kMinCodeBytes || code.Size() > jit::kMaxCodeBytes)
            throw std::invalid_argument("invalid JIT buffer size");
        sites = std::make_unique_for_overwrite<const jit::Site*[]>(jit::SiteSlots(code.Size()));
        jit::CodeBuffer buffer;
        stubs = jit::EmitStubs(buffer);
        if (buffer.Bytes().size() >= code.Size()) throw std::invalid_argument("JIT stubs exceed buffer");
        Publish(buffer.Bytes());
        header = used;
        region_count = static_cast<std::uint32_t>(
            std::clamp<std::size_t>((code.Size() - header) / (32U << 10), 2, regions.size()));
        // In a minimal buffer keep enough space for a full trace of simple instructions.
        if (code.Size() - header < 2 * jit::SimpleTraceBytes(kMaxTraceInstructions)) region_count = 1;
        region_size = static_cast<std::uint32_t>((code.Size() - header) / region_count);
        region_size -= region_size % jit::kCodeAlignment;
        ClearJumps();
    }

    // Concurrent code writers use aligned atomic words. Use the same load for speculative
    // collection and budget-tail steps, including Thumb instructions split across pages.
    bool Fetch(std::uint32_t pc, std::uint32_t& raw) const noexcept override {
        const auto word = [&](std::uint32_t address, std::uint32_t& value) {
            const auto page = address >> AddressSpace::kPageBits;
            if (!memory.executable_[page]) return false;
            auto* p = reinterpret_cast<std::uint32_t*>(memory.ReadTable()[page] + (address & ~3U));
            value = std::atomic_ref(*p).load(std::memory_order_relaxed);
            return true;
        };
        if (!(pc & 1)) return !(pc & 2) && word(pc, raw);
        std::uint32_t pair;
        if (!word(pc, pair)) return false;
        raw = (pair >> ((pc & 2) * 8)) & 0xFFFF;
        if (raw < 0xE800) return true;
        if (pc & 2) {
            if (!word(pc + 2, pair)) return false;
            raw = (raw << 16) | (pair & 0xFFFF);
        } else {
            raw = (raw << 16) | (pair >> 16);
        }
        return true;
    }

    // The translation filter must not restrict a reference step outside the JIT range.
    struct Filter final : InstructionSource {
        Filter(const Impl& cache, const InstructionSource& source) : cache(cache), source(source) {}

        bool Fetch(std::uint32_t pc, std::uint32_t& raw) const noexcept override {
            const std::uint64_t address = pc & ~1U;
            if (address < cache.first || address >= cache.end || !source.Fetch(pc, raw)) return false;
            return address + ((pc & 1) && raw <= 0xFFFF ? 2 : 4) <= cache.end;
        }

        const Impl& cache;
        const InstructionSource& source;
    };

    void Publish(std::span<const std::byte> bytes) {
        code.BeginWrite();
        std::memcpy(code.WriteAddress() + used, bytes.data(), bytes.size());
        code.EndWrite(used, bytes.size());
        used += static_cast<std::uint32_t>(bytes.size());
    }

    std::uint32_t Patch(std::uint32_t offset, std::uint32_t word) {
        code.BeginWrite();
        static_assert(std::atomic_ref<std::uint32_t>::is_always_lock_free);
        auto field = std::atomic_ref(*reinterpret_cast<std::uint32_t*>(code.WriteAddress() + offset));
        const auto previous = field.load(std::memory_order_relaxed);
        field.store(word, std::memory_order_release);
        code.EndWrite(offset, sizeof(word));
        return previous;
    }

    // Give every empty slot a tag that hashes elsewhere, including the slot for PC zero.
    void ClearJumps() {
        static_assert(jit::JumpIndex(0) == 0 && jit::JumpIndex(2) != 0);
        jumps[0].store(2, std::memory_order_relaxed);
        for (unsigned i = 1; i < jit::kJumpCount; ++i)
            jumps[i].store(0, std::memory_order_relaxed);
    }

    void Index(Translation& record, const Trace& trace) {
        for (unsigned i = 0; i < trace.count;) {
            const auto begin = trace.instructions[i].pc & ~1U;
            std::uint32_t after;
            do {
                after = trace.instructions[i++].next & ~1U;
            } while (after > begin && i < trace.count && (trace.instructions[i].pc & ~1U) == after);
            if (after && after < begin) {  // T32 straddling the top of the address space
                record.ranges.push_back(coverage.emplace(0, Span{after - 1, &record}));
                after = 0;
            }
            record.ranges.push_back(coverage.emplace(begin, Span{after - 1, &record}));
        }
    }

    void Remove(Translation& record) {
        const auto it = entries.find(record.pc);
        if (it == entries.end() || it->second != &record) return;
        entries.erase(it);
        auto& slot = jumps[jit::JumpIndex(record.pc)];
        if (static_cast<std::uint32_t>(slot.load(std::memory_order_relaxed)) == record.pc)
            slot.store(jit::JumpIndex(record.pc) == jit::JumpIndex(0) ? 2 : 0, std::memory_order_release);
        for (auto span : record.ranges)
            coverage.erase(span);
        // A dead source must never be patched after its offset has been recycled.
        for (const auto& site : record.sites) {
            if (site.exit != jit::Exit::Link) continue;
            const auto dst = entries.find(site.resume);
            if (dst != entries.end())
                std::erase_if(dst->second->incoming, [&](Incoming in) { return in.offset == site.PatchOffset(); });
        }
        for (auto in : record.incoming)
            Patch(in.offset, in.original);
        if (!record.incoming.empty()) code_change.store(serial + 1, std::memory_order_relaxed);
    }

    void Invalidate(GuestAddress start, std::size_t size) {
        if (!size) return;
        const auto begin = Value(start);
        const auto last = begin + std::min<std::size_t>(size - 1, UINT32_MAX - begin);
        std::lock_guard guard(mutex);
        if (!begin && last == UINT32_MAX) {
            // No live source survives. Old code and Site arrays still belong to their regions.
            entries.clear();
            coverage.clear();
            ClearJumps();
        } else {
            constexpr auto reach = kMaxTraceInstructions * 4 - 1;
            std::vector<Translation*> victims;
            for (auto it = coverage.lower_bound(begin > reach ? begin - reach : 0);
                 it != coverage.end() && it->first <= last; ++it) {
                if (it->second.last >= begin) victims.push_back(it->second.owner);
            }
            if (victims.empty()) return;
            for (auto* record : victims)
                Remove(*record);
        }
        epoch.store(++serial, std::memory_order_seq_cst);
    }

    // Mapping changes require quiescence, but several CPUs may discover the same change together.
    void Synchronize(std::uint64_t current, CpuStats& stats) {
        std::lock_guard guard(mutex);
        if (generation.load(std::memory_order_relaxed) == current) return;
        entries.clear();
        coverage.clear();
        ClearJumps();
        for (auto& region : regions) {
            region.records.clear();
            region.bytes = 0;
        }
        active = 0;
        used = header;
        reused = true;
        epoch.store(++serial, std::memory_order_seq_cst);
        generation.store(current, std::memory_order_release);
        ++flushes;
        ++stats.flushes;
    }

    void Retire(Region& region) {
        if (region.records.empty()) return;
        for (auto& record : region.records)
            Remove(record);
        // Paired SC store/load with Visitor::Enter: either the reader sees the detach,
        // or this snapshot observes its visit. Later visits cannot reach the retired region.
        epoch.store(++serial, std::memory_order_seq_cst);
        for (auto* v : visitors)
            v->pending = v->sequence.load(std::memory_order_seq_cst);
    }

    void Advance(CpuStats& stats) {
        active = (active + 1) % region_count;
        auto& region = regions[active];
        if (region_count <= 2) Retire(region);
        if (!region.records.empty()) {
            // Nobody waits for the lock or calls the host with a live visit.
            for (auto* v : visitors) {
                if (!(v->pending & 1)) continue;
                while (v->sequence.load(std::memory_order_acquire) == v->pending)
                    std::this_thread::yield();
            }
            region.records.clear();
            region.bytes = 0;
            reused = true;
            ++flushes;
            ++stats.flushes;
        }
        used = header + active * region_size;
        if (region_count > 2) Retire(regions[(active + 1) % region_count]);
    }

    Translation* Translate(std::uint32_t pc, CpuStats& stats, const InstructionSource& source, bool group = true) {
        Trace trace;
        if (!Collect(trace, Filter{*this, source}, pc)) return nullptr;
        Trim(trace, entries, coverage);
        jit::Analyze(trace, recipes);
        // Leave room for a translation with individual checks even on a retry.
        block.group_transfers = group && region_size >= jit::kMaxTraceBytes;
        // Even the trial emission must reach the common stubs.
        if (used > jit::kMaxCodeBytes - jit::kMaxTraceBytes) Advance(stats);
        jit::Emit(block, trace, recipes, stubs, used);
        const auto size = block.code.Bytes().size();
        if (size > region_size) return nullptr;
        if (used + size > header + (active + 1) * region_size) {
            Advance(stats);
            jit::Emit(block, trace, recipes, stubs, used);
        }
        auto& record = regions[active].records.emplace_back(Translation{pc, used, block.sites, {}, {}});
        Index(record, trace);
        for (const auto& site : record.sites)
            std::atomic_ref(sites[jit::SiteIndex(site.offset)]).store(&site, std::memory_order_release);
        Publish(block.code.Bytes());
        if (reused) {
            code_change.store(serial + 1, std::memory_order_relaxed);
            epoch.store(++serial, std::memory_order_seq_cst);
            reused = false;
        }
        entries.emplace(pc, &record);
        ++translations;
        regions[active].bytes += size;
        ++stats.traces;
        stats.translated_instructions += trace.count;
        stats.translated_bytes += size;
        return &record;
    }

    // A failed speculative range check is not a fault. Replace the source once,
    // so a loop at a page edge subsequently runs ordinary checks in generated code.
    bool Retry(std::uint32_t pc, std::uint64_t epoch_seen, CpuStats& stats, const InstructionSource& source) {
        std::lock_guard guard(mutex);
        if (epoch_seen != serial) return false;
        const auto it = entries.find(pc);
        if (it == entries.end()) return false;
        Remove(*it->second);
        epoch.store(++serial, std::memory_order_seq_cst);
        return Translate(pc, stats, source, false) != nullptr;
    }

    const jit::Site* SiteAt(std::size_t index) {
        // A direct link can bypass the C++ jump-slot acquire.
        return std::atomic_ref(sites[index]).load(std::memory_order_acquire);
    }

    // A hit hands the open visit to the caller. Never carry a failed probe into a lock wait.
    std::uint32_t Probe(std::uint32_t pc, Visitor& visitor) const {
        visitor.Enter(epoch, code_change);
        const auto hit = jumps[jit::JumpIndex(pc)].load(std::memory_order_acquire);
        if (static_cast<std::uint32_t>(hit) == pc) return static_cast<std::uint32_t>(hit >> 32);
        visitor.Leave();
        return 0;
    }

    std::uint32_t Resolve(std::uint32_t pc, std::uint32_t link, Visitor& visitor, CpuStats& stats,
                          const InstructionSource& source) {
        // A competing translator can publish our target while we wait. A probe may
        // update visitor.epoch, so keep the original visit for validating the source.
        const auto source_epoch = visitor.epoch;
        std::unique_lock guard(mutex, std::defer_lock);
        if (shared.load(std::memory_order_relaxed)) {
            constexpr unsigned spin_limit = 8192;
            for (unsigned i = 0; i < spin_limit && !guard.try_lock(); ++i) {
                if (const auto hit = Probe(pc, visitor)) return hit;
            }
        }
        if (!guard.owns_lock()) guard.lock();
        const auto it = entries.find(pc);
        auto* dst = it == entries.end() ? Translate(pc, stats, source) : it->second;
        if (!dst) return 0;
        auto& slot = jumps[jit::JumpIndex(pc)];
        const auto target = (std::uint64_t{dst->entry} << 32) | pc;
        if (slot.load(std::memory_order_relaxed) != target) slot.store(target, std::memory_order_release);
        // The visit began before executing the source, not on exit. Check AFTER Translate,
        // which can itself detach the source or reuse its address.
        if (link && source_epoch == serial) {
            auto& incoming = dst->incoming;
            if (std::none_of(incoming.begin(), incoming.end(), [&](Incoming in) { return in.offset == link; })) {
                incoming.push_back({link, 0});
                incoming.back().original = Patch(link, jit::PatchValue(link, dst->entry));
            }
        }
        visitor.Enter(epoch, code_change);
        return dst->entry;
    }

    AddressSpace& memory;
    CodeMemory& code;
    const std::uint32_t first;
    const std::uint64_t end;
    std::atomic<std::uint64_t> generation;
    std::atomic<std::uint64_t> epoch{0};
    std::atomic<std::uint64_t> code_change{0};
    std::uint64_t serial = 0;
    std::uint64_t translations{}, flushes{};
    jit::Stubs stubs;
    std::uint32_t header = 0;
    std::uint32_t used = 0;
    std::uint32_t region_count = 0, region_size = 0, active = 0;
    bool reused = false;
    std::mutex mutex;
    std::vector<Visitor*> visitors;
    std::atomic<bool> shared{false};  // contention hint only, never used to decide reclamation
    std::array<Region, 8> regions;
    Entries entries;
    Coverage coverage;
    // Translation scratch, kept for its capacity.
    jit::Block block;
    std::vector<FlagRecipe> recipes;
    std::unique_ptr<const jit::Site*[]> sites;
    static_assert(std::atomic<std::uint64_t>::is_always_lock_free);
    // Every return probes this table. Unrelated members must not shift it within a cache line,
    // which alone changes recursive code by 5% on an M1.
    alignas(128) std::atomic<std::uint64_t> jumps[jit::kJumpCount]{};
};

struct JitCpu::Impl : Context {
    Impl(JitCache::Impl& cache, Host* host, decltype(CpuOptions::register_svc) svc, bool divide,
         const InstructionSource* source)
        : Context{}, cache(cache), instructions(source ? *source : cache), host(host), register_svc(svc) {
        read_table = cache.memory.ReadTable();
        write_table = cache.memory.WriteTable();
        permissions = cache.memory.permissions_.get();
        direct_base = &cache.memory.direct_base_;
        exclusive.versions = cache.memory.monitor_.get();
        integer_divide = divide;
        generation = cache.memory.Generation();
        std::lock_guard guard(cache.mutex);
        cache.visitors.push_back(&visitor);
        cache.shared.store(cache.visitors.size() > 1, std::memory_order_relaxed);
    }

    ~Impl() {
        std::lock_guard guard(cache.mutex);
        std::erase(cache.visitors, &visitor);
        cache.shared.store(cache.visitors.size() > 1, std::memory_order_relaxed);
    }

    void Import() {
        std::memcpy(regs, state.regs.data(), sizeof(regs));
        const bool thumb = state.cpsr & kThumb;
        regs[15] = (regs[15] & ~1U) | unsigned(thumb);
        nzcv = state.cpsr & ~(thumb ? kThumb : kThumb | kItMask);
    }

    void Export() {
        std::memcpy(state.regs.data(), regs, sizeof(regs));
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

    void Service(std::uint32_t imm, std::uint32_t raw) {
        --budget;
        if (Supervisor(imm) == SupervisorAction::Continue) return;
        result.svc_immediate = imm;
        result.reason = StopReason::SupervisorCall;
        result.instruction = raw;
        stopped = true;
    }

    // Charges a single step. Even a continuing SVC must redispatch by guest PC.
    bool Step(const Decoded& insn, std::uint32_t raw) {
        const auto step = ReferenceStep(*this, host, insn);
        regs[15] = step.next_pc;
        switch (step.status) {
        case StepStatus::Ok: --budget; return !step.wrote_pc && step.next_pc == insn.next && ItOf(nzcv) == insn.it;
        case StepStatus::Supervisor: Service(step.svc_immediate, raw); return false;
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
        if (cache.generation.load(std::memory_order_acquire) != current) cache.Synchronize(current, stats);
    }

    std::uint32_t Lookup(std::uint32_t link) {
        const auto pc = regs[15];
        if (!link) {
            if (const auto hit = cache.Probe(pc, visitor)) return hit;
        }
        return cache.Resolve(pc, link, visitor, stats, instructions);
    }

    // Only a nonzero return keeps the visit open. The epoch from BEFORE entry protects
    // against invalidation while still in generated code, as well as inside the hook.
    std::uint32_t Slow(const jit::Site* site) {
        const auto epoch = visitor.epoch;
        for (;;) {
            ++stats.slow_executions;
            const auto insn = site->instruction;
            if (insn.stale_flags) RecoverFlags(site->recipe, regs, nzcv);
            const bool retry = site->exit == jit::Exit::Retry;
            const auto pc = site->resume;
            visitor.Leave();
            nzcv = WithIt(nzcv, insn.it_state);
            regs[15] = insn.pc;
            if (retry) {
                HookScope::RestoreHost(*this);
                // If concurrent invalidation wins, still make progress with the copied instruction.
                if (!cache.Retry(pc, epoch, stats, instructions)) Step(insn, insn.raw);
                return 0;
            }
            if (!Step(insn, insn.raw) || generation != cache.memory.Generation() || (!insn.it_state && insn.it) ||
                (vfp.fpscr & kFpscrLength))
                return 0;
            visitor.Enter(cache.epoch, cache.code_change);
            if (epoch != visitor.epoch || !site->resume) {
                visitor.Leave();
                return 0;
            }
            nzcv = WithIt(nzcv, 0);
            if (site->exit != jit::Exit::SlowNext) {
                budget -= site->refund - 1;
                return site->resume;
            }
            site = cache.SiteAt(jit::NextSlowIndex(site->offset));
        }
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
                if (!tail && !ItOf(nzcv) && !(vfp.fpscr & kFpscrLength)) {
                    HookScope::RestoreHost(*this);
                    resume = Lookup(link);
                }
                link = 0;
                if (!resume) {
                    std::uint32_t raw;
                    if (!instructions.Fetch(regs[15], raw)) {
                        stopped = true;
                        result.reason = StopReason::FetchFault;
                        return;
                    }
                    Step(Decode(regs[15], raw, ItOf(nzcv)), raw);
                    continue;
                }
            }
            const auto* ret = enter(this, base + resume, base, cache.jumps);
            resume = 0;
            if (!ret) {
                ++stats.indirect_misses;
                visitor.Leave();
                continue;
            }
            const auto& site = *cache.SiteAt(jit::ReturnSiteIndex(ret - base));
            budget += site.refund;
            if (site.exit == jit::Exit::Budget) {
                regs[15] = site.resume;
                tail = true;
            } else if (site.exit == jit::Exit::Link) {
                regs[15] = site.resume;
                link = site.PatchOffset();
                ++stats.link_exits;
            } else if (site.exit == jit::Exit::Guard) {
                if (site.instruction.stale_flags) RecoverFlags(site.recipe, regs, nzcv);
            } else if ((site.instruction.word >> 24) == 0xEF && !site.instruction.it_state) {
                // An unconditional SVC has no continuation or retry state. Copy only
                // the callback arguments and leave the visit before calling the host.
                ++stats.slow_executions;
                regs[15] = site.instruction.next;
                const auto imm = site.instruction.word & 0xFFFFFF, raw = site.instruction.raw;
                visitor.Leave();
                Service(imm, raw);
                continue;
            } else {
                resume = Slow(&site);
                continue;
            }
            visitor.Leave();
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
            HookScope::RestoreHost(*this);
            result.executed += slice - budget;
        }
        Export();
        vfp.fpscr |= fpscr_nzcv;
        return result;
    }

    JitCache::Impl& cache;
    const InstructionSource& instructions;
    Host* host;
    decltype(CpuOptions::register_svc) register_svc;
    std::atomic<bool> halt{false};
    Visitor visitor;
    CpuStats stats;
};

JitCache::JitCache(AddressSpace& memory, CodeMemory& code, GuestAddress first, std::uint64_t end)
    : impl_(std::make_unique<Impl>(memory, code, first, end)) {}

JitCache::~JitCache() = default;

std::optional<JitCache::Stats> JitCache::TryStats() const {
    const std::unique_lock lock(impl_->mutex, std::try_to_lock);
    if (!lock) return std::nullopt;
    std::size_t bytes = impl_->header;
    for (const auto& region : impl_->regions)
        bytes += region.bytes;
    return Stats{impl_->translations, bytes, impl_->code.Size(), impl_->flushes};
}

JitCpu::JitCpu(JitCache& cache, Host* host, decltype(CpuOptions::register_svc) register_svc, bool integer_divide,
               const InstructionSource* instructions)
    : impl_(std::make_unique<Impl>(*cache.impl_, host, register_svc, integer_divide, instructions)) {}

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

void JitCache::InvalidateCode(GuestAddress start, std::size_t size) {
    impl_->Invalidate(start, size);
}

void JitCpu::InvalidateCode(GuestAddress start, std::size_t size) {
    impl_->cache.Invalidate(start, size);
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
