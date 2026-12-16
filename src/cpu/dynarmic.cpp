#include "ogplay/cpu/dynarmic.h"
#include "ogplay/base/perf_counters.h"
#include "ogplay/cpu/execution_budget.h"
#include "ogplay/hal/clock.h"
#include "dynarmic_guest_fault.h"

#include <algorithm>
#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <utility>
#include <vector>

#include <dynarmic/interface/A32/a32.h>
#include <dynarmic/interface/A32/coprocessor.h>
#include <dynarmic/interface/exclusive_monitor.h>

namespace ogplay::cpu {
namespace {

inline constexpr std::uint32_t kThumbBit = 1U << 5U;
inline constexpr Dynarmic::HaltReason kCallbackHalt =
    Dynarmic::HaltReason::UserDefined1;
inline constexpr Dynarmic::HaltReason kExternalHalt =
    Dynarmic::HaltReason::UserDefined2;
// Leaves the block at the faulting data access instead of at the block end.
inline constexpr Dynarmic::HaltReason kDataFaultHalt = Dynarmic::HaltReason::MemoryAbort;

struct PendingStop final {
    RunStopReason reason{RunStopReason::undefined_instruction};
    memory::GuestAddress pc;
    std::uint32_t instruction{};
    std::uint32_t immediate{};
    std::optional<CpuFault> fault;
};

class ThreadPointerCoprocessor final : public Dynarmic::A32::Coprocessor {
public:
    explicit ThreadPointerCoprocessor(std::uint32_t& value) noexcept
        : value_(value) {}

    std::optional<Callback> CompileInternalOperation(
        bool, unsigned, Dynarmic::A32::CoprocReg, Dynarmic::A32::CoprocReg,
        Dynarmic::A32::CoprocReg, unsigned) override {
        return std::nullopt;
    }
    CallbackOrAccessOneWord CompileSendOneWord(
        bool, unsigned, Dynarmic::A32::CoprocReg, Dynarmic::A32::CoprocReg,
        unsigned) override {
        return std::monostate{};
    }
    CallbackOrAccessTwoWords CompileSendTwoWords(
        bool, unsigned, Dynarmic::A32::CoprocReg) override {
        return std::monostate{};
    }
    CallbackOrAccessOneWord CompileGetOneWord(
        const bool two, const unsigned opc1, const Dynarmic::A32::CoprocReg crn,
        const Dynarmic::A32::CoprocReg crm, const unsigned opc2) override {
        if (!two && opc1 == 0 && crn == Dynarmic::A32::CoprocReg::C13 &&
            crm == Dynarmic::A32::CoprocReg::C0 && opc2 == 3) {
            return &value_;
        }
        return std::monostate{};
    }
    CallbackOrAccessTwoWords CompileGetTwoWords(
        bool, unsigned, Dynarmic::A32::CoprocReg) override {
        return std::monostate{};
    }
    std::optional<Callback> CompileLoadWords(
        bool, bool, Dynarmic::A32::CoprocReg,
        std::optional<std::uint8_t>) override {
        return std::nullopt;
    }
    std::optional<Callback> CompileStoreWords(
        bool, bool, Dynarmic::A32::CoprocReg,
        std::optional<std::uint8_t>) override {
        return std::nullopt;
    }

private:
    std::uint32_t& value_;
};

}  // namespace

class DynarmicExecutionContext::Impl final {
public:
    explicit Impl(const std::size_t maximum_processors, std::shared_ptr<ExecutionBudget> execution_budget)
        : monitor(maximum_processors), processors(maximum_processors), jits(maximum_processors), snapshots(maximum_processors),
          budget(std::move(execution_budget)) {
        if (maximum_processors == 0) {
            throw std::invalid_argument(
                "Dynarmic execution context requires a processor");
        }
    }

