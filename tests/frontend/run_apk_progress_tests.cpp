#include <doctest/doctest.h>

#include <cstdint>
#include <algorithm>
#include "ogplay/memory/address_space.h"
#include <optional>
#include <thread>
#include <utility>

#include "ogplay/base/logger.h"
#include "ogplay/frontend/run_apk_progress.h"

TEST_CASE("run-apk fault descriptions preserve MemoryFault facts and ordinary messages") {
    using namespace ogplay::frontend;
    using namespace ogplay::memory;
    const MemoryFault host_fault(GuestAddress{0x13}, AccessType::read, FaultReason::unmapped, 0);
    const auto host = DescribeRunFault(host_fault);
    CHECK(host.message == "guest memory is unmapped: read 0x00000013 (host access)");
    CHECK(std::string(host_fault.what()) == "guest memory is unmapped");
    const auto field = [&](std::string_view key) -> const ogplay::base::FieldValue& {
        const auto found =
            std::find_if(host.fields.begin(), host.fields.end(), [&](const auto& value) { return value.key == key; });
        REQUIRE(found != host.fields.end());
        return found->value;
    };
    CHECK(std::get<std::string>(field("address")) == "0x00000013");
    CHECK(std::get<std::string>(field("access")) == "read");
    CHECK(std::get<std::string>(field("reason")) == "unmapped");
    CHECK(std::get<std::uint64_t>(field("thread_id")) == 0);
    CHECK(std::get<std::string>(field("access_origin")) == "host");
    const MemoryFault guest_fault(GuestAddress{0xabcdef12}, AccessType::write, FaultReason::permission_denied, 42);
    CHECK(DescribeRunFault(guest_fault).message ==
          "guest memory permission denied: write 0xabcdef12 (guest thread 42)");
    const std::runtime_error ordinary("unchanged failure");
    CHECK(DescribeRunFault(ordinary).message == ordinary.what());
    CHECK(DescribeRunFault(ordinary).fields.empty());
}

TEST_CASE("run-apk exit status preserves guest codes and rejects zero-present startup") {
    using namespace ogplay::frontend;
    ogplay::base::Logger logger;
    RunApkExitState state{.guest_exit = true, .frame = 12, .presented = 1};
    CHECK(ReportRunApkExit(logger, state) == 0); // Activity.finish.
    for (const auto code : {0, 29, 37}) {
        state.java_exit_code = code;
        CHECK(ReportRunApkExit(logger, state) == code);
        state.java_exit_code.reset();
        state.native_exit_code = code;
        CHECK(ReportRunApkExit(logger, state) == code);
        state.native_exit_code.reset();
    }
    state.termination_signal = 6;
    CHECK(ReportRunApkExit(logger, state) == 134);
    state.termination_signal = 15;
    CHECK(ReportRunApkExit(logger, state) == 143);
    state.termination_signal.reset();
    CHECK(logger.Snapshot().empty());
    state.presented = 0;
    CHECK(ReportRunApkExit(logger, state) == kRunApkStartupFailureExitCode);
    const auto failed = logger.Snapshot(ogplay::base::LogLevel::error, "frontend.run_apk");
    REQUIRE(failed.size() == 1);
    CHECK(failed.front().frame == 12);
    CHECK(failed.front().message == "guest exited before the first presented frame");
    CHECK(failed.front().fields.size() == 5);
    state.java_exit_code = 0;
    CHECK(ReportRunApkExit(logger, state) == kRunApkStartupFailureExitCode);
    state.java_exit_code = 29;
    CHECK(ReportRunApkExit(logger, state) == 29);
    state.native_exit_code = 37;
    CHECK(ReportRunApkExit(logger, state) == 37);
    state.termination_signal = 6;
    CHECK(ReportRunApkExit(logger, state) == 134);
    const auto count = logger.Snapshot().size();
    state.host_requested = true;
    CHECK(ReportRunApkExit(logger, state) == 0); // Window close, frame limit or MCP shutdown.
    CHECK(logger.Snapshot().size() == count);
    state = {};
    CHECK(ReportRunApkExit(logger, state) == 0); // Host ended without a guest exit.
}

