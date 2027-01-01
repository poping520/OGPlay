#include "ogplay/base/cpu_time.h"
// Object monitors with owner, recursion and wait set (04 §4). The wait
// sequence follows AOSP vm/Sync.cpp waitMonitor step for step: check
// ownership, join the wait set, save and clear the recursion count, release
// the monitor, park, then re-acquire the monitor and restore the count
// before returning or throwing.

#include "ogplay/runtime/dexvm/vm_monitors.h"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <limits>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include "ogplay/hal/clock.h"
#include "ogplay/runtime/dexvm/vm_threads.h"

namespace ogplay::runtime::dexvm {
namespace {

enum class ParkKind { monitor, thread };

struct Park {
    ParkKind kind;
    std::int64_t deadline;
    std::condition_variable cv{};
    bool signaled{};

    void Wake() {
        signaled = true;
        cv.notify_one();
    }
};

struct Monitor final {
    std::uint64_t owner{};
    std::int32_t recursion{};
    // Wait set in arrival order; notify() wakes the head (AOSP appends to
    // the tail and signals from the head).
    struct Waiter {
        std::uint64_t token;
        std::int64_t deadline_millis;

        bool operator==(std::uint64_t context) const { return token == context; }
    };

    std::deque<Waiter> wait_set;
    // Contexts blocked in monitor-enter (or re-acquiring after wait). Unlike
    // wait_set, these have an actual wait-for edge to owner.
    std::deque<std::uint64_t> entry_waiters;

    [[nodiscard]] bool CanAcquire(const std::uint64_t entrant) const {
        return recursion == 0 ? entry_waiters.empty() || entry_waiters.front() == entrant : owner == entrant;
    }
};

}  // namespace

class VmMonitorTable::Impl final {
public:
    Interpreter* vm{};
    VmMonotonicMillis now;
    VmMonotonicNanos now_nanos;
    VmClockAdvance advance;
    VmClockAdvanceMode advance_mode{};
    VmMonotonicMillis realtime;
    bool driver_blocked{};
    std::size_t driver_wait_depth{};
    std::int64_t stall_realtime{};
    std::int64_t stall_uptime{};
    mutable std::mutex mutex;
    mutable std::mutex clock_advance_mutex;
    // Leaf lock: a waiter registers before dropping its predicate lock. No
    // predicate lock, execution lock or advance callback is acquired under it.
    std::mutex park_mutex;
    std::vector<Park*> parks;
    bool stalled{}, following{};

    Park* Leader() {
        Park* first = nullptr;
        if (stalled) {
            for (auto* p : parks)
                if (p->deadline && (!first || p->deadline < first->deadline)) first = p;
        }
        return first;
    }

    void SetStalled(bool value) {
        const std::lock_guard lock(park_mutex);
        if (stalled == value) return;
        stalled = value;
        if (auto* leader = Leader()) leader->cv.notify_one();
    }

    void Wake(ParkKind kind = ParkKind::monitor) {
        const std::lock_guard lock(park_mutex);
        for (auto* p : parks)
            if (p->kind == kind) p->Wake();
    }