    Dynarmic::ExclusiveMonitor monitor;
    std::mutex mutex;
    std::vector<bool> processors;
    // Protected by mutex, including registration and removal before destruction.
    std::vector<Dynarmic::A32::Jit*> jits;
    std::vector<DynarmicCacheSnapshot> snapshots;
    const std::shared_ptr<ExecutionBudget> budget;
    // Set once, before the cached blocks of every registered JIT are dropped.
    std::atomic_bool precise_data_faults{};
    // Publish before a leased processor can create any reservation. Never
    // shrink: retired IDs can still be conservatively scanned and reused.
    std::atomic<std::size_t> processor_high_water{};
};

DynarmicExecutionContext::DynarmicExecutionContext(
    const std::size_t maximum_processors, std::shared_ptr<ExecutionBudget> budget)
    : impl_(std::make_unique<Impl>(maximum_processors, std::move(budget))) {}

DynarmicExecutionContext::~DynarmicExecutionContext() = default;

std::size_t DynarmicExecutionContext::AcquireProcessor() {
    std::scoped_lock lock(impl_->mutex);
    for (std::size_t index = 0; index < impl_->processors.size(); ++index) {
        if (!impl_->processors[index]) {
            impl_->processors[index] = true;
            impl_->processor_high_water.store(
                std::max(impl_->processor_high_water.load(std::memory_order_relaxed), index + 1),
                std::memory_order_release);
            impl_->snapshots[index] = {index, 0, 0, 0, 0};
            return index;
        }
    }
    throw std::runtime_error("Dynarmic execution context is full");
}

void DynarmicExecutionContext::ReleaseProcessor(
    const std::size_t processor_id) noexcept {
    std::scoped_lock lock(impl_->mutex);
    if (processor_id < impl_->processors.size()) {
        impl_->processors[processor_id] = false;
        impl_->jits[processor_id] = nullptr;
        impl_->monitor.ClearProcessor(processor_id);
    }
}

class DynarmicCpu::Impl final {
public:
    class Callbacks final : public Dynarmic::A32::UserCallbacks {
    public:
        Callbacks(memory::MemoryBus& memory_bus, const std::atomic_bool& precise_data_faults) noexcept
            : memory_bus_(memory_bus),
              precise_data_faults_(precise_data_faults),
              direct_pages_(memory_bus.DirectPageTable()),
              read_pages_(memory_bus.DirectReadPageTable()) {}

        void Attach(Dynarmic::A32::Jit& jit) noexcept { jit_ = &jit; }

        void SetHostCallHook(const HostCallHook hook) noexcept {
            host_call_ = hook;
        }

        void Begin(const std::uint64_t tick_budget,
                   const std::uint64_t thread_id) noexcept {
            ticks_remaining_ = tick_budget;
            ticks_consumed_ = 0;
            thread_id_ = thread_id;
            pending_.reset();
        }

        [[nodiscard]] std::uint64_t TicksConsumed() const noexcept {
            return ticks_consumed_;
        }

        [[nodiscard]] const std::optional<PendingStop>& Pending() const noexcept {
            return pending_;
        }

        [[nodiscard]] memory::DirectMemoryPageTable* DirectPageTable() noexcept {
            return direct_pages_;
        }
        [[nodiscard]] memory::DirectMemoryPageTable* DirectReadPageTable() noexcept {
            return read_pages_;
        }

        std::optional<std::uint32_t> MemoryReadCode(
            const Dynarmic::A32::VAddr address) override {
            try {
                return memory_bus_.Fetch32(memory::GuestAddress{address}, thread_id_);
            } catch (const memory::MemoryFault& fault) {
                RecordFault(fault);
                return std::nullopt;
            }
        }

        std::uint8_t MemoryRead8(const Dynarmic::A32::VAddr address) override {
            return Read<std::uint8_t>(address, &memory::MemoryBus::Read8);
        }
        std::uint16_t MemoryRead16(const Dynarmic::A32::VAddr address) override {
            return Read<std::uint16_t>(address, &memory::MemoryBus::Read16);
        }
        std::uint32_t MemoryRead32(const Dynarmic::A32::VAddr address) override {
            return Read<std::uint32_t>(address, &memory::MemoryBus::Read32);
        }
        std::uint64_t MemoryRead64(const Dynarmic::A32::VAddr address) override {
            return Read<std::uint64_t>(address, &memory::MemoryBus::Read64);
        }

