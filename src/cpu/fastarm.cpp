#include "ogplay/cpu/fastarm.h"

#include <algorithm>
#include <atomic>
#include <exception>
#include <mutex>
#include <utility>

#include "fastarm/code_memory.h"
#include "ogplay/base/perf_counters.h"
#include "ogplay/cpu/execution_budget.h"
#include "ogplay/hal/clock.h"

namespace ogplay::cpu {
namespace {
using base::PerfAdd;
using base::PerfCounter;
using memory::GuestAddress;
using memory::GuestRange;
constexpr std::uint32_t kThumb = 1U << 5;

using Snapshot = std::optional<std::vector<CpuCacheSnapshot>>;
using Svc = decltype(fastarm::CpuOptions::register_svc);

template <class Cpu>
struct ProcessorState {
    explicit ProcessorState(Cpu& cpu) : cpu(cpu) {}

    Cpu& cpu;
    std::atomic_bool active{false};
    bool clear_exclusive{};
    struct Page {
        const std::byte* base{};
        std::uint32_t tag{};
    };

    mutable std::array<Page, 16> instructions{};

    void Apply() {
        if (clear_exclusive) {
            cpu.ClearExclusive();
            clear_exclusive = false;
        }
    }
};

#ifdef OGPLAY_FASTARM_JIT
using Processor = ProcessorState<fastarm::JitCpu>;

struct Engine {
    using Cpu = fastarm::JitCpu;
    fastarm::AddressSpace space;
    std::unique_ptr<fastarm::CodeMemory> code = fastarm::AllocateCode(32U << 20);
    fastarm::JitCache cache{space, *code};

    Cpu MakeCpu(fastarm::Host& host, const fastarm::InstructionSource& source, Svc svc) {
        return Cpu(cache, &host, svc, true, &source);
    }

    Snapshot TrySnapshot() const {
        const auto stats = cache.TryStats();
        if (!stats) return std::nullopt;
        return std::vector<CpuCacheSnapshot>{{0, stats->capacity_bytes, stats->used_bytes, stats->flushes,
                                              hal::Clock::SteadyTimestampNs(), stats->translations}};
    }

    static constexpr bool shared = true;

    void Invalidate(GuestRange range, const std::vector<Processor*>&) {
        cache.InvalidateCode(fastarm::GuestAddress{range.Start().Value()}, range.Size());
    }
};
#else
// Only the interpreter's owner may touch its private translator.
struct Processor : ProcessorState<fastarm::Cpu> {
    using ProcessorState::ProcessorState;

    std::size_t count{};
    struct Range {
        std::uint64_t start, end;
    };

    std::array<Range, 16> ranges{};

    void Queue(GuestRange range) noexcept {
        const Range next{range.Start().Value(), range.EndExclusive()};
        if (count) {
            auto& last = ranges[count - 1];
            if (next.start <= last.end && last.start <= next.end) {
                last = {std::min(last.start, next.start), std::max(last.end, next.end)};
                return;
            }
        }
        if (count == ranges.size()) {
            ranges[0] = {0, memory::kGuestAddressSpaceSize};
            count = 1;
        } else {
            ranges[count++] = next;
        }
    }

    void Apply() {
        ProcessorState::Apply();
        if (!count) return;
        for (std::size_t i = 0; i < count; ++i) {
            const auto [start, end] = ranges[i];
            cpu.InvalidateCode(fastarm::GuestAddress{static_cast<std::uint32_t>(start)}, end - start);
        }
        count = 0;
    }
};

struct Engine {
    using Cpu = fastarm::Cpu;
    fastarm::AddressSpace space;

    Cpu MakeCpu(fastarm::Host& host, const fastarm::InstructionSource& source, Svc svc) {
        return Cpu(space, &host, {.instructions = &source, .integer_divide = true, .register_svc = svc});
    }

    Snapshot TrySnapshot() const { return std::nullopt; }

    static constexpr bool shared = false;

