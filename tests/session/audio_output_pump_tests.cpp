#include <doctest/doctest.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <span>
#include <stdexcept>
#include <thread>
#include <future>
#include "ogplay/audio/open_sles_pcm_mixer.h"
#include <vector>

#include "ogplay/hal/audio.h"
#include "ogplay/session/audio_output_pump.h"

namespace {

class FakeAudioOutput final : public ogplay::hal::AudioOutput {
public:
    explicit FakeAudioOutput(const bool fail_submit = false)
        : fail_submit_(fail_submit) {}

    [[nodiscard]] ogplay::hal::AudioStreamConfig Config() const override {
        return {48000U, 2U, ogplay::hal::AudioSampleFormat::signed_16_le};
    }

    [[nodiscard]] bool IsStarted() const override {
        ++checks_;
        return started_;
    }

    [[nodiscard]] unsigned Checks() const { return checks_; }
    [[nodiscard]] std::uint64_t QueuedFrames() const override {
        return queued_frames_.load(std::memory_order_relaxed);
    }
    void Start() override { started_ = true; }
    void Stop() override { started_ = false; }
    void Submit(const std::span<const std::byte> interleaved_samples) override {
        if (fail_submit_) throw std::runtime_error("audio device failed");
        submits_.fetch_add(1U, std::memory_order_relaxed);
        queued_frames_.fetch_add(interleaved_samples.size() / 4U,
                                 std::memory_order_relaxed);
    }
    [[nodiscard]] std::uint32_t Submits() const {
        return submits_.load(std::memory_order_relaxed);
    }

private:
    bool fail_submit_{};
    std::atomic<bool> started_{};
    mutable std::atomic<unsigned> checks_{};
    std::atomic<std::uint32_t> submits_{};
    std::atomic<std::uint64_t> queued_frames_{};
};

[[nodiscard]] std::uint64_t Fnv1a(const std::span<const std::int16_t> samples) {
    std::uint64_t hash = 14695981039346656037ULL;
    for (const auto sample : samples) {
        const auto bits = static_cast<std::uint16_t>(sample);
        hash ^= static_cast<std::uint8_t>(bits);
        hash *= 1099511628211ULL;
        hash ^= static_cast<std::uint8_t>(bits >> 8U);
        hash *= 1099511628211ULL;
    }
    return hash;
}

}  // namespace