        void MemoryWrite8(const Dynarmic::A32::VAddr address,
                          const std::uint8_t value) override {
            Write(address, value, &memory::MemoryBus::Write8);
        }
        void MemoryWrite16(const Dynarmic::A32::VAddr address,
                           const std::uint16_t value) override {
            Write(address, value, &memory::MemoryBus::Write16);
        }
        void MemoryWrite32(const Dynarmic::A32::VAddr address,
                           const std::uint32_t value) override {
            Write(address, value, &memory::MemoryBus::Write32);
        }
        void MemoryWrite64(const Dynarmic::A32::VAddr address,
                           const std::uint64_t value) override {
            Write(address, value, &memory::MemoryBus::Write64);
        }

        bool MemoryWriteExclusive8(const Dynarmic::A32::VAddr address,
                                   const std::uint8_t value,
                                   const std::uint8_t expected) override {
            return WriteExclusive(address, value, expected,
                                  &memory::MemoryBus::CompareExchange8);
        }
        bool MemoryWriteExclusive16(const Dynarmic::A32::VAddr address,
                                    const std::uint16_t value,
                                    const std::uint16_t expected) override {
            return WriteExclusive(address, value, expected,
                                  &memory::MemoryBus::CompareExchange16);
        }
        bool MemoryWriteExclusive32(const Dynarmic::A32::VAddr address,
                                    const std::uint32_t value,
                                    const std::uint32_t expected) override {
            return WriteExclusive(address, value, expected,
                                  &memory::MemoryBus::CompareExchange32);
        }
        bool MemoryWriteExclusive64(const Dynarmic::A32::VAddr address,
                                    const std::uint64_t value,
                                    const std::uint64_t expected) override {
            return WriteExclusive(address, value, expected,
                                  &memory::MemoryBus::CompareExchange64);
        }

        // Only a guest fault handler can observe or resume registers, so other
        // processes keep dead register writes and unused loads eliminated.
        bool PreciseDataFaults() override { return precise_data_faults_.load(std::memory_order_acquire); }

        void InterpreterFallback(const Dynarmic::A32::VAddr pc,
                                 std::size_t) override {
            RecordStop({RunStopReason::unsupported_instruction,
                        memory::GuestAddress{pc}, InstructionAt(pc), 0, std::nullopt});
        }

        void CallSVC(const std::uint32_t immediate) override {
            const bool thumb = (jit_->Cpsr() & kThumbBit) != 0;
            const auto instruction_size = thumb ? 2U : 4U;
            const auto next_pc = jit_->Regs()[15];
            const auto instruction = thumb ? 0xdf00U | (immediate & 0xffU)
                                           : 0xef000000U | (immediate & 0x00ffffffU);
            const auto pc = memory::GuestAddress{next_pc - instruction_size};
            if (host_call_.invoke != nullptr) {
                A32HostCallContext call{std::span<std::uint32_t, 16>{jit_->Regs()},
                                        thread_id_, pc};
                const auto result = host_call_.invoke(
                    host_call_.userdata, immediate, call);
                if (result == HostCallResult::handled) {
                    base::PerfAdd(base::PerfCounter::fast_host_calls);
                    return;
                }
                if (result == HostCallResult::fault) {
                    RecordStop({RunStopReason::host_call_fault, pc, instruction,
                                immediate, std::nullopt});
                    return;
                }
            }
            RecordStop({RunStopReason::supervisor_call,
                        pc, instruction, immediate, std::nullopt});
        }

        void ExceptionRaised(const Dynarmic::A32::VAddr pc,
                             const Dynarmic::A32::Exception exception) override {
            const auto code = static_cast<std::uint32_t>(exception);
            const bool undefined = detail::IsUndefinedInstruction(code);
            if (undefined || detail::IsUnsupportedInstruction(code)) {
                jit_->SetCpsr(detail::RestoreItState(jit_->Cpsr(), code));
                jit_->Regs()[15] = pc;
                const auto reason =
                    undefined ? RunStopReason::undefined_instruction : RunStopReason::unsupported_instruction;
                const auto immediate = undefined ? (code >> 8U) & 0xffU : 0U;
                RecordStop({reason, memory::GuestAddress{pc}, InstructionAt(pc), immediate, std::nullopt});
                return;
            }
            using Exception = Dynarmic::A32::Exception;
            const auto reason = exception == Exception::Breakpoint
                                    ? RunStopReason::breakpoint
                                : exception == Exception::DecodeError
                                    ? RunStopReason::backend_error
                                : exception == Exception::UndefinedInstruction ||
                                  exception == Exception::UnpredictableInstruction
                                    ? RunStopReason::undefined_instruction
                                    : RunStopReason::unsupported_instruction;
            RecordStop(
                {reason, memory::GuestAddress{pc}, InstructionAt(pc),
                 static_cast<std::uint32_t>(exception), std::nullopt});
        }

