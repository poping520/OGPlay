#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <limits>
#include <stdexcept>
#include <thread>

#if defined(__APPLE__)
#include <dispatch/dispatch.h>
#include "ogplay/hal/web_content.h"
#endif

#include "ogplay/hal/clock.h"

TEST_CASE("fixed-step clock applies an exact rational rate") {
    ogplay::hal::FixedStepClock clock(1, 1'000);
    clock.SetRate({1, 2});
    clock.AdvanceFrames(1);
    CHECK(clock.Ticks() == 0);
    clock.AdvanceFrames(1);
    CHECK(clock.Ticks() == 1);

    clock.SetRate({3, 2});
    clock.AdvanceFrames(2);
    CHECK(clock.Ticks() == 4);
    CHECK(clock.Rate() == ogplay::hal::ClockRate{3, 2});
}

TEST_CASE("fixed-step clock pause and overflow fail explicitly") {
    ogplay::hal::FixedStepClock clock(2, 1'000);
    clock.Pause();
    CHECK(clock.IsPaused());
    CHECK_THROWS_AS(clock.AdvanceFrames(1), std::logic_error);
    clock.Resume();
    CHECK_FALSE(clock.IsPaused());
    CHECK_THROWS_AS(clock.SetRate({0, 1}), std::invalid_argument);
    CHECK_THROWS_AS(clock.AdvanceFrames(std::numeric_limits<std::uint64_t>::max()), std::overflow_error);
}

TEST_CASE("realtime clock supports deterministic rate pause and reset") {
    using namespace std::chrono_literals;
    ogplay::hal::RealtimeClock::TimePoint now{};
    ogplay::hal::RealtimeClock clock(1'000, [&now] { return now; });

    now += 250ms;
    CHECK(clock.Ticks() == 250);
    clock.SetRate({2, 1});
    now += 125ms;
    CHECK(clock.Ticks() == 500);

    clock.Pause();
    now += 1s;
    CHECK(clock.Ticks() == 500);
    clock.Resume();
    now += 10ms;
    CHECK(clock.Ticks() == 520);

    clock.Reset();
    CHECK(clock.Ticks() == 0);
    CHECK(clock.Rate() == ogplay::hal::ClockRate{});
    CHECK_THROWS_AS(clock.AdvanceFrames(1), std::logic_error);
}

TEST_CASE("frame pacer caps a fast producer to the frame period") {
    CHECK(ogplay::hal::FramePeriodNs(0) == 0);
    CHECK(ogplay::hal::FramePeriodNs(60) == 16'666'666);
    ogplay::hal::FramePacer pacer(ogplay::hal::FramePeriodNs(50));
    CHECK(pacer.Reserve(1'000) == 0);
    // A producer ready 6 ms after each release is released every 20 ms.
    CHECK(pacer.Reserve(6'001'000) == 14'000'000);
    CHECK(pacer.Reserve(26'001'000) == 14'000'000);
    pacer.Reset();
    CHECK(pacer.Reserve(50'000'000) == 0);
    CHECK(pacer.Reserve(51'000'000) == 19'000'000);
}

TEST_CASE("frame pacer never delays a producer slower than the cap and does not catch up") {
    ogplay::hal::FramePacer pacer(20'000'000);
    CHECK(pacer.Reserve(0) == 0);
    // A producer at 40 ms per frame (under its own limit) is never held back.
    for (std::uint64_t now = 40'000'000; now <= 400'000'000; now += 40'000'000)
        CHECK(pacer.Reserve(now) == 0);
    // After a 100 ms stall, the next frames are paced from the stall, not released as a burst.
    CHECK(pacer.Reserve(500'000'000) == 0);
    CHECK(pacer.Reserve(501'000'000) == 19'000'000);
    // Jitter within one period keeps the schedule instead of losing time.
    CHECK(pacer.Reserve(545'000'000) == 0);
    CHECK(pacer.Reserve(556'000'000) == 4'000'000);
}

TEST_CASE("frame pacer claims polled slots only when due") {
    ogplay::hal::FramePacer pacer(20'000'000);
    CHECK(pacer.TryClaim(0));
    CHECK_FALSE(pacer.TryClaim(5'000'000));
    CHECK_FALSE(pacer.TryClaim(19'999'999));
    CHECK(pacer.TryClaim(21'000'000));
    // A miss leaves the schedule alone: the next slot is still 40 ms.
    CHECK_FALSE(pacer.TryClaim(39'000'000));
    CHECK(pacer.TryClaim(40'000'000));
}

TEST_CASE("frame pacer without a cap never waits") {
    ogplay::hal::FramePacer pacer;
    CHECK(pacer.PeriodNs() == 0);
    CHECK(pacer.Reserve(0) == 0);
    CHECK(pacer.Reserve(1) == 0);
    CHECK(pacer.TryClaim(1));
    CHECK(pacer.TryClaim(1));
    ogplay::hal::SleepPreciseNs(0);
}

TEST_CASE("host event wait preserves the deadline and fixed-step clock") {
    ogplay::hal::FixedStepClock clock(1, 1'000);
    ogplay::hal::WaitHostEvents(0);
#if defined(__APPLE__)
    std::unique_ptr<ogplay::hal::WebContent> content;
    SUBCASE("without WebContent") {}
    SUBCASE("with WebContent") {
        content = ogplay::hal::CreateWebContent(false);
        if (!content) {
            MESSAGE("System WebView unavailable; main run-loop wait requires a WindowServer session");
            return;
        }
    }
#endif
    for (const auto duration_ns : {1'000'000ULL, 5'000'000ULL, 16'666'666ULL, 33'333'333ULL}) {
        std::array<std::uint64_t, 9> samples{};
        for (auto& elapsed_ns : samples) {
            const auto started_ns = ogplay::hal::Clock::SteadyTimestampNs();
            ogplay::hal::WaitHostEvents(duration_ns);
            elapsed_ns = ogplay::hal::Clock::SteadyTimestampNs() - started_ns;
            CHECK(elapsed_ns >= duration_ns);
        }
        // Host scheduling may delay any one wakeup; typical precision must stay below 1 ms.
        std::sort(samples.begin(), samples.end());
        CHECK(samples[samples.size() / 2] < duration_ns + 1'000'000);
    }
    std::thread worker([&] { ogplay::hal::WaitHostEvents(2'000'000); });
    worker.join();
    CHECK(clock.Ticks() == 0);
}

#if defined(__APPLE__)
TEST_CASE("host event wait services the macOS main queue only on the main thread") {
    auto content = ogplay::hal::CreateWebContent(false);
    if (!content) {
        MESSAGE("System WebView unavailable; main-queue test requires a WindowServer session");
        return;
    }
    static bool handled = false;
    dispatch_async_f(dispatch_get_main_queue(), &handled, [](void* context) { *static_cast<bool*>(context) = true; });
    std::thread worker([] { ogplay::hal::WaitHostEvents(5'000'000); });
    worker.join();
    CHECK_FALSE(handled);
    ogplay::hal::WaitHostEvents(10'000'000);
    CHECK(handled);

    content.reset();
    handled = false;
    dispatch_async_f(dispatch_get_main_queue(), &handled, [](void* context) { *static_cast<bool*>(context) = true; });
    ogplay::hal::WaitHostEvents(10'000'000);
    CHECK_FALSE(handled);
    // Drain the queued probe before the next test without retaining a WebContent instance.
    ogplay::hal::PumpWebContentEvents();
    CHECK(handled);
}
#endif