    void Wait(std::unique_lock<std::mutex>& state, std::uint64_t owner, ParkKind kind, const VmMonotonicMillis& clock,
              std::int64_t deadline) {
        using namespace std::chrono;
        const auto steady = vm->ExecutionDeadlineNs(owner);
        Park park{kind, deadline};
        std::unique_lock lock(park_mutex);
        if (deadline && deadline <= clock()) return;
        parks.push_back(&park);
        state.unlock();

        // A supplied Clock callback may throw with the registry unlocked.
        // Never leave a stack pointer behind, including on that path.
        struct Registration {
            Impl& table;
            Park& park;
            std::unique_lock<std::mutex>& lock;
            std::unique_lock<std::mutex>& state;

            ~Registration() {
                if (!lock.owns_lock()) lock.lock();
                const bool handoff = table.Leader() == &park;
                std::erase(table.parks, &park);
                if (handoff) {
                    if (auto* next = table.Leader()) next->cv.notify_one();
                }
                lock.unlock();
                state.lock();
            }
        } registration{*this, park, lock, state};

        base::OffCpuScope off_cpu;
        // A stall needs one ticking source even if the first timeout is far
        // away. Re-elect the earliest waiter as parks enter and leave.
        std::optional<std::int64_t> last_timeout_start;
        while (!park.signaled) {
            auto delay = nanoseconds::max();
            if (steady) {
                const auto now = hal::Clock::SteadyTimestampNs();
                if (now >= steady) break;
                delay = nanoseconds(std::min<std::uint64_t>(steady - now, INT64_MAX));
            }
            std::optional<std::int64_t> start;
            if (deadline) {
                if (following) start = now_nanos();
                const auto left = deadline - (start ? *start / 1'000'000 : clock());
                if (left <= 0) break;
                auto remaining = nanoseconds(milliseconds(std::min<std::int64_t>(left, 86400000)));
                if (start) remaining -= nanoseconds(*start % 1'000'000);
                // A stepped or capped clock may stay just short of the deadline.
                if (!start || start == last_timeout_start)
                    remaining = std::max(remaining, nanoseconds(milliseconds(10)));
                delay = std::min(delay, remaining);
            }
            const bool tick = Leader() == &park;
            if (tick) delay = std::min(delay, nanoseconds(milliseconds(4)));
            if (delay == nanoseconds::max()) {
                park.cv.wait(lock);
            } else if (park.cv.wait_for(lock, delay) == std::cv_status::timeout) {
                last_timeout_start = start;
                if (!tick || Leader() != &park) {
                    if (start && following) continue;
                    break;
                }
                lock.unlock();
                static_cast<void>(vm->Monitors().TryAdvanceClockForTimedPark(owner, deadline));
                lock.lock();
            }
        }
    }
    std::unordered_map<std::uint32_t, std::unique_ptr<Monitor>> monitors;
    std::unordered_set<std::uint64_t> interrupted;
    // Contexts that have been woken out of a wait set and must not be
    // notified again until they re-enter one.
    std::unordered_set<std::uint64_t> woken;
    bool shutting_down{};

    [[nodiscard]] bool ClockDriverStalled() const noexcept { return driver_blocked || driver_wait_depth != 0; }

    // Called with clock_advance_mutex held on entry to a new stall.
    void BeginClockDriverStall() {
        if (!realtime) return;
        VmMonotonicMillis uptime;
        {
            const std::lock_guard guard(mutex);
            uptime = now;
        }
        stall_realtime = realtime();
        stall_uptime = uptime ? uptime() : 0;
    }

    [[nodiscard]] Monitor& MonitorFor(const VmObjectRef object) {
        auto& slot = monitors[object.Value()];
        if (!slot) slot = std::make_unique<Monitor>();
        return *slot;
    }

    [[nodiscard]] static VmJavaThrow NotOwner(const char* what) {
        return VmJavaThrow{"Ljava/lang/IllegalMonitorStateException;",
                           std::string("object is not locked by the calling "
                                       "thread before ") +
                               what};
    }

    void SetMonitorWaitState(const std::uint64_t owner, const VmThreadWaitState state) const {
        if (auto* threads = vm->AttachedThreadRuntime(); threads != nullptr) {
            threads->SetWaitState(owner, state);
        }
    }

    // Releasing a monitor broadcasts
    // only when a queued entrant could now own it. Entrants queue and recheck
    // CanAcquire under mutex, so skipping the broadcast cannot lose a wakeup.
    void RemoveEntryWaiter(Monitor& monitor, const std::uint64_t owner) {
        if (std::erase(monitor.entry_waiters, owner) != 0 && !monitor.entry_waiters.empty()) Wake();
    }