TEST_CASE("frame loop only idle-sleeps when no guest frame was presented") {
    static_assert(!ogplay::frontend::ShouldIdleSleepAfterFrameStep(true));
    static_assert(ogplay::frontend::ShouldIdleSleepAfterFrameStep(false));
    CHECK_FALSE(ogplay::frontend::ShouldIdleSleepAfterFrameStep(true));
    CHECK(ogplay::frontend::ShouldIdleSleepAfterFrameStep(false));
}

TEST_CASE("capped frame wait presents late readbacks before the next publication") {
    using ogplay::frontend::PresentCappedFramesUntil;
    std::uint64_t now{}, latest{}, published{}, superseded{};
    std::vector<std::uint64_t> frames, times, pumps;
    ogplay::frontend::HostEventPumpGate gate{4'000'000};
    const auto publish = [&] {
        if (latest) ++superseded;
        latest = ++published;
    };
    PresentCappedFramesUntil(
        16'666'667, 5'500'000, [&] { return now; },
        [&] {
            if (latest) {
                frames.push_back(std::exchange(latest, 0));
                times.push_back(now);
                now += 100'000;  // Present cost must come out of the same absolute budget.
            }
        },
        [] { return true; },
        [&](std::uint64_t ns) {
            if (gate.ShouldPump(now)) pumps.push_back(now);
            CHECK(ns <= 1'000'000);
            CHECK(now + ns <= 5'500'000);
            const auto before = now;
            now += ns;
            if (before < 1'700'000 && now >= 1'700'000) publish();
            if (before < 3'700'000 && now >= 3'700'000) publish();
        });
    CHECK(frames == std::vector<std::uint64_t>{1, 2});
    CHECK(times == std::vector<std::uint64_t>{2'000'000, 4'100'000});
    CHECK(pumps == std::vector<std::uint64_t>{0, 4'200'000});
    CHECK(superseded == 0);
    CHECK(now == 5'500'000);
}

TEST_CASE("capped frame wait ends at the deadline even without a readback") {
    std::uint64_t now = 12'000'000;
    int takes{};
    const auto wait = [&](std::uint64_t ns) { now += ns; };
    ogplay::frontend::PresentCappedFramesUntil(
        16'666'667, 16'666'667, [&] { return now; }, [&] { ++takes; }, [] { return true; }, wait);
    CHECK(now == 16'666'667);
    CHECK(takes == 5);
    // An expired budget cannot take or wait, including when Present itself consumed it.
    ogplay::frontend::PresentCappedFramesUntil(
        16'666'667, now, [&] { return now; }, [&] { FAIL("take after deadline"); }, [] { return true; },
        [&](std::uint64_t) { FAIL("wait after deadline"); });
    now = 0;
    ogplay::frontend::PresentCappedFramesUntil(
        16'666'667, 1'000'000, [&] { return now; }, [&] { now += 2'000'000; }, [] { return true; },
        [&](std::uint64_t) { FAIL("wait after expensive present"); });
    CHECK(now == 2'000'000);
}

TEST_CASE("uncapped and manual frame waits leave latest-only polling and idle sleep unchanged") {
    // RunGame resolves manual-step to a zero period, irrespective of max_fps.
    ogplay::frontend::PresentCappedFramesUntil(
        0, 16'666'667,
        []() -> std::uint64_t {
            FAIL("uncapped clock read");
            return 0;
        },
        [] { FAIL("uncapped extra take"); },
        [] {
            FAIL("uncapped state query");
            return true;
        },
        [](std::uint64_t) { FAIL("uncapped wait"); });
    CHECK(ogplay::frontend::ShouldIdleSleepAfterFrameStep(false));
    CHECK_FALSE(ogplay::frontend::ShouldIdleSleepAfterFrameStep(true));
}