        void AddTicks(const std::uint64_t ticks) override {
            const auto consumed = std::min(ticks, ticks_remaining_);
            ticks_consumed_ += consumed;
            ticks_remaining_ -= consumed;
        }

        std::uint64_t GetTicksRemaining() override { return ticks_remaining_; }

    private:
        // Diagnostic reads must not replace the original stop with a new fault.
        [[nodiscard]] std::uint32_t InstructionAt(const std::uint32_t pc) noexcept {
            try {
                const memory::GuestAddress address{pc};
                if ((jit_->Cpsr() & kThumbBit) == 0) {
                    return memory_bus_.Fetch32(address, thread_id_);
                }
                const auto first = memory_bus_.Fetch16(address, thread_id_);
                if ((first & 0xf800U) < 0xe800U) return first;
                return (static_cast<std::uint32_t>(first) << 16U) |
                       memory_bus_.Fetch16(address.Add(2), thread_id_);
            } catch (...) {
                return 0;
            }
        }

        template <typename UInt>
        using ReadFunction = UInt (memory::MemoryBus::*)(memory::GuestAddress,
                                                         std::uint64_t);

        template <typename UInt>
        [[nodiscard]] UInt Read(const Dynarmic::A32::VAddr address,
                                const ReadFunction<UInt> function) {
            try {
                // Exclusive loads use backend callbacks even with page tables.
                // Borrow the same published backing as ordinary JIT loads.
                if constexpr (std::endian::native == std::endian::little) {
                    if (auto* storage = DirectStorage<UInt>(read_pages_, address)) {
                        UInt value{};
                        std::memcpy(&value, storage, sizeof(value));
                        return value;
                    }
                }
                return (memory_bus_.*function)(memory::GuestAddress{address}, thread_id_);
            } catch (const memory::MemoryFault& fault) {
                RecordFault(fault);
                return 0;
            }
        }

        template <typename UInt>
        using WriteFunction = void (memory::MemoryBus::*)(memory::GuestAddress, UInt,
                                                          std::uint64_t);

        template <typename UInt>
        void Write(const Dynarmic::A32::VAddr address, const UInt value,
                   const WriteFunction<UInt> function) {
            try {
                (memory_bus_.*function)(memory::GuestAddress{address}, value, thread_id_);
            } catch (const memory::MemoryFault& fault) {
                RecordFault(fault);
            }
        }

        template <typename UInt>
        [[nodiscard]] bool WriteExclusive(
            const Dynarmic::A32::VAddr address, const UInt value,
            const UInt expected,
            bool (memory::MemoryBus::*compare_exchange)(memory::GuestAddress, UInt, UInt,
                                                        std::uint64_t)) {
            try {
                if constexpr (std::endian::native == std::endian::little) {
                    static_assert(std::atomic_ref<UInt>::is_always_lock_free);
                    static_assert(std::atomic_ref<UInt>::required_alignment <= sizeof(UInt));
                    if (address % sizeof(UInt) == 0) {
                        if (auto* storage = DirectStorage<UInt>(direct_pages_, address)) {
                            auto& scalar = *reinterpret_cast<UInt*>(storage);
                            auto comparison = expected;
                            return std::atomic_ref<UInt>(scalar).compare_exchange_strong(
                                comparison, value, std::memory_order_seq_cst);
                        }
                    }
                }
                const auto guest_address = memory::GuestAddress{address};
                return (memory_bus_.*compare_exchange)(guest_address, expected, value,
                                                       thread_id_);
            } catch (const memory::MemoryFault& fault) {
                RecordFault(fault);
                return false;
            }
        }