    // Takes ownership of the monitor in entry order, parking behind earlier waiters.
    // The execution lock is released for the whole park.
    void AcquireLocked(std::unique_lock<std::mutex>& guard, const VmObjectRef object, const std::uint64_t owner,
                       const std::int32_t recursion) {
        auto* monitor = &MonitorFor(object);
        std::uint64_t signal_thread{};
        try {
            while (!shutting_down && !monitor->CanAcquire(owner)) {
                if (std::ranges::find(monitor->entry_waiters, owner) == monitor->entry_waiters.end())
                    monitor->entry_waiters.push_back(owner);
                guard.unlock();
                signal_thread = vm->NativeSignalThread(owner);
                SetMonitorWaitState(owner, VmThreadWaitState::monitor);
                auto& lock = vm->ExecutionLock();
                const auto depth = lock.ReleaseForBlocking();
                {
                    std::unique_lock parked(mutex);
                    const auto ready = [&] {
                        return shutting_down || MonitorFor(object).CanAcquire(owner) ||
                               vm->ExecutionDeadlineExpired(owner) || vm->NativeSignalDeliverable(signal_thread);
                    };
                    while (!ready())
                        Wait(parked, owner, ParkKind::monitor, {}, 0);
                }
                lock.ReacquireAfterBlocking(depth);
                SetMonitorWaitState(owner, VmThreadWaitState::none);
                if (vm->NativeSignalDeliverable(signal_thread)) vm->DeliverNativeSignals(owner);
                guard.lock();
                monitor = &MonitorFor(object);
                vm->CheckExecutionDeadline(owner);
            }
        } catch (...) {
            if (!guard.owns_lock()) {
                SetMonitorWaitState(owner, VmThreadWaitState::none);
                guard.lock();
            }
            RemoveEntryWaiter(MonitorFor(object), owner);
            throw;
        }
        RemoveEntryWaiter(*monitor, owner);
        monitor->owner = owner;
        monitor->recursion = recursion;
    }
};

VmMonitorTable::VmMonitorTable(Interpreter& vm) : impl_(std::make_unique<Impl>()) {
    impl_->vm = &vm;
}

VmMonitorTable::~VmMonitorTable() = default;

void VmMonitorTable::SetTimeSource(VmMonotonicMillis source) {
    const std::lock_guard guard(impl_->mutex);
    const std::lock_guard parks(impl_->park_mutex);
    impl_->now = source;
    impl_->now_nanos = source ? VmMonotonicNanos{[source = std::move(source)] {
        const auto millis = source();
        constexpr std::int64_t scale = 1'000'000;
        if (millis > std::numeric_limits<std::int64_t>::max() / scale ||
            millis < std::numeric_limits<std::int64_t>::min() / scale)
            throw DexVmError(DexVmErrorReason::internal_invariant, "monotonic Clock exceeds nanosecond range");
        return millis * scale;
    }}
                              : VmMonotonicNanos{};
}

void VmMonitorTable::SetNanoTimeSource(VmMonotonicNanos source) {
    const std::lock_guard guard(impl_->mutex);
    const std::lock_guard parks(impl_->park_mutex);
    impl_->now_nanos = source;
    impl_->now =
        source ? VmMonotonicMillis{[source = std::move(source)] { return source() / 1'000'000; }} : VmMonotonicMillis{};
}

VmMonotonicNanos VmMonitorTable::NanoTimeSource() const {
    const std::lock_guard guard(impl_->mutex);
    return impl_->now_nanos;
}

VmMonotonicMillis VmMonitorTable::TimeSource() const {
    const std::lock_guard guard(impl_->mutex);
    return impl_->now;
}

void VmMonitorTable::SetClockFollowing(bool following) {
    const std::lock_guard guard(impl_->park_mutex);
    impl_->following = following;
    for (auto* park : impl_->parks)
        if (park->deadline) park->cv.notify_one();
}

void VmMonitorTable::SetClockAdvance(VmClockAdvance advance, VmClockAdvanceMode mode) {
    const std::lock_guard guard(impl_->mutex);
    impl_->advance = std::move(advance);
    impl_->advance_mode = mode;
}

void VmMonitorTable::SetRealtimeSource(VmMonotonicMillis source) {
    const std::lock_guard guard(impl_->clock_advance_mutex);
    impl_->realtime = std::move(source);
}

bool VmMonitorTable::HasTimedParkClockSource() const {
    const std::lock_guard advance_guard(impl_->clock_advance_mutex);
    const std::lock_guard guard(impl_->mutex);
    return impl_->now && impl_->advance && impl_->realtime;
}

void VmMonitorTable::ObserveClockDriverBlocking(const bool blocked) {
    const std::lock_guard guard(impl_->clock_advance_mutex);
    if (blocked && !impl_->ClockDriverStalled()) impl_->BeginClockDriverStall();
    impl_->driver_blocked = blocked;
    impl_->SetStalled(impl_->ClockDriverStalled() && impl_->realtime);
}

void VmMonitorTable::ChangeClockDriverWait(const bool entered) {
    const std::lock_guard guard(impl_->clock_advance_mutex);
    if (entered) {
        if (!impl_->ClockDriverStalled()) impl_->BeginClockDriverStall();
        ++impl_->driver_wait_depth;
    } else {
        --impl_->driver_wait_depth;
    }
    impl_->SetStalled(impl_->ClockDriverStalled() && impl_->realtime);
}

VmClockDriverWaitScope::VmClockDriverWaitScope(VmMonitorTable* const monitors) : monitors_(monitors) {
    if (monitors_) monitors_->ChangeClockDriverWait(true);
}

VmClockDriverWaitScope::~VmClockDriverWaitScope() {
    if (monitors_) monitors_->ChangeClockDriverWait(false);
}

bool VmMonitorTable::TryAdvanceClockForTimedPark(const std::uint64_t, const std::int64_t deadline_millis) const {
    base::OffCpuScope off_cpu;
    const std::lock_guard advance_guard(impl_->clock_advance_mutex);
    VmClockAdvance advance;
    VmClockAdvanceMode mode;
    VmMonotonicMillis now;
    {
        const std::lock_guard guard(impl_->mutex);
        advance = impl_->advance;
        mode = impl_->advance_mode;
        now = impl_->now;
    }
    if (!now) return false;
    const auto current = now();
    if (current >= deadline_millis) return true;
    if (!advance || !impl_->realtime || !impl_->ClockDriverStalled()) return false;
    const auto elapsed = std::max<std::int64_t>(0, impl_->realtime() - impl_->stall_realtime);
    const auto allowed = std::min(deadline_millis, impl_->stall_uptime + elapsed);
    if (allowed > current) advance(mode == VmClockAdvanceMode::target ? allowed : allowed - current);
    return now() >= deadline_millis;
}

void VmMonitorTable::Enter(const VmObjectRef object, const std::uint64_t owner) {
    std::unique_lock guard(impl_->mutex);
    auto& monitor = impl_->MonitorFor(object);
    if (monitor.recursion != 0 && monitor.owner == owner) {
        ++monitor.recursion;
        return;
    }
    if (monitor.recursion == 0 && monitor.entry_waiters.empty()) {
        monitor.owner = owner;
        monitor.recursion = 1;
        return;
    }
    impl_->AcquireLocked(guard, object, owner, 1);
}

void VmMonitorTable::Exit(const VmObjectRef object, const std::uint64_t owner) {
    {
        const std::lock_guard guard(impl_->mutex);
        auto& monitor = impl_->MonitorFor(object);
        if (monitor.recursion == 0 || monitor.owner != owner) {
            throw Impl::NotOwner("monitor-exit");
        }
        if (--monitor.recursion > 0) return;
        monitor.owner = 0;
        if (monitor.entry_waiters.empty()) return;
    }
    impl_->Wake();
}

std::optional<std::int64_t> VmMonitorTable::BlockingOwnerDeadlineMillis(std::uint64_t entrant) const {
    const std::lock_guard guard(impl_->mutex);
    for (const auto& [_, monitor] : impl_->monitors) {
        if (!monitor->owner || std::ranges::find(monitor->entry_waiters, entrant) == monitor->entry_waiters.end())
            continue;
        for (const auto& entry : impl_->monitors)
            for (const auto& waiter : entry.second->wait_set)
                if (waiter.token == monitor->owner && waiter.deadline_millis) return waiter.deadline_millis;
        break;
    }
    return std::nullopt;
}

bool VmMonitorTable::IsOwner(const VmObjectRef object, const std::uint64_t owner) const {
    const std::lock_guard guard(impl_->mutex);
    const auto found = impl_->monitors.find(object.Value());
    if (found == impl_->monitors.end()) return false;
    return found->second->recursion > 0 && found->second->owner == owner;
}

std::size_t VmMonitorTable::HeldCount(const std::uint64_t owner) const {
    const std::lock_guard guard(impl_->mutex);
    std::size_t held = 0;
    for (const auto& [_, monitor] : impl_->monitors) {
        if (monitor->recursion > 0 && monitor->owner == owner) ++held;
    }
    return held;
}

std::size_t VmMonitorTable::WaitingCount(const VmObjectRef object) const {
    const std::lock_guard guard(impl_->mutex);
    const auto found = impl_->monitors.find(object.Value());
    if (found == impl_->monitors.end()) return 0;
    return found->second->wait_set.size();
}

void VmMonitorTable::ReleaseDeadForGc(const std::function<bool(VmObjectRef)>& dead) {
    const std::lock_guard guard(impl_->mutex);
    std::erase_if(impl_->monitors, [&](const auto& entry) {
        if (!dead(VmObjectRef(entry.first))) return false;
        const auto& monitor = *entry.second;
        if (monitor.owner != 0 || monitor.recursion != 0 || !monitor.wait_set.empty() ||
            !monitor.entry_waiters.empty()) {
            throw DexVmError(DexVmErrorReason::internal_invariant, "GC reached an owned or waited-on object monitor");
        }
        return true;
    });
}

VmWaitOutcome VmMonitorTable::Wait(const VmObjectRef object, const std::uint64_t owner,
                                   const std::int64_t timeout_millis) {
    if (timeout_millis < 0) {
        throw VmJavaThrow{"Ljava/lang/IllegalArgumentException;", "timeout arguments out of range"};
    }
    const bool timed = timeout_millis > 0;
    VmMonotonicMillis clock;
    std::int32_t saved_recursion{};
    {
        const std::lock_guard guard(impl_->mutex);
        auto& monitor = impl_->MonitorFor(object);
        if (monitor.recursion == 0 || monitor.owner != owner) {
            throw Impl::NotOwner("wait()");
        }
        clock = impl_->now;
        // The interrupt flag is honoured before we ever park, exactly as
        // AOSP checks self->interrupted under waitMutex.
        if (impl_->interrupted.erase(owner) != 0) {
            return VmWaitOutcome::interrupted;
        }
        if (impl_->shutting_down) return VmWaitOutcome::shut_down;
        saved_recursion = monitor.recursion;
    }
    if (timed && !clock) {
        if (auto* ledger = impl_->vm->Ledger(); ledger != nullptr) {
            ledger->RecordUnimplemented("dexvm.monitors.wait_without_clock", 0);
        }
        throw DexVmError(DexVmErrorReason::internal_invariant, "a timed Object.wait needs the unified Clock; this "
                                                               "session published no time source");
    }

    const std::int64_t deadline = timed ? clock() + timeout_millis : 0;
    bool has_entrant = false;
    // Join the wait set and release the monitor completely, keeping the
    // AOSP ordering: append first, then clear count and owner.
    {
        const std::lock_guard guard(impl_->mutex);
        auto& monitor = impl_->MonitorFor(object);
        monitor.wait_set.push_back({owner, deadline});
        monitor.recursion = 0;
        monitor.owner = 0;
        impl_->woken.erase(owner);
        has_entrant = !monitor.entry_waiters.empty();
    }
    if (has_entrant) impl_->Wake();

    auto outcome = VmWaitOutcome::notified;
    const auto signal_thread = impl_->vm->NativeSignalThread(owner);
    impl_->SetMonitorWaitState(owner, VmThreadWaitState::monitor);
    auto& lock = impl_->vm->ExecutionLock();
    auto depth = lock.ReleaseForBlocking();
    bool deadline_expired = false;
    {
        std::unique_lock parked(impl_->mutex);
        while (true) {
            if (impl_->vm->ExecutionDeadlineExpired(owner)) {
                deadline_expired = true;
                break;
            }
            if (impl_->shutting_down) {
                outcome = VmWaitOutcome::shut_down;
                break;
            }
            if (impl_->interrupted.count(owner) != 0) {
                outcome = VmWaitOutcome::interrupted;
                break;
            }
            if (impl_->woken.erase(owner) != 0) {
                outcome = VmWaitOutcome::notified;
                break;
            }
            if (timed && clock() >= deadline) {
                outcome = VmWaitOutcome::timed_out;
                break;
            }
            if (impl_->vm->NativeSignalDeliverable(signal_thread)) {
                parked.unlock();
                lock.ReacquireAfterBlocking(depth);
                try {
                    impl_->vm->DeliverNativeSignals(owner);
                } catch (...) {
                    {
                        const std::lock_guard guard(impl_->mutex);
                        std::erase(impl_->MonitorFor(object).wait_set, owner);
                        impl_->woken.erase(owner);
                    }
                    impl_->SetMonitorWaitState(owner, VmThreadWaitState::none);
                    throw;
                }
                depth = lock.ReleaseForBlocking();
                parked.lock();
                continue;
            }
            impl_->Wait(parked, owner, ParkKind::monitor, clock, deadline);
        }
    }
    lock.ReacquireAfterBlocking(depth);

    if (deadline_expired || impl_->vm->ExecutionDeadlineExpired(owner)) {
        // Internal scope failure abandons guest execution, rather than returning
        // an InterruptedException the application could swallow and retry.
        {
            const std::lock_guard guard(impl_->mutex);
            std::erase(impl_->MonitorFor(object).wait_set, owner);
            impl_->woken.erase(owner);
        }
        impl_->SetMonitorWaitState(owner, VmThreadWaitState::none);
        impl_->vm->CheckExecutionDeadline(owner);
    }

    // Re-acquire the monitor and restore the recursion depth before this
    // call returns or its caller throws (JLS ordering, AOSP "done:" label).
    {
        std::unique_lock guard(impl_->mutex);
        try {
            impl_->AcquireLocked(guard, object, owner, saved_recursion);
        } catch (...) {
            std::erase(impl_->MonitorFor(object).wait_set, owner);
            impl_->woken.erase(owner);
            guard.unlock();
            impl_->SetMonitorWaitState(owner, VmThreadWaitState::none);
            throw;
        }
        auto& monitor = impl_->MonitorFor(object);
        const auto position = std::find(monitor.wait_set.begin(), monitor.wait_set.end(), owner);
        if (position != monitor.wait_set.end()) {
            monitor.wait_set.erase(position);
        }
        if (outcome == VmWaitOutcome::interrupted) {
            // "The interrupted status of the current thread is cleared when
            // this exception is thrown."
            impl_->interrupted.erase(owner);
        }
    }
    impl_->SetMonitorWaitState(owner, VmThreadWaitState::none);
    return outcome;
}

void VmMonitorTable::Notify(const VmObjectRef object, const std::uint64_t owner) {
    {
        const std::lock_guard guard(impl_->mutex);
        auto& monitor = impl_->MonitorFor(object);
        if (monitor.recursion == 0 || monitor.owner != owner) {
            throw Impl::NotOwner("notify()");
        }
        if (monitor.wait_set.empty()) return;
        const auto waiter = monitor.wait_set.front();
        monitor.wait_set.pop_front();
        impl_->woken.insert(waiter.token);
    }
    impl_->Wake();
}

void VmMonitorTable::NotifyAll(const VmObjectRef object, const std::uint64_t owner) {
    {
        const std::lock_guard guard(impl_->mutex);
        auto& monitor = impl_->MonitorFor(object);
        if (monitor.recursion == 0 || monitor.owner != owner) {
            throw Impl::NotOwner("notifyAll()");
        }
        if (monitor.wait_set.empty()) return;
        for (const auto waiter : monitor.wait_set) {
            impl_->woken.insert(waiter.token);
        }
        monitor.wait_set.clear();
    }
    impl_->Wake();
}

void VmMonitorTable::NotifyForGc(const VmObjectRef object) {
    {
        const std::lock_guard guard(impl_->mutex);
        auto& monitor = impl_->MonitorFor(object);
        if (monitor.wait_set.empty()) return;
        for (const auto waiter : monitor.wait_set)
            impl_->woken.insert(waiter.token);
        monitor.wait_set.clear();
    }
    impl_->Wake();
}

void VmMonitorTable::ParkThread(std::unique_lock<std::mutex>& state, std::uint64_t owner,
                                const VmMonotonicMillis& clock, std::int64_t deadline) {
    impl_->Wait(state, owner, ParkKind::thread, clock, deadline);
}

void VmMonitorTable::WakeThreadWaiters() {
    impl_->Wake(ParkKind::thread);
}

std::size_t VmMonitorTable::NotifyClockAdvanced(std::int64_t uptime_millis) {
    const std::lock_guard lock(impl_->park_mutex);
    std::size_t count{};
    for (auto* p : impl_->parks) {
        if (!p->signaled && p->deadline && p->deadline <= uptime_millis) {
            p->Wake();
            ++count;
        }
    }
    return count;
}

void VmMonitorTable::WakeParked() {
    {
        const std::lock_guard guard(impl_->mutex);
    }
    impl_->Wake();
}

void VmMonitorTable::Interrupt(const std::uint64_t owner) {
    {
        const std::lock_guard guard(impl_->mutex);
        impl_->interrupted.insert(owner);
    }
    impl_->Wake();
}

bool VmMonitorTable::Interrupted(const std::uint64_t owner) const {
    const std::lock_guard guard(impl_->mutex);
    return impl_->interrupted.count(owner) != 0;
}

bool VmMonitorTable::ClearInterrupt(const std::uint64_t owner) {
    const std::lock_guard guard(impl_->mutex);
    return impl_->interrupted.erase(owner) != 0;
}

void VmMonitorTable::ReleaseAll(const std::uint64_t owner) {
    {
        const std::lock_guard guard(impl_->mutex);
        for (auto& [_, monitor] : impl_->monitors) {
            if (monitor->recursion > 0 && monitor->owner == owner) {
                monitor->recursion = 0;
                monitor->owner = 0;
            }
            const auto position = std::find(monitor->wait_set.begin(), monitor->wait_set.end(), owner);
            if (position != monitor->wait_set.end()) {
                monitor->wait_set.erase(position);
            }
            const auto entrant = std::find(monitor->entry_waiters.begin(), monitor->entry_waiters.end(), owner);
            if (entrant != monitor->entry_waiters.end()) {
                monitor->entry_waiters.erase(entrant);
            }
        }
        impl_->woken.erase(owner);
        impl_->interrupted.erase(owner);
    }
    impl_->Wake();
}

void VmMonitorTable::Shutdown() {
    {
        const std::lock_guard guard(impl_->mutex);
        impl_->shutting_down = true;
    }
    impl_->Wake();
}

bool VmMonitorTable::ShuttingDown() const {
    const std::lock_guard guard(impl_->mutex);
    return impl_->shutting_down;
}

VmMonitorSnapshot VmMonitorTable::Snapshot(const VmObjectRef object) const {
    if (!object.IsValid()) return {};
    const std::lock_guard guard(impl_->mutex);
    const auto found = impl_->monitors.find(object.Value());
    if (found == impl_->monitors.end()) {
        return {.shutting_down = impl_->shutting_down};
    }
    return {found->second->owner, static_cast<std::size_t>(found->second->recursion), found->second->wait_set.size(),
            impl_->shutting_down};
}

std::optional<bool> VmMonitorTable::TryInterrupted(const std::uint64_t owner) const {
    std::unique_lock guard(impl_->mutex, std::try_to_lock);
    if (!guard.owns_lock()) return std::nullopt;
    return impl_->interrupted.contains(owner);
}

std::optional<std::vector<VmMonitorDiagnosticSnapshot>> VmMonitorTable::TrySnapshotAll() const {
    std::unique_lock guard(impl_->mutex, std::try_to_lock);
    if (!guard.owns_lock()) return std::nullopt;
    std::vector<VmMonitorDiagnosticSnapshot> result;
    result.reserve(impl_->monitors.size());
    for (const auto& [object, monitor] : impl_->monitors) {
        if (monitor->owner == 0U && monitor->recursion == 0 && monitor->entry_waiters.empty() &&
            monitor->wait_set.empty()) {
            continue;
        }
        result.push_back({object,
                          monitor->owner,
                          static_cast<std::uint32_t>(monitor->recursion),
                          {monitor->entry_waiters.begin(), monitor->entry_waiters.end()},
                          {}});
        for (const auto& waiter : monitor->wait_set)
            result.back().notify_wait_set.push_back(waiter.token);
    }
    std::ranges::sort(result, {}, &VmMonitorDiagnosticSnapshot::object);
    return result;
}

}  // namespace ogplay::runtime::dexvm