    void Invalidate(GuestRange range, const std::vector<Processor*>& processors) {
        for (auto* p : processors)
            p->Queue(range);
    }
};
#endif

}  // namespace

class FastArmExecutionContext::Impl final : public memory::MappingBarrier {
public:
    Impl(std::size_t maximum, std::shared_ptr<ExecutionBudget> limit) : budget(std::move(limit)), maximum_(maximum) {
        if (!maximum) throw std::invalid_argument("FastArm requires at least one processor");
    }

    void Register(Processor& processor, memory::MemoryBus& bus) {
        std::call_once(bind_, [&] {
            bus_ = &bus;
            reads_ = bus.DirectReadPageTable();
            writes_ = bus.DirectPageTable();
            subscription_ = bus.RegisterMappingBarrier(*this);
            fenced = static_cast<bool>(subscription_);
            if (!fenced) {
                // A bus without a pre-mutation fence can only be used through checked accesses.
                reads_ = writes_ = nullptr;
                subscription_ = bus.ObserveMappingChanges([this](GuestRange range) {
                    Pause();
                    Refresh(range);
                    Resume();
                });
            }
        });
        if (&bus != bus_) throw std::invalid_argument("FastArm CPUs must share one process memory bus");
        const std::scoped_lock lock(mutex_);
        if (processors_.size() >= maximum_) throw std::runtime_error("FastArm processor limit reached");
        processors_.push_back(&processor);
    }

    void Detach() { subscription_.reset(); }

    void Retire(Processor& processor) {
        const std::scoped_lock lock(mutex_);
        std::erase(processors_, &processor);
    }

    // SC is intentional: a reader must observe the pause or the writer must
    // observe the reader. No shared counter is modified by entering a CPU.
    void Enter(Processor& processor) {
        for (;;) {
            processor.active.store(true);
            if (!paused_.load()) break;
            Leave(processor);
            const std::scoped_lock wait(mutex_);
        }
        processor.Apply();
    }

    void Leave(Processor& processor) noexcept {
        processor.active.store(false);
        if (paused_.load()) processor.active.notify_one();
    }

    void Pause() noexcept override {
        mutex_.lock();
        paused_.store(true);
        for (auto* p : processors_)
            if (p->active.load()) p->cpu.RequestHalt();
        for (auto* p : processors_)
            p->active.wait(true);
    }

    void Resume() noexcept override {
        paused_.store(false);
        mutex_.unlock();
    }

    void Refresh(GuestRange range) noexcept override {
        static_assert(fastarm::AddressSpace::kPageBits == memory::kGuestPageBits);
        auto& space = engine.space;
        if (reads_ || writes_) {
            const auto first = range.Start().Value() >> memory::kGuestPageBits;
            const auto last = (range.EndExclusive() - 1) >> memory::kGuestPageBits;
            bool base_set = false;
            for (auto page = first; page <= last; ++page) {
                auto* read = reads_ ? (*reads_)[page] : nullptr;
                auto* write = writes_ ? (*writes_)[page] : nullptr;
                const auto address = page << memory::kGuestPageBits;
                // All published pages share one reservation. Restore republishes the whole range.
                if (!base_set && (read || write)) {
                    space.SetDirectBase(
                        reinterpret_cast<void*>(reinterpret_cast<std::uintptr_t>(read ? read : write) - address));
                    base_set = true;
                }
                // Keep demand-zero tables sparse even on initial attachment and restore.
                if (read || write || space.ReadTable()[page] || space.WriteTable()[page])
                    space.SetDataPage(fastarm::GuestAddress{address}, read, write);
            }
        }
        engine.Invalidate(range, processors_);
        for (auto* p : processors_) {
            p->instructions = {};
            p->clear_exclusive = true;
        }
    }

    void Invalidate(GuestRange range) {
        // Only private translators need a pause to publish to their owners.
        if constexpr (!Engine::shared) Pause();
        engine.Invalidate(range, processors_);
        if constexpr (!Engine::shared) Resume();
    }

