#pragma once

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <utility>
#include "ogplay/cpu/cpu.h"

namespace ogplay::runtime {
class A32SyscallDispatcher;
class GuestThreadLifecycle;
class GuestRealTimer;
struct A32SyscallFrame;
struct A32SyscallOutcome;
struct VirtualChildEvent;
struct VirtualChildDisposition;

struct GuestItimerValue final {
    std::uint64_t interval_ns{}, value_ns{};
};

struct GuestSynchronousSignal final {
    std::uint32_t signal;
    cpu::RunResult stop;
    cpu::A32State registers;
    bool returned{};
};

// Process-owned ARM signal state. Only the owning host thread may Deliver.
// Sending a signal never reads or writes another thread's CPU.
class GuestSignalRuntime final {
public:
    GuestSignalRuntime(memory::AddressSpace&, GuestThreadLifecycle*, std::uint32_t process_id, std::uint32_t user_id);
    ~GuestSignalRuntime();
    void Bind(A32SyscallDispatcher&);
    // Process-directed standard signal; privileged is SEND_SIG_PRIV (timer).
    [[nodiscard]] std::int32_t SendProcess(const A32SyscallFrame&, std::uint32_t signal, bool privileged = false);
    // Disposition and shared SIGCHLD enqueue use a single signal-lock snapshot.
    [[nodiscard]] VirtualChildDisposition QueueChildEvent(const VirtualChildEvent&);
    [[nodiscard]] GuestItimerValue SetRealTimer(GuestItimerValue, const A32SyscallFrame&);
    [[nodiscard]] GuestItimerValue GetRealTimer() const;
    void NotifyClockChanged();
    void ShutdownTimers() noexcept;
    [[nodiscard]] bool TimerWorkerRunning() const;
    void Deliver(cpu::Cpu&);
    // Execution has classified this stop as a user SIGILL or data SIGSEGV.
    [[nodiscard]] bool DeliverSynchronous(cpu::Cpu&, const cpu::RunResult&);
    // Sticky: true once any user SIGSEGV handler was installed.
    [[nodiscard]] bool CatchesDataFaults() const noexcept;
    [[nodiscard]] std::optional<GuestSynchronousSignal> LastSynchronousSignal(std::uint64_t thread_id) const;
    [[nodiscard]] bool Pending(std::uint64_t thread_id) const;
    // Lock-free hint: false means no thread has a pending signal.
    [[nodiscard]] bool AnyPending() const noexcept;
    // True only when Deliver would act now: a running thread with an unmasked signal.
    [[nodiscard]] bool Deliverable(std::uint64_t thread_id) const;
    // Called on the sender after each accepted signal, outside the signal
    // state lock, so owners parked in host waits can be woken. Replacing the
    // observer waits for a call in flight.
    void SetSendObserver(std::function<void()> observer);
    void Inherit(std::uint64_t parent, std::uint64_t child);
    // Blocked-signal mask of a thread (bit n-1 for signal n). A vfork child
    // shares its parent's thread, so the parent's mask is saved and restored
    // around the child.
    [[nodiscard]] std::uint64_t Mask(std::uint64_t thread_id) const;
    void SetMask(std::uint64_t thread_id, std::uint64_t mask);
    void Retire(std::uint64_t thread_id);
    void RecordRestartableWait(const A32SyscallFrame&);
    struct SleepResult final {
        std::chrono::nanoseconds remaining;
        bool interrupted;
        bool waited;
    };
    // Wait without consuming a pending signal; delivery stays on the owner CPU.
    [[nodiscard]] SleepResult Sleep(std::uint64_t thread_id, std::chrono::nanoseconds duration);
    static constexpr std::uint64_t kPollTicks = 50000;
private:
    class Impl;
    std::shared_ptr<Impl> impl_;
    std::shared_ptr<GuestRealTimer> timer_;
};

// Declare after Clock/lifecycle dependencies so constructor-failure unwinding
// joins the helper before those dependencies retire. Shutdown is idempotent.
class GuestSignalTimerScope final {
public:
    explicit GuestSignalTimerScope(std::shared_ptr<GuestSignalRuntime> runtime) : runtime_(std::move(runtime)) {}

    ~GuestSignalTimerScope() {
        if (runtime_) runtime_->ShutdownTimers();
    }

    GuestSignalTimerScope(const GuestSignalTimerScope&) = delete;
    GuestSignalTimerScope& operator=(const GuestSignalTimerScope&) = delete;

private:
    std::shared_ptr<GuestSignalRuntime> runtime_;
};
} // namespace ogplay::runtime
