#include "ogplay/hal/clock.h"
#include "host_events.h"

#include <windows.h>

#include <algorithm>

// Older SDK headers may omit the flag; unsupported systems fail creation and use precise sleep.
#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif

namespace ogplay::hal {
namespace {
class OwnedHandle final {
public:
    explicit OwnedHandle(HANDLE value) noexcept : value_(value) {}

    ~OwnedHandle() {
        if (value_) CloseHandle(value_);
    }

    OwnedHandle(const OwnedHandle&) = delete;
    OwnedHandle& operator=(const OwnedHandle&) = delete;

    [[nodiscard]] HANDLE Get() const noexcept { return value_; }

private:
    HANDLE value_;
};

HANDLE UiWakeEvent() noexcept {
    // SDL only posts its wakeup message while SDL itself is waiting for events.
    // This auto-reset event also covers queue insertion between DrainUi and our wait.
    static const OwnedHandle event(CreateEventW(nullptr, FALSE, FALSE, nullptr));
    return event.Get();
}
}  // namespace

void WakeWebContentUi() noexcept {
    if (const auto event = UiWakeEvent()) SetEvent(event);
}

void WaitHostEvents(const std::uint64_t duration_ns, const bool pump_short_wait) {
    if (duration_ns == 0) return;
    constexpr std::uint64_t kSleepMarginNs = 1'000'000;
    constexpr std::uint64_t kWaitThresholdNs = 1'500'000;
    constexpr std::uint64_t kWaitSliceNs = 4'000'000;
    if ((!pump_short_wait && duration_ns <= kWaitThresholdNs) || !CanServiceWebContentEvents()) {
        SleepPreciseNs(duration_ns);
        return;
    }

    const auto started_ns = Clock::SteadyTimestampNs();
    const auto remaining = [&] {
        const auto elapsed_ns = Clock::SteadyTimestampNs() - started_ns;
        return elapsed_ns < duration_ns ? duration_ns - elapsed_ns : std::uint64_t{0};
    };
    if (pump_short_wait && duration_ns <= kWaitThresholdNs) {
        DrainWebContentUi();
        MSG message{};
        while (remaining() != 0U && PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&message);
            DispatchMessageW(&message);
        }
        SleepPreciseNs(remaining());
        return;
    }
    // One synchronization timer per calling thread, with no callback/APC or periodic rearm.
    thread_local const OwnedHandle timer(CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                                                TIMER_MODIFY_STATE | SYNCHRONIZE));
    const auto wake = UiWakeEvent();
    if (!timer.Get() || !wake) {
        SleepPreciseNs(remaining());
        return;
    }
    const HANDLE handles[]{timer.Get(), wake};
    for (;;) {
        if (remaining() <= kWaitThresholdNs || !CanServiceWebContentEvents()) {
            SleepPreciseNs(remaining());
            return;
        }
        DrainWebContentUi();
        MSG message{};
        while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&message);
            DispatchMessageW(&message);
            if (remaining() <= kWaitThresholdNs) break;
        }
        const auto remaining_ns = remaining();
        if (remaining_ns <= kWaitThresholdNs || !CanServiceWebContentEvents()) {
            SleepPreciseNs(remaining());
            return;
        }
        const auto slice_ns = std::min(remaining_ns - kSleepMarginNs, kWaitSliceNs);
        LARGE_INTEGER due{};
        // Relative due time is negative and measured in 100 ns units; round up, never to zero.
        due.QuadPart = -static_cast<LONGLONG>((slice_ns + 99) / 100);
        if (!SetWaitableTimer(timer.Get(), &due, 0, nullptr, nullptr, FALSE)) {
            CancelWaitableTimer(timer.Get());
            SleepPreciseNs(remaining());
            return;
        }
        // The high-resolution timer supplies the timeout; a millisecond message-wait timeout
        // could overshoot by a system timer tick. Never execute APCs in this idle wait.
        const auto result = MsgWaitForMultipleObjectsEx(2, handles, INFINITE, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
        CancelWaitableTimer(timer.Get());
        if (result != WAIT_OBJECT_0 && result != WAIT_OBJECT_0 + 1 && result != WAIT_OBJECT_0 + 2) {
            SleepPreciseNs(remaining());
            return;
        }
    }
}

}  // namespace ogplay::hal