    Engine engine;
    bool fenced{};
    const std::shared_ptr<ExecutionBudget> budget;

private:
    const std::size_t maximum_;
    std::once_flag bind_;
    memory::MemoryBus* bus_{};
    memory::DirectMemoryPageTable *reads_{}, *writes_{};
    std::mutex mutex_;
    std::vector<Processor*> processors_;
    std::atomic_bool paused_{false};
    memory::MappingChangeSubscription subscription_;
};

FastArmExecutionContext::FastArmExecutionContext(std::size_t maximum, std::shared_ptr<ExecutionBudget> budget)
    : impl_(std::make_unique<Impl>(maximum, std::move(budget))) {}

FastArmExecutionContext::~FastArmExecutionContext() {
    // Join any memory callback before the barrier's lifetime ends.
    impl_->Detach();
}

std::optional<std::vector<CpuCacheSnapshot>> FastArmExecutionContext::TrySnapshot() const {
    return impl_->engine.TrySnapshot();
}

class FastArmCpu::Impl final : public fastarm::Host, public fastarm::InstructionSource {
public:
    Impl(memory::MemoryBus& memory_bus, std::shared_ptr<FastArmExecutionContext> owner)
        : bus(memory_bus), context(std::move(owner)), process(*context->impl_),
          cpu(process.engine.MakeCpu(*this, *this, &Supervisor)), processor{cpu} {
        process.Register(processor, bus);
    }

    ~Impl() override { process.Retire(processor); }

    // The exact budget tail also uses Fetch. Cache the execute check to
    // avoid taking the shared ledger lock for each of its instructions.
    template <class T>
    T FetchValue(GuestAddress address) const {
        constexpr auto shift = memory::kGuestPageBits;
        const auto tag = address.Value() >> shift;
        auto& page = processor.instructions[tag % processor.instructions.size()];
        if (page.tag != tag || !page.base) {
            const auto* base = process.fenced ? bus.InstructionPage(address) : nullptr;
            if (!base) {
                if constexpr (sizeof(T) == 2)
                    return bus.Fetch16(address, tid);
                else
                    return bus.Fetch32(address, tid);
            }
            page = {base, tag};
        }
        const auto offset = address.Value() & ((1U << shift) - 1);
        const auto* value = reinterpret_cast<const T*>(page.base + offset);
        // Apple libc++ does not support atomic_ref<const T>. Only load through this view.
        return std::atomic_ref(const_cast<T&>(*value)).load(std::memory_order_relaxed);
    }

    // Translation can look beyond an untaken branch. Keep speculative failures
    // separate from data faults. Only FetchFault commits a failed fetch.
    bool Fetch(std::uint32_t pc, std::uint32_t& instruction) const noexcept override {
        const GuestAddress address{pc & ~1U};
        try {
            if (pc & 1U) {
                const auto first = FetchValue<std::uint16_t>(address);
                instruction = first;
                if (first >= 0xe800U)
                    instruction = (std::uint32_t{first} << 16U) | FetchValue<std::uint16_t>(GuestAddress{pc + 1U});
            } else if (pc & 2U) {
                fetch_error = {};
                fetch_fault = {address, memory::AccessType::execute, memory::FaultReason::misaligned, tid};
                return false;
            } else {
                instruction = FetchValue<std::uint32_t>(address);
            }
            return true;
        } catch (const memory::MemoryFault& e) {
            fetch_error = {};
            fetch_fault = {e.Address(), e.Access(), e.Reason(), tid};
        } catch (...) {
            fetch_error = std::current_exception();
        }
        return false;
    }

    template <class F>
    bool Checked(F operation) noexcept {
        try {
            operation();
            return true;
        } catch (const memory::MemoryFault& e) {
            data_fault = CpuFault{e.Address(), e.Access(), e.Reason(), e.ThreadId()};
        } catch (...) {
            // Never unwind through an execution kernel.
            error = std::current_exception();
        }
        return false;
    }