TEST_CASE("session audio pump advances offline frames from Clock ticks") {
    std::uint32_t mixes{};
    ogplay::session::AudioOutputPump pump(
        [&](const std::span<std::int16_t> output, const std::uint32_t rate) {
            ++mixes;
            CHECK(rate == 48000U);
            CHECK(output.size() == 8U);
            output[0] = 12;
            return 4U;
        },
        nullptr, 48000U, 2U);
    std::array<std::int16_t, 8> buffer{};
    CHECK(pump.MixOffline(buffer) == 4U);
    CHECK(buffer[0] == 12);
    CHECK(mixes == 1U);
    CHECK(pump.FramesForTicks(1'000'000'000U, 1'000'000'000U) == 48000U);
    CHECK(pump.FramesForTicks(500'000'000U, 1'000'000'000U) == 24000U);
}

TEST_CASE("session audio pump offline hash is independent of wall time") {
    ogplay::session::AudioOutputPump pump(
        [](const std::span<std::int16_t> output, const std::uint32_t) {
            for (std::size_t index = 0; index < output.size(); ++index) {
                output[index] = static_cast<std::int16_t>(index * 17U);
            }
            return output.size() / 2U;
        },
        nullptr, 48000U, 2U);
    std::array<std::int16_t, 16> first{};
    std::array<std::int16_t, 16> second{};
    CHECK(pump.MixOffline(first) == 8U);
    CHECK(pump.MixOffline(second) == 8U);
    CHECK(first == second);
    CHECK(Fnv1a(first) == Fnv1a(second));
    CHECK(Fnv1a(first) != 0U);
    CHECK(pump.FramesForTicks(1U, 96000U) == 0U);
    CHECK(pump.FramesForTicks(1U, 96000U) == 1U);
}

TEST_CASE("session audio pump records device failure without terminating") {
    FakeAudioOutput output(true);
    output.Start();
    std::atomic mixes{0U};
    std::atomic interrupted{false};
    ogplay::session::AudioOutputPump pump(
        [&](const std::span<std::int16_t> buffer, const std::uint32_t) {
            mixes.fetch_add(1U, std::memory_order_relaxed);
            buffer[0] = 1;
            buffer[1] = 1;
            return 1U;
        },
        &output, 48000U, 2U,
        [&] { interrupted.store(true, std::memory_order_relaxed); });
    pump.StartRealtime();
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(2);
    bool reported{};
    while (!reported && std::chrono::steady_clock::now() < deadline) {
        try { pump.RethrowWorkerFailure(); }
        catch (const std::runtime_error&) { reported = true; }
        std::this_thread::yield();
    }
    CHECK(reported);
    CHECK(pump.DeviceFailed());
    CHECK(interrupted.load(std::memory_order_relaxed));
    CHECK_THROWS_WITH_AS(pump.RethrowWorkerFailure(), "audio device failed",
                         std::runtime_error);
    pump.Stop();
}

TEST_CASE("session audio pump preserves mixer failures") {
    FakeAudioOutput output;
    output.Start();
    std::atomic interrupted{false};
    ogplay::session::AudioOutputPump pump(
        [](const std::span<std::int16_t>, const std::uint32_t) -> std::size_t {
            throw std::runtime_error("mixer callback failed");
        },
        &output, 48000U, 2U,
        [&] { interrupted.store(true); });
    pump.StartRealtime();
    bool observed{};
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (!observed && std::chrono::steady_clock::now() < deadline) {
        try {
            pump.RethrowWorkerFailure();
        } catch (const std::runtime_error& error) {
            CHECK(std::string_view(error.what()) == "mixer callback failed");
            observed = true;
        }
        std::this_thread::yield();
    }
    CHECK(observed);
    CHECK(interrupted.load());
    CHECK_FALSE(pump.DeviceFailed());
    pump.Stop();
}

TEST_CASE("session audio pump suspends realtime submit") {
    FakeAudioOutput output;
    ogplay::session::AudioOutputPump pump(
        [](const std::span<std::int16_t> buffer, const std::uint32_t) {
            buffer[0] = 2;
            buffer[1] = 3;
            return 1U;
        },
        &output, 48000U, 2U);
    const auto wait_until = [](auto condition) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        while (!condition()) {
            if (std::chrono::steady_clock::now() >= deadline) return false;
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return true;
    };
    SUBCASE("Running device") {
        output.Start();
        pump.StartRealtime();
        REQUIRE(wait_until([&] { return output.Submits() > 0U; }));
        pump.SetSuspended(true);
        REQUIRE(wait_until([&] { return !output.IsStarted(); }));
        const auto frozen = output.Submits();
        const auto checks = output.Checks();
        REQUIRE(wait_until([&] { return output.Checks() >= checks + 3; }));
        CHECK(output.Submits() == frozen);
        SUBCASE("Resume on the same worker") {}
        SUBCASE("Restart worker while suspended") {
            pump.Stop();
            pump.StartRealtime();
        }
        pump.SetSuspended(false);
        REQUIRE(wait_until([&] { return output.IsStarted() && output.Submits() > frozen; }));
    }
    SUBCASE("Never started") {
        pump.SetSuspended(true);
        pump.StartRealtime();
        REQUIRE(wait_until([&] { return output.Checks() >= 3; }));
        pump.SetSuspended(false);
        const auto checks = output.Checks();
        REQUIRE(wait_until([&] { return output.Checks() >= checks + 3; }));
        CHECK_FALSE(output.IsStarted());
        CHECK(output.Submits() == 0U);
    }
    pump.Stop();
}

TEST_CASE("manual audio pump releases synchronous step backpressure without idle advancement") {
    using namespace ogplay;
    for (const bool fail_mix : {false, true}) {
        audio::OpenSlesPcmMixer mixer;
        const auto player = mixer.CreatePlayer({48000U, 2U, 16U}, 2U);
        mixer.SetPlayerKind(player, audio::OpenSlesPlayerKind::audio_track_stream);
        const std::vector<std::byte> pcm(4096U);
        REQUIRE(mixer.Enqueue(player, pcm));
        mixer.SetPlayState(player, audio::OpenSlesPlayState::playing);
        std::atomic<std::uint64_t> advanced{};
        session::AudioOutputPump pump(
            [&](std::span<std::int16_t> output, std::uint32_t rate) {
                if (fail_mix) throw std::runtime_error("manual mixer failure");
                static_cast<void>(mixer.MixAdditiveStereoPcm16(output, rate));
                const auto frames = output.size() / 2U;
                advanced.fetch_add(frames);
                return frames;
            }, nullptr, 48000U, 2U,
            [&] { static_cast<void>(mixer.InterruptBlockingWaits()); });
        pump.StartManual([&] { return mixer.BlockingWriterCount() != 0U; });
        auto writer = std::async(std::launch::async, [&] {
            return mixer.EnqueueBlocking(player, pcm, pcm.size());
        });
        // Queued PCM and a blocked writer alone must not consume manual time.
        CHECK(writer.wait_for(std::chrono::milliseconds(20)) == std::future_status::timeout);
        CHECK(advanced == 0U);
        pump.SetManualStepActive(true);
        const auto ready = writer.wait_for(std::chrono::seconds(2));
        if (ready != std::future_status::ready)
            static_cast<void>(mixer.InterruptBlockingWaits());
        const auto result = writer.get();
        pump.SetManualStepActive(false);
        pump.Stop();
        CHECK(ready == std::future_status::ready);
        if (fail_mix) {
            CHECK(result == audio::OpenSlesEnqueueResult::interrupted);
            CHECK_THROWS_WITH(pump.RethrowWorkerFailure(), "manual mixer failure");
        } else {
            CHECK(result == audio::OpenSlesEnqueueResult::enqueued);
            CHECK(advanced >= 1024U);
            CHECK_NOTHROW(pump.RethrowWorkerFailure());
            // Early consumption is charged against later Clock-derived frames.
            CHECK(pump.FramesForTicks(advanced.load(), 48000U) == 0U);
            CHECK(pump.FramesForTicks(480U, 48000U) == 480U);
        }
    }
}