        template <typename UInt>
        [[nodiscard]] static std::uint8_t* DirectStorage(
            const memory::DirectMemoryPageTable* table,
            const Dynarmic::A32::VAddr address) noexcept {
            constexpr auto page_size = std::size_t{1} << memory::kGuestPageBits;
            const auto offset = address & (page_size - 1);
            if (table == nullptr || offset > page_size - sizeof(UInt)) return nullptr;
            auto* page = (*table)[address >> memory::kGuestPageBits];
            return page == nullptr ? nullptr : page + offset;
        }

        void RecordFault(const memory::MemoryFault& fault) {
            if (!pending_.has_value()) {
                pending_ = PendingStop{
                    RunStopReason::memory_fault,
                    memory::GuestAddress{jit_->Regs()[15]},
                    0,
                    0,
                    CpuFault{fault.Address(), fault.Access(), fault.Reason(),
                             fault.ThreadId()}};
            }
            // A fetch fault is raised while translating; earlier instructions still run.
            jit_->HaltExecution(fault.Access() == memory::AccessType::execute ? kCallbackHalt
                                                                              : kCallbackHalt | kDataFaultHalt);
        }

        void RecordStop(PendingStop stop) {
            if (!pending_.has_value()) pending_ = std::move(stop);
            jit_->HaltExecution(kCallbackHalt);
        }

        memory::MemoryBus& memory_bus_;
        const std::atomic_bool& precise_data_faults_;
        memory::DirectMemoryPageTable* direct_pages_;
        memory::DirectMemoryPageTable* read_pages_;
        Dynarmic::A32::Jit* jit_{};
        std::uint64_t thread_id_{};
        std::uint64_t ticks_remaining_{};
        std::uint64_t ticks_consumed_{};
        std::optional<PendingStop> pending_;
        HostCallHook host_call_{};
    };

    struct ProcessorLease final {
        explicit ProcessorLease(std::shared_ptr<DynarmicExecutionContext> owner)
            : context(std::move(owner)), id(context->AcquireProcessor()) {}
        ~ProcessorLease() { Release(); }
        void Release() {
            if (context) { context->ReleaseProcessor(id); context.reset(); }
        }
        std::shared_ptr<DynarmicExecutionContext> context;
        std::size_t id;
    };

    Impl(memory::MemoryBus& memory_bus,
         std::shared_ptr<DynarmicExecutionContext> execution_context)
        : context(std::move(execution_context)),
          processor_lease(context),
          processor_id(processor_lease.id),
          callbacks(memory_bus, context->impl_->precise_data_faults),
          jit(MakeConfig(callbacks, thread_pointer, *context, processor_id)) {
        callbacks.Attach(jit);
        mapping_subscription = memory_bus.ObserveMappingChanges([this](memory::GuestRange range) {
            jit.InvalidateCacheRange(range.Start().Value(), static_cast<std::size_t>(range.Size()));
        });
        std::scoped_lock lock(context->impl_->mutex);
        context->impl_->jits[processor_id] = &jit;
    }

    ~Impl() {
        mapping_subscription.reset();
        processor_lease.Release();
    }

    static Dynarmic::A32::UserConfig MakeConfig(
        Callbacks& callbacks, std::uint32_t& thread_pointer,
        DynarmicExecutionContext& context, const std::size_t processor_id) {
        Dynarmic::A32::UserConfig config{&callbacks};
        config.processor_id = processor_id;
        config.global_monitor = &context.impl_->monitor;
        config.arch_version = Dynarmic::A32::ArchVersion::v7;
        config.always_little_endian = true;
        config.page_table = callbacks.DirectPageTable();
#if defined(__aarch64__) || defined(_M_ARM64) || (defined(_WIN32) && defined(_M_X64)) ||                               \
    (defined(__linux__) && defined(__x86_64__) && !defined(__ANDROID__))
        config.read_page_table = callbacks.DirectReadPageTable();
#endif
#if defined(__aarch64__) || defined(_M_ARM64)
        static_assert(std::atomic<std::size_t>::is_always_lock_free);
        static_assert(sizeof(std::atomic<std::size_t>) == sizeof(std::size_t));
        config.exclusive_processor_bound = &context.impl_->processor_high_water;
        config.inline_exclusive_memory = true;
#endif
        config.detect_misaligned_access_via_page_table =
            8U | 16U | 32U | 64U;
        config.only_detect_misalignment_via_page_table_on_page_boundary = true;
        // Checked only after a callback fallback, so direct page accesses pay nothing.
        // PreciseDataFaults decides whether accesses also fence register elimination.
        config.check_halt_on_memory_access = true;
        config.enable_cycle_counting = true;
        // 16 MiB was exhausted by real titles at steady state: Dynarmic clears
        // the whole cache when full and recompiles hot blocks every frame.
        // Dynarmic caps the cache at 128 MiB; the mapping is committed lazily.
        config.code_cache_size = 64U * 1024U * 1024U;
        config.coprocessors[15] =
            std::make_shared<ThreadPointerCoprocessor>(thread_pointer);
        return config;
    }