    // GuestRange cannot represent a wrapping scalar. Check the high bytes
    // first, without reading or writing them. If permitted, the first fault
    // is at the start of the unmapped low guard. Other buses own their faults.
    void CheckWrap(GuestAddress address, std::uint32_t size, memory::AccessType access) const {
        const auto remaining = memory::kGuestAddressSpaceSize - address.Value();
        if (size <= remaining) return;
        if (const auto* checked = dynamic_cast<const memory::CheckedMemoryBus*>(&bus)) {
            checked->Validate({address, remaining}, access, tid);
            throw memory::MemoryFault(GuestAddress{}, access, memory::FaultReason::unmapped, tid);
        }
    }

    std::uint64_t Load(GuestAddress a, std::uint32_t size) const {
        switch (size) {
        case 1: return bus.Read8(a, tid);
        case 2: return bus.Read16(a, tid);
        case 4: return bus.Read32(a, tid);
        default: return bus.Read64(a, tid);
        }
    }

    bool ReadMemory(fastarm::GuestAddress address, std::uint32_t size, std::uint32_t& value) override {
        const GuestAddress a{Value(address)};
        return Checked([&] {
            CheckWrap(a, size, memory::AccessType::read);
            value = static_cast<std::uint32_t>(Load(a, size));
        });
    }

    bool ReadExclusive(fastarm::GuestAddress address, std::uint32_t size, std::uint64_t& value) override {
        return Checked([&] { value = Load(GuestAddress{Value(address)}, size); });
    }

    bool WriteMemory(fastarm::GuestAddress address, std::uint32_t size, std::uint32_t value) override {
        const GuestAddress a{Value(address)};
        return Checked([&] {
            CheckWrap(a, size, memory::AccessType::write);
            switch (size) {
            case 1: bus.Write8(a, static_cast<std::uint8_t>(value), tid); break;
            case 2: bus.Write16(a, static_cast<std::uint16_t>(value), tid); break;
            default: bus.Write32(a, value, tid); break;
            }
        });
    }

    bool CompareExchange(fastarm::GuestAddress address, std::uint32_t size, std::uint64_t old, std::uint64_t value,
                         bool& exchanged) override {
        const GuestAddress a{Value(address)};
        return Checked([&] {
            switch (size) {
            case 1:
                exchanged =
                    bus.CompareExchange8(a, static_cast<std::uint8_t>(old), static_cast<std::uint8_t>(value), tid);
                break;
            case 2:
                exchanged =
                    bus.CompareExchange16(a, static_cast<std::uint16_t>(old), static_cast<std::uint16_t>(value), tid);
                break;
            case 4:
                exchanged =
                    bus.CompareExchange32(a, static_cast<std::uint32_t>(old), static_cast<std::uint32_t>(value), tid);
                break;
            default: exchanged = bus.CompareExchange64(a, old, value, tid); break;
            }
        });
    }

    static fastarm::SupervisorAction Supervisor(fastarm::Host& host, std::span<std::uint32_t, 16> regs,
                                                std::uint32_t cpsr, std::uint32_t immediate) {
        return static_cast<Impl&>(host).OnSvc(regs, cpsr, immediate);
    }

    fastarm::SupervisorAction OnSvc(std::span<std::uint32_t, 16> regs, std::uint32_t cpsr, std::uint32_t immediate) {
        const GuestAddress pc{regs[15] - ((cpsr & kThumb) ? 2U : 4U)};
        // Stop never fetches or touches guest memory again. Stay outside
        // the barrier until the next Run unless the hook actually continues.
        process.Leave(processor);
        if (hook.invoke) {
            A32HostCallContext call{regs, tid, pc};
            live = &call;
            live_cpsr = cpsr;
            const auto result = hook.invoke(hook.userdata, immediate, call);
            live = nullptr;
            if (result == HostCallResult::handled) {
                process.Enter(processor);
                ++handled;
                return fastarm::SupervisorAction::Continue;
            }
            host_fault = result == HostCallResult::fault;
        }
        svc_pc = pc;
        return fastarm::SupervisorAction::Stop;
    }

