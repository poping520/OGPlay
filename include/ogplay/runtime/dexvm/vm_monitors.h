#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <vector>

#include "ogplay/runtime/dexvm/interpreter.h"

namespace ogplay::runtime::dexvm {

// Object monitors with owner, recursion and wait set (design 04 §4). The
// state machine mirrors AOSP vm/Sync.cpp lockMonitor/waitMonitor/
// notifyMonitor at the pinned baseline; the thin-lock/fat-lock inflation
// optimisation is deliberately not reproduced.
//
// Owners are interpreter execution context tokens, so "the current thread"
// means "the context this call is running on" whether that is the root
// lifecycle thread or a VmThreadRuntime host thread.

enum class VmWaitOutcome : std::uint8_t {
    notified,     // notify/notifyAll moved us out of the wait set
    timed_out,    // the Clock deadline passed
    interrupted,  // Thread.interrupt: throw InterruptedException
    shut_down,    // teardown woke every waiter
};

// Monotonic milliseconds from the unified Clock. Timed waits refuse to run
// without one rather than reading a host wall clock.
using VmMonotonicMillis = std::function<std::int64_t()>;
using VmMonotonicNanos = std::function<std::int64_t()>;

// Execution-context token of the root lifecycle thread: the context plain
// Call() uses on the host thread that owns the session. VmThreadRuntime
// allocates guest thread ids from 2 up for the same reason.
inline constexpr std::uint64_t kRootLifecycleToken = 1U;

// Catch-up is capped by elapsed real time during a lifecycle-driver stall.
// Both sources are injected; dexvm never reads a host clock.
enum class VmClockAdvanceMode { delta, target };
using VmClockAdvance = std::function<void(std::int64_t millis)>;

struct VmMonitorSnapshot final {
    std::uint64_t owner{};
    std::size_t recursion{};
    std::size_t waiting{};
    bool shutting_down{};
};

struct VmMonitorDiagnosticSnapshot final {
    std::uint32_t object{};
    std::uint64_t owner{};
    std::uint32_t recursion{};
    std::vector<std::uint64_t> entry_waiters;
    std::vector<std::uint64_t> notify_wait_set;
};

class VmMonitorTable final {
public:
    explicit VmMonitorTable(Interpreter& vm);
    ~VmMonitorTable();
    VmMonitorTable(const VmMonitorTable&) = delete;
    VmMonitorTable& operator=(const VmMonitorTable&) = delete;

    void SetNanoTimeSource(VmMonotonicNanos source);
    [[nodiscard]] VmMonotonicNanos NanoTimeSource() const;
    void SetTimeSource(VmMonotonicMillis source);
    // Thread.sleep/join copy this same session clock. Host waits may schedule
    // rechecks, but only this source decides whether a guest deadline passed.
    [[nodiscard]] VmMonotonicMillis TimeSource() const;

    // Publishes deterministic-clock park coordination (see VmClockAdvance).
    void SetClockAdvance(VmClockAdvance advance, VmClockAdvanceMode mode = VmClockAdvanceMode::delta);
    void SetClockFollowing(bool following);
    void SetRealtimeSource(VmMonotonicMillis source);
    [[nodiscard]] bool HasTimedParkClockSource() const;
    void ObserveClockDriverBlocking(bool blocked);
    [[nodiscard]] bool TryAdvanceClockForTimedPark(std::uint64_t context, std::int64_t deadline_millis) const;

    // monitor-enter / monitor-exit. Enter parks (releasing the execution
    // lock) while another context owns the monitor.
    void Enter(VmObjectRef object, std::uint64_t owner);
    void Exit(VmObjectRef object, std::uint64_t owner);
    [[nodiscard]] bool IsOwner(VmObjectRef object, std::uint64_t owner) const;
    [[nodiscard]] std::size_t HeldCount(std::uint64_t owner) const;

    // Guest uptime deadline, only when the direct owner blocking entry is in a timed Object.wait.
    [[nodiscard]] std::optional<std::int64_t> BlockingOwnerDeadlineMillis(std::uint64_t entrant) const;

    // Object.wait: validates ownership, saves the recursion depth, releases
    // the monitor completely, joins the wait set, and only returns after it
    // has re-acquired the monitor and restored that depth.
    // timeout_millis == 0 waits without a deadline.
    [[nodiscard]] VmWaitOutcome Wait(VmObjectRef object, std::uint64_t owner, std::int64_t timeout_millis);
    void Notify(VmObjectRef object, std::uint64_t owner);
    void NotifyAll(VmObjectRef object, std::uint64_t owner);
    // GC has the VM execution lock and never acquires guest monitor ownership.
    void NotifyForGc(VmObjectRef object);

    // Thread.interrupt (AOSP vm/Thread.cpp dvmThreadInterrupt): raise the
    // flag, then wake the target if it is parked.
    void Interrupt(std::uint64_t owner);
    // Parked threads re-evaluate their wake predicates without a lost wakeup.
    void WakeParked();
    // Called under the thread runtime state lock. Zero denotes an untimed park.
    void ParkThread(std::unique_lock<std::mutex>& state, std::uint64_t owner, const VmMonotonicMillis& clock,
                    std::int64_t deadline);
    void WakeThreadWaiters();
    std::size_t NotifyClockAdvanced(std::int64_t uptime_millis);
    [[nodiscard]] bool Interrupted(std::uint64_t owner) const;
    [[nodiscard]] bool ClearInterrupt(std::uint64_t owner);

    // A finished thread must not keep other threads out of its monitors.
    void ReleaseAll(std::uint64_t owner);

    // Teardown: wake every waiter with shut_down and refuse new parking.
    void Shutdown();
    [[nodiscard]] bool ShuttingDown() const;

    // Diagnostics: how many contexts sit in the wait set of this object.
    [[nodiscard]] std::size_t WaitingCount(VmObjectRef object) const;
    [[nodiscard]] VmMonitorSnapshot Snapshot(VmObjectRef object) const;
    [[nodiscard]] std::optional<bool> TryInterrupted(std::uint64_t owner) const;
    [[nodiscard]] std::optional<std::vector<VmMonitorDiagnosticSnapshot>> TrySnapshotAll() const;
    void ReleaseDeadForGc(const std::function<bool(VmObjectRef)>& dead);

private:
    friend class VmClockDriverWaitScope;
    void ChangeClockDriverWait(bool entered);

    class Impl;
    std::unique_ptr<Impl> impl_;
};

// The driver can remain unable to advance frames while temporarily reacquiring
// the VM lock to pump callbacks in a synchronous worker wait.
class VmClockDriverWaitScope final {
public:
    explicit VmClockDriverWaitScope(VmMonitorTable* monitors);
    ~VmClockDriverWaitScope();
    VmClockDriverWaitScope(const VmClockDriverWaitScope&) = delete;
    VmClockDriverWaitScope& operator=(const VmClockDriverWaitScope&) = delete;

private:
    VmMonitorTable* monitors_;
};

}  // namespace ogplay::runtime::dexvm