    std::shared_ptr<DynarmicExecutionContext> context;
    ProcessorLease processor_lease;
    std::size_t processor_id{};
    Callbacks callbacks;
    std::uint32_t thread_pointer{};
    Dynarmic::A32::Jit jit;
    memory::MappingChangeSubscription mapping_subscription;
    std::uint64_t thread_id{};
    std::uint32_t fpexc{};
};

DynarmicCpu::DynarmicCpu(memory::MemoryBus& memory_bus)
    : DynarmicCpu(memory_bus,
                  std::make_shared<DynarmicExecutionContext>(1)) {}

DynarmicCpu::DynarmicCpu(
    memory::MemoryBus& memory_bus,
    std::shared_ptr<DynarmicExecutionContext> context)
    : impl_(nullptr) {
    if (!context) {
        throw std::invalid_argument("Dynarmic execution context is null");
    }
    impl_ = std::make_unique<Impl>(memory_bus, std::move(context));
}

DynarmicCpu::~DynarmicCpu() = default;

RunResult DynarmicCpu::Run(const std::uint64_t tick_budget) {
    const auto pc = memory::GuestAddress{impl_->jit.Regs()[15]};
    if (halt_requested_.exchange(false)) {
        impl_->jit.ClearHalt(kExternalHalt);
        return {0, RunStopReason::halt_requested, pc, 0, 0, std::nullopt};
    }
    if (tick_budget == 0) {
        return {0, RunStopReason::budget_exhausted, pc, 0, 0, std::nullopt};
    }

    const auto& budget = impl_->context->impl_->budget;
    auto lease = budget ? budget->Acquire(tick_budget, halt_requested_) : ExecutionBudget::Lease{};
    if (budget && !lease) {
        halt_requested_.store(false);
        impl_->jit.ClearHalt(kExternalHalt);
        return {0, RunStopReason::halt_requested, pc, 0, 0, std::nullopt};
    }
    impl_->callbacks.Begin(budget ? lease.Ticks() : tick_budget, impl_->thread_id);
    impl_->jit.ClearHalt(kCallbackHalt | kDataFaultHalt | kExternalHalt);
    auto halt_reason = impl_->jit.Run();
    // A concurrent invalidation can interrupt before the first guest tick.
    // It is internal maintenance, not the runner's "CPU made no progress".
    while (halt_reason == Dynarmic::HaltReason::CacheInvalidation &&
           impl_->callbacks.TicksConsumed() == 0 &&
           !impl_->callbacks.Pending().has_value() && !halt_requested_.load()) {
        halt_reason = impl_->jit.Run();
    }
    const auto ticks = impl_->callbacks.TicksConsumed();
    if (budget) lease.Complete(ticks);
    // Dynarmic consumes CacheInvalidation under its own mutex. Clearing that
    // bit here could lose a new request published after Run() returned.
    impl_->jit.ClearHalt(halt_reason & ~Dynarmic::HaltReason::CacheInvalidation);
#ifdef OGPLAY_DYNARMIC_CACHE_STATS
    const auto cache = impl_->jit.CacheStatistics();
    { std::unique_lock lock(impl_->context->impl_->mutex, std::try_to_lock);
      if (lock.owns_lock()) impl_->context->impl_->snapshots[impl_->processor_id] = {impl_->processor_id, cache[0], cache[1], cache[2], hal::Clock::SteadyTimestampNs()}; }
#endif

    base::PerfAdd(base::PerfCounter::cpu_runs);
    if (impl_->callbacks.Pending().has_value()) {
        auto pending = *impl_->callbacks.Pending();
        base::PerfAdd(pending.reason == RunStopReason::supervisor_call ? base::PerfCounter::cpu_exit_host_call
                                                                       : base::PerfCounter::cpu_exit_other);
        if (pending.fault && pending.fault->access != memory::AccessType::execute) {
            pending.pc = memory::GuestAddress{impl_->jit.Regs()[15]};
        }
        return {ticks, pending.reason, pending.pc, pending.instruction,
                pending.immediate, pending.fault};
    }
    if (Dynarmic::Has(halt_reason, kExternalHalt) ||
        halt_requested_.exchange(false)) {
        base::PerfAdd(base::PerfCounter::cpu_exit_halt);
        return {ticks, RunStopReason::halt_requested,
                memory::GuestAddress{impl_->jit.Regs()[15]}, 0, 0,
                std::nullopt};
    }
    base::PerfAdd(base::PerfCounter::cpu_exit_budget);
    return {ticks, RunStopReason::budget_exhausted,
            memory::GuestAddress{impl_->jit.Regs()[15]}, 0, 0,
            std::nullopt};
}

A32State DynarmicCpu::GetState() const {
    A32State state;
    state.SetCoreRegisters(impl_->jit.Regs());
    state.SetExtendedRegisters(impl_->jit.ExtRegs());
    state.SetCpsr(impl_->jit.Cpsr());
    state.SetFpscr(impl_->jit.Fpscr());
    state.SetFpexc(impl_->fpexc);
    state.SetThreadId(impl_->thread_id);
    state.SetThreadPointer(memory::GuestAddress{impl_->thread_pointer});
    return state;
}

void DynarmicCpu::SetState(const A32State& state) {
    impl_->jit.Regs() = state.CoreRegisters();
    impl_->jit.ExtRegs() = state.ExtendedRegisters();
    impl_->jit.SetCpsr(state.Cpsr());
    impl_->jit.SetFpscr(state.Fpscr());
    impl_->fpexc = state.Fpexc();
    impl_->thread_id = state.ThreadId();
    impl_->thread_pointer = state.ThreadPointer().Value();
}

void DynarmicCpu::RequestHalt() noexcept {
    halt_requested_.store(true);
    if (const auto& budget = impl_->context->impl_->budget) budget->Notify();
    impl_->jit.HaltExecution(kExternalHalt);
}

void DynarmicCpu::SetHostCallHook(const HostCallHook hook) noexcept {
    // HLE/JNI may block or reenter guest code. Under admission control every
    // SVC returns to the runner first, releasing the lease before dispatch.
    impl_->callbacks.SetHostCallHook(impl_->context->impl_->budget ? HostCallHook{} : hook);
}

void DynarmicCpu::RequirePreciseDataFaults() {
    auto& context = *impl_->context->impl_;
    std::scoped_lock lock(context.mutex);
    if (context.precise_data_faults.exchange(true, std::memory_order_acq_rel)) return;
    // Queued like a range invalidation. A block translated before the flag was
    // visible is dropped when its owner next enters or leaves the JIT.
    for (auto* jit : context.jits)
        if (jit) jit->ClearCache();
}

void DynarmicCpu::InvalidateCodeRange(const memory::GuestRange range) {
    std::scoped_lock lock(impl_->context->impl_->mutex);
    for (auto* jit : impl_->context->impl_->jits) {
        if (!jit) continue;
        // This API only queues ranges under Dynarmic's invalidation mutex and
        // atomically halts active execution; the owner performs invalidation.
        jit->InvalidateCacheRange(range.Start().Value(),
                                  static_cast<std::size_t>(range.Size()));
    }
}

}  // namespace ogplay::cpu

namespace ogplay::cpu {
std::optional<std::vector<DynarmicCacheSnapshot>> DynarmicExecutionContext::TrySnapshot() const {
#ifndef OGPLAY_DYNARMIC_CACHE_STATS
    return std::nullopt;
#else
    std::unique_lock lock(impl_->mutex, std::try_to_lock);
    if (!lock.owns_lock()) return std::nullopt;
    std::vector<DynarmicCacheSnapshot> result;
    for (std::size_t i = 0; i < impl_->processors.size() && result.size() < 128; ++i)
        if (impl_->processors[i]) result.push_back(impl_->snapshots[i]);
    return result;
#endif
}
}