    RunResult Execute(std::uint64_t ticks) {
        using enum fastarm::StopReason;
        using Stop = RunStopReason;
        std::uint64_t consumed{};
        fastarm::RunResult result;
        do {
            try {
                process.Enter(processor);
                result = cpu.Run(ticks - consumed);
            } catch (...) {
                process.Leave(processor);
                throw;
            }
            if (result.reason != SupervisorCall) process.Leave(processor);
            consumed += result.executed;
        } while (result.reason == HaltRequested && !halt.exchange(false));
        if (handled) PerfAdd(PerfCounter::fast_host_calls, std::exchange(handled, 0));
        PerfAdd(PerfCounter::cpu_runs);
        const auto raw = result.instruction;
        if (result.reason == SupervisorCall) {
            PerfAdd(PerfCounter::cpu_exit_host_call);
            return {consumed,
                    std::exchange(host_fault, false) ? Stop::host_call_fault : Stop::supervisor_call,
                    svc_pc,
                    raw,
                    result.svc_immediate,
                    std::nullopt};
        }
        auto& state = cpu.State();
        const GuestAddress pc{state.regs[15]};
        switch (result.reason) {
        case BudgetExhausted:
            PerfAdd(PerfCounter::cpu_exit_budget);
            return {consumed, Stop::budget_exhausted, pc, 0, 0, std::nullopt};
        case HaltRequested:
            PerfAdd(PerfCounter::cpu_exit_halt);
            return {consumed, Stop::halt_requested, pc, 0, 0, std::nullopt};
        default: break;
        }
        PerfAdd(PerfCounter::cpu_exit_other);
        if (result.reason == FetchFault) {
            if (fetch_error) std::rethrow_exception(std::exchange(fetch_error, {}));
            return {consumed, Stop::memory_fault, pc, 0, 0, fetch_fault};
        }
        if (result.reason == MemoryFault) {
            if (error) std::rethrow_exception(std::exchange(error, {}));
            auto fault = std::exchange(data_fault, {});
            if (!fault)
                fault = CpuFault{GuestAddress{Value(result.fault_address)},
                                 result.fault_access == fastarm::AccessType::Read ? memory::AccessType::read
                                                                                  : memory::AccessType::write,
                                 memory::FaultReason::misaligned, tid};
            return {consumed, Stop::memory_fault, pc, raw, 0, fault};
        }
        const bool thumb = state.cpsr & kThumb;
        if (result.reason == Breakpoint) {
            // The library leaves BKPT unretired. The Cpu contract resumes
            // after it, including the corresponding Thumb ITSTATE advance.
            if (thumb) {
                const auto it = ((state.cpsr >> 8) & 0xfcU) | ((state.cpsr >> 25) & 3U);
                const auto next = (it & 7U) ? (it & 0xe0U) | ((it << 1) & 31U) : 0U;
                state.cpsr = (state.cpsr & ~0x0600fc00U) | ((next & 0xfcU) << 8) | ((next & 3U) << 25);
            }
            state.regs[15] += thumb ? 2U : 4U;
            return {consumed + 1, Stop::breakpoint, pc, raw, result.svc_immediate, std::nullopt};
        }
        // Architecturally reserved UDF encodings, distinct from backend gaps.
        const bool udf = thumb ? (raw & 0xffffff00U) == 0xde00U || (raw & 0xfff0f000U) == 0xf7f0a000U
                               : (raw & 0x0ff000f0U) == 0x07f000f0U;
        return {consumed, udf ? Stop::undefined_instruction : Stop::unsupported_instruction, pc, raw, 0, std::nullopt};
    }

