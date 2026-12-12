#include "ogplay/hal/clock.h"
#include "host_events.h"

#include <algorithm>

#import <Foundation/Foundation.h>
#include <CoreFoundation/CoreFoundation.h>

namespace ogplay::hal {

void WaitHostEvents(const std::uint64_t duration_ns, const bool pump_short_wait) {
    if (duration_ns == 0) return;
    if (![NSThread isMainThread] || !HasActiveWebContent()) {
        SleepPreciseNs(duration_ns);
        return;
    }

    const auto started_ns = Clock::SteadyTimestampNs();
    constexpr std::uint64_t kSleepMarginNs = 1'000'000;
    constexpr std::uint64_t kRunLoopThresholdNs = 1'500'000;
    // Long run-loop timeouts can overshoot the frame deadline. Bound each idle slice so the
    // precise final sleep still has room, even when there are no sources to handle.
    constexpr std::uint64_t kRunLoopSliceNs = 4'000'000;
    if (pump_short_wait && duration_ns <= kRunLoopThresholdNs) {
        @autoreleasepool {
            CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0, true);
        }
    }
    for (;;) {
        const auto elapsed_ns = Clock::SteadyTimestampNs() - started_ns;
        if (elapsed_ns >= duration_ns) return;
        const auto remaining_ns = duration_ns - elapsed_ns;
        if (remaining_ns <= kRunLoopThresholdNs) {
            SleepPreciseNs(remaining_ns);
            return;
        }
        @autoreleasepool {
            const auto slice_ns = std::min(remaining_ns - kSleepMarginNs, kRunLoopSliceNs);
            const auto result = CFRunLoopRunInMode(kCFRunLoopDefaultMode, static_cast<double>(slice_ns) / 1e9, true);
            // An empty/stopped run loop must not turn the wait into a busy loop.
            if (result == kCFRunLoopRunFinished || result == kCFRunLoopRunStopped) {
                const auto elapsed_ns = Clock::SteadyTimestampNs() - started_ns;
                if (elapsed_ns < duration_ns) SleepPreciseNs(duration_ns - elapsed_ns);
                return;
            }
        }
    }
}

}  // namespace ogplay::hal