TEST_CASE("capped frame wait observes reset stop and readback failures within one slice") {
    for (const auto event : {"reset", "stop", "failure", "quit-on-present"}) {
        CAPTURE(event);
        std::uint64_t now{};
        int takes{};
        bool running = true, reset{}, failed{};
        const auto poll = [&] {
            ogplay::frontend::PresentCappedFramesUntil(
                16'666'667, 5'000'000, [&] { return now; },
                [&] {
                    ++takes;
                    if (failed) throw std::runtime_error("collector failure");
                    if (std::string_view(event) == "quit-on-present") running = false;
                    if (reset) {  // A retired generation has no frame; polling remains bounded.
                        CHECK(now <= 5'000'000);
                    }
                },
                [&] { return running; },
                [&](std::uint64_t ns) {
                    now += ns;
                    if (std::string_view(event) == "reset") reset = true;
                    if (std::string_view(event) == "stop") running = false;
                    if (std::string_view(event) == "failure") failed = true;
                });
        };
        if (std::string_view(event) == "failure") {
            CHECK_THROWS_WITH_AS(poll(), "collector failure", std::runtime_error);
            CHECK(now == 1'000'000);
            CHECK(takes == 2);
        } else {
            CHECK_NOTHROW(poll());
            CHECK(now == (std::string_view(event) == "reset"  ? 5'000'000
                          : std::string_view(event) == "stop" ? 1'000'000
                                                              : 0));
        }
    }
}

TEST_CASE("host event pump gate throttles pumps to the host interval") {
    ogplay::frontend::HostEventPumpGate gate{4'000'000U};

    CHECK(gate.ShouldPump(0U));
    CHECK_FALSE(gate.ShouldPump(1U));
    CHECK_FALSE(gate.ShouldPump(3'999'999U));
    CHECK(gate.ShouldPump(4'000'000U));
    CHECK_FALSE(gate.ShouldPump(7'999'999U));
    CHECK(gate.ShouldPump(9'000'000U));
    CHECK_FALSE(gate.ShouldPump(12'999'999U));
    CHECK(gate.ShouldPump(13'000'000U));
}

TEST_CASE("host event thread gate rejects DexVM worker threads") {
    ogplay::frontend::HostEventThreadGate gate;
    CHECK(gate.IsOwnerThread());

    bool worker_is_owner = true;
    std::thread worker([&] { worker_is_owner = gate.IsOwnerThread(); });
    worker.join();

    CHECK_FALSE(worker_is_owner);
    CHECK(gate.IsOwnerThread());
}

TEST_CASE("host event pump gate with a zero interval always pumps") {
    ogplay::frontend::HostEventPumpGate gate{0U};

    CHECK(gate.ShouldPump(5U));
    CHECK(gate.ShouldPump(5U));
    CHECK(gate.ShouldPump(6U));
}

TEST_CASE("run-apk progress logging is bounded and structured") {
    ogplay::base::Logger logger;
    ogplay::frontend::RunApkGuestCallProgress call_progress{logger};

    call_progress.Begin(7U, 0x12345678U);
    call_progress.Observe(999999999U);
    CHECK(logger.Snapshot().empty());
    call_progress.Observe(1000000000U);
    call_progress.Observe(1500000000U);
    call_progress.Observe(2000000000U);
    call_progress.Complete(2100000000U);

    const auto calls = logger.Snapshot(std::nullopt, "runtime.guest_call");
    REQUIRE(calls.size() == 3U);
    CHECK(calls.front().frame == 7U);
    CHECK(calls.front().guest_ticks == 1000000000U);
    CHECK(calls.front().fields.size() == 2U);
    CHECK(calls.back().message == "long guest call completed");

    ogplay::frontend::LogProfileFrameProgress(logger, 1U, 1000U, 1U, 3U, 2U);
    ogplay::frontend::LogProfileFrameProgress(logger, 2U, 2000U, 2U, 4U, 3U);
    ogplay::frontend::LogProfileFrameProgress(logger, 60U, 60000U, 60U, 9U, 4U);
    ogplay::frontend::LogProfileFrameProgress(logger, 600U, 600000U, 600U, 12U, 5U);
    const auto frames = logger.Snapshot(std::nullopt, "frontend.run_apk");
    REQUIRE(frames.size() == 2U);
    CHECK(frames.front().frame == 1U);
    CHECK(frames.front().level == ogplay::base::LogLevel::debug);
    CHECK(frames.back().frame == 600U);
    CHECK(frames.back().level == ogplay::base::LogLevel::debug);
}