    memory::MemoryBus& bus;
    std::shared_ptr<FastArmExecutionContext> context;
    FastArmExecutionContext::Impl& process;
    Engine::Cpu cpu;
    std::atomic_bool halt{false};
    std::uint64_t tid{}, handled{};
    std::uint32_t fpexc{};
    HostCallHook hook{};
    A32HostCallContext* live{};
    std::uint32_t live_cpsr{};
    GuestAddress svc_pc{};
    bool host_fault{};
    Processor processor;
    mutable CpuFault fetch_fault{GuestAddress{}, memory::AccessType::execute, memory::FaultReason::unmapped, 0};
    std::optional<CpuFault> data_fault;
    mutable std::exception_ptr fetch_error;
    std::exception_ptr error;
};

FastArmCpu::FastArmCpu(memory::MemoryBus& bus) : FastArmCpu(bus, std::make_shared<FastArmExecutionContext>(1)) {}

FastArmCpu::FastArmCpu(memory::MemoryBus& bus, std::shared_ptr<FastArmExecutionContext> context) {
    if (!context) throw std::invalid_argument("null FastArm execution context");
    impl_ = std::make_unique<Impl>(bus, std::move(context));
}

FastArmCpu::~FastArmCpu() = default;

RunResult FastArmCpu::Run(std::uint64_t ticks) {
    auto& s = *impl_;
    const auto& budget = s.process.budget;
    if (!budget && ticks) return s.Execute(ticks);
    const GuestAddress pc{s.cpu.State().regs[15]};
    if (s.halt.exchange(false)) return {0, RunStopReason::halt_requested, pc, 0, 0, std::nullopt};
    if (!ticks) return {0, RunStopReason::budget_exhausted, pc, 0, 0, std::nullopt};
    auto lease = budget->Acquire(ticks, s.halt);
    if (!lease) {
        s.halt.store(false);
        return {0, RunStopReason::halt_requested, pc, 0, 0, std::nullopt};
    }
    auto result = s.Execute(lease.Ticks());
    lease.Complete(result.ticks_consumed);
    return result;
}

void FastArmCpu::SetHostCallHook(HostCallHook hook) noexcept {
    impl_->hook = impl_->process.budget ? HostCallHook{} : hook;
}

void FastArmCpu::InvalidateCodeRange(GuestRange range) {
    impl_->process.Invalidate(range);
}

void FastArmCpu::RequestHalt() noexcept {
    impl_->halt.store(true);
    impl_->cpu.RequestHalt();
    if (const auto& budget = impl_->process.budget) budget->Notify();
}

A32State FastArmCpu::GetState() const {
    const auto& core = impl_->cpu.State();
    const auto& vfp = impl_->cpu.Vfp();
    A32State state;
    if (impl_->live) {
        std::array<std::uint32_t, 16> regs;
        std::ranges::copy(impl_->live->registers, regs.begin());
        state.SetCoreRegisters(regs);
        state.SetCpsr(impl_->live_cpsr);
    } else {
        state.SetCoreRegisters(core.regs);
        state.SetCpsr(core.cpsr);
    }
    state.SetExtendedRegisters(vfp.regs);
    state.SetFpscr(vfp.fpscr);
    state.SetThreadId(impl_->tid);
    state.SetFpexc(impl_->fpexc);
    state.SetThreadPointer(GuestAddress{core.thread_pointer});
    return state;
}

void FastArmCpu::SetState(const A32State& state) {
    impl_->cpu.ClearExclusive();
    auto& core = impl_->cpu.State();
    auto& vfp = impl_->cpu.Vfp();
    core.regs = state.CoreRegisters();
    core.cpsr = state.Cpsr();
    core.thread_pointer = state.ThreadPointer().Value();
    vfp.regs = state.ExtendedRegisters();
    vfp.fpscr = state.Fpscr();
    impl_->tid = state.ThreadId();
    impl_->fpexc = state.Fpexc();
}
}  // namespace ogplay::cpu
