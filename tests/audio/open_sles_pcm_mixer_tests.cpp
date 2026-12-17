#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <span>
#include <stdexcept>
#include <thread>
#include <vector>

#include "ogplay/audio/open_sles_pcm_mixer.h"

namespace {

[[nodiscard]] std::vector<std::byte> Pcm16(
    const std::initializer_list<std::int16_t> samples) {
    std::vector<std::byte> bytes;
    bytes.reserve(samples.size() * 2U);
    for (const auto sample : samples) {
        const auto value = static_cast<std::uint16_t>(sample);
        bytes.push_back(static_cast<std::byte>(value & 0xffU));
        bytes.push_back(static_cast<std::byte>(value >> 8U));
    }
    return bytes;
}

}  // namespace

TEST_CASE("OpenSL sub-frame buffers occupy slots until a playing pull") {
    using namespace ogplay::audio;
    OpenSlesPcmMixer mixer;
    const auto player = mixer.CreatePlayer({48000U, 2U, 16U}, 1U);
    mixer.SetPrefetchFrames(player, 1U);
    const std::array pcm{std::byte{0xff}};
    REQUIRE(mixer.Enqueue(player, pcm));
    CHECK_FALSE(mixer.Enqueue(player, pcm));
    CHECK(mixer.QueueState(player).count == 1U);
    CHECK(mixer.Snapshot(player).queued_bytes == 1U);
    std::array<std::int16_t, 2> output{};
    CHECK(mixer.MixAdditiveStereoPcm16(output, 48000U).empty());
    mixer.SetPlayState(player, OpenSlesPlayState::paused);
    CHECK(mixer.MixAdditiveStereoPcm16(output, 48000U).empty());
    CHECK(mixer.QueueState(player).count == 1U);
    CHECK(mixer.QueueState(player).play_index == 0U);
    SUBCASE("Clear discards without reporting consumption") {
        mixer.Clear(player);
        mixer.SetPlayState(player, OpenSlesPlayState::playing);
        CHECK(mixer.MixAdditiveStereoPcm16(output, 48000U).empty());
        CHECK(mixer.QueueState(player).play_index == 0U);
        CHECK(mixer.Snapshot(player).underrun_count == 0U);
    }
    SUBCASE("STOPPED preserves the unreturned buffer until PLAYING") {
        mixer.SetPlayState(player, OpenSlesPlayState::stopped);
        CHECK(mixer.MixAdditiveStereoPcm16(output, 48000U).empty());
        CHECK(mixer.QueueState(player).count == 1U);
        mixer.SetPlayState(player, OpenSlesPlayState::playing);
        const auto consumed = mixer.MixAdditiveStereoPcm16(output, 48000U);
        REQUIRE(consumed.size() == 1U);
        CHECK(consumed[0].player == player);
        CHECK(consumed[0].sequence == 1U);
        CHECK(mixer.QueueState(player).play_index == 1U);
        CHECK(mixer.Snapshot(player).underrun_output_frames == 1U);
    }
    CHECK(output == std::array<std::int16_t, 2>{});
    CHECK(mixer.QueueState(player).count == 0U);
    CHECK(mixer.Snapshot(player).queued_bytes == 0U);
    CHECK(mixer.Snapshot(player).consumed_source_frames == 0U);
    CHECK(mixer.MixAdditiveStereoPcm16(output, 48000U).empty());
}

TEST_CASE("OpenSL mixed queues play only whole frames within each buffer") {
    using namespace ogplay::audio;
    OpenSlesPcmMixer mixer;
    const auto player = mixer.CreatePlayer({48000U, 2U, 16U}, 4U);
    mixer.SetPrefetchFrames(player, 2048U);
    REQUIRE(mixer.Enqueue(player, std::array{std::byte{0xff}}));
    std::vector<std::byte> block;
    std::vector<std::int16_t> expected;
    for (std::int16_t frame = 1; frame <= 1024; ++frame) {
        const auto pcm = Pcm16({frame, static_cast<std::int16_t>(-frame)});
        block.insert(block.end(), pcm.begin(), pcm.end());
        expected.push_back(frame);
        expected.push_back(static_cast<std::int16_t>(-frame));
    }
    REQUIRE(mixer.Enqueue(player, block));
    REQUIRE(mixer.Enqueue(player, Pcm16({1234, -2345, 32767})));
    // A later buffer must start on its own frame boundary, ignoring the prior tail.
    REQUIRE(mixer.Enqueue(player, Pcm16({3456, -4567})));
    expected.insert(expected.end(), {1234, -2345, 3456, -4567});
    CHECK(mixer.Snapshot(player).queued_bytes == 4107U);
    mixer.SetPlayState(player, OpenSlesPlayState::playing);
    std::vector<std::int16_t> output(expected.size() - 2U);
    const auto consumed = mixer.MixAdditiveStereoPcm16(output, 48000U);
    REQUIRE(consumed.size() == 4U);
    for (std::size_t index = 0; index < consumed.size(); ++index) {
        CHECK(consumed[index].player == player);
        CHECK(consumed[index].sequence == index + 1U);
    }
    CHECK(std::equal(output.begin(), output.end(), expected.begin()));
    CHECK(mixer.Snapshot(player).consumed_source_frames == 1025U);
    std::array<std::int16_t, 2> following{};
    CHECK(mixer.MixAdditiveStereoPcm16(following, 48000U).empty());
    CHECK(following == std::array<std::int16_t, 2>{3456, -4567});
    CHECK(mixer.QueueState(player).count == 0U);
    CHECK(mixer.QueueState(player).play_index == 4U);
    CHECK(mixer.Snapshot(player).consumed_source_frames == 1026U);
    CHECK(mixer.Snapshot(player).queued_bytes == 0U);
    CHECK(mixer.Snapshot(player).underrun_count == 0U);
}

TEST_CASE("OpenSL zero-frame handoff works with full prefetch and resampling") {
    using namespace ogplay::audio;
    OpenSlesPcmMixer mixer;
    const auto player = mixer.CreatePlayer({24000U, 2U, 16U}, 4U);
    mixer.SetPrefetchFrames(player, 1U);
    REQUIRE(mixer.Enqueue(player, Pcm16({1000, -1000})));
    REQUIRE(mixer.Enqueue(player, std::array{std::byte{0xff}}));
    REQUIRE(mixer.Enqueue(player, std::array{std::byte{0xff}, std::byte{0xff}, std::byte{0xff}}));
    REQUIRE(mixer.Enqueue(player, Pcm16({3000, -3000})));
    mixer.SetPlayState(player, OpenSlesPlayState::playing);
    const auto consumed = mixer.MixAdditiveStereoPcm16({}, 48000U);
    REQUIRE(consumed.size() == 3U);
    for (std::size_t index = 0; index < consumed.size(); ++index)
        CHECK(consumed[index].sequence == index + 1U);
    CHECK(mixer.QueueState(player).count == 1U);
    CHECK(mixer.Snapshot(player).queued_bytes == 8U);
    std::array<std::int16_t, 8> output{};
    std::vector<OpenSlesConsumedBuffer> later;
    for (std::size_t offset = 0; offset < output.size(); offset += 2U) {
        const auto events = mixer.MixAdditiveStereoPcm16(std::span{output}.subspan(offset, 2U), 48000U);
        later.insert(later.end(), events.begin(), events.end());
    }
    REQUIRE(later.size() == 1U);
    CHECK(later[0].sequence == 4U);
    CHECK(output == std::array<std::int16_t, 8>{1000, -1000, 2000, -2000, 3000, -3000, 3000, -3000});
    CHECK(mixer.Snapshot(player).consumed_source_frames == 2U);
    CHECK(mixer.Snapshot(player).queued_bytes == 0U);
}

TEST_CASE("AudioTrack enqueue still rejects partial PCM frames") {
    using namespace ogplay::audio;
    OpenSlesPcmMixer mixer;
    for (const auto kind : {OpenSlesPlayerKind::audio_track_stream, OpenSlesPlayerKind::audio_track_static}) {
        const auto player = mixer.CreatePlayer({48000U, 2U, 16U}, 1U);
        mixer.SetPlayerKind(player, kind);
        const auto pcm = Pcm16({1000, -1000, 2000});
        CHECK_THROWS_AS(static_cast<void>(mixer.Enqueue(player, pcm)), std::invalid_argument);
        CHECK_THROWS_AS(static_cast<void>(mixer.EnqueueBlocking(player, pcm, 16U)), std::invalid_argument);
        CHECK(mixer.QueueState(player).count == 0U);
    }
}

TEST_CASE("OpenSL explicit TopUp pulls only playing queues without advancing playback") {
    using namespace ogplay::audio;
    OpenSlesPcmMixer mixer;
    const auto player = mixer.CreatePlayer({48000U, 2U, 16U}, 3U);
    mixer.SetPrefetchFrames(player, 1U);
    REQUIRE(mixer.Enqueue(player, std::array{std::byte{0xff}}));
    REQUIRE(mixer.Enqueue(player, Pcm16({1000, -1000, 32767})));
    REQUIRE(mixer.Enqueue(player, Pcm16({2000, -2000})));
    CHECK(mixer.TopUpBufferQueue(player).empty());
    mixer.SetPlayState(player, OpenSlesPlayState::paused);
    CHECK(mixer.TopUpBufferQueue(player).empty());
    CHECK(mixer.QueueState(player).count == 3U);
    mixer.SetPlayState(player, OpenSlesPlayState::playing);
    const auto consumed = mixer.TopUpBufferQueue(player);
    REQUIRE(consumed.size() == 2U);
    CHECK(consumed[0].sequence == 1U);
    CHECK(consumed[1].sequence == 2U);
    CHECK(mixer.QueueState(player).count == 1U);
    CHECK(mixer.QueueState(player).play_index == 2U);
    CHECK(mixer.PositionFrames(player) == 0U);
    CHECK(mixer.TopUpBufferQueue(player).empty());
    std::array<std::int16_t, 2> output{};
    const auto later = mixer.MixAdditiveStereoPcm16(output, 48000U);
    REQUIRE(later.size() == 1U);
    CHECK(later[0].sequence == 3U);
    CHECK(output == std::array<std::int16_t, 2>{1000, -1000});
    CHECK(mixer.PositionFrames(player) == 1U);
    CHECK(mixer.QueueState(player).count == 0U);
    CHECK(mixer.Snapshot(player).underrun_count == 0U);
    for (const auto kind : {OpenSlesPlayerKind::audio_track_stream, OpenSlesPlayerKind::audio_track_static}) {
        const auto track = mixer.CreatePlayer({48000U, 2U, 16U}, 1U);
        mixer.SetPlayerKind(track, kind);
        REQUIRE(mixer.Enqueue(track, Pcm16({1000, -1000})));
        mixer.SetPlayState(track, OpenSlesPlayState::playing);
        CHECK(mixer.TopUpBufferQueue(track).empty());
        CHECK(mixer.QueueState(track).count == 1U);
        CHECK(mixer.PositionFrames(track) == 0U);
    }
}

TEST_CASE("OpenSL mixer queues plays pauses clears and reports consumption") {
    ogplay::audio::OpenSlesPcmMixer mixer;
    const auto player = mixer.CreatePlayer({48000U, 1U, 16U}, 1U);
    mixer.SetPrefetchFrames(player, 2048U);
    const auto pcm = Pcm16({1000, 2000, 3000, 4000});
    CHECK(mixer.Enqueue(player, pcm));
    CHECK_FALSE(mixer.Enqueue(player, pcm));
    CHECK(mixer.QueueState(player).count == 1U);
    std::array<std::int16_t, 8> output{};
    mixer.SetPlayState(player, ogplay::audio::OpenSlesPlayState::paused);
    CHECK(mixer.MixAdditiveStereoPcm16(output, 48000U).empty());
    CHECK(output == std::array<std::int16_t, 8>{});
    mixer.SetPlayState(player, ogplay::audio::OpenSlesPlayState::playing);
    const auto consumed = mixer.MixAdditiveStereoPcm16(output, 48000U);
    REQUIRE(consumed.size() == 1U);
    CHECK(consumed[0].player == player);
    CHECK(output == std::array<std::int16_t, 8>{
                        1000, 1000, 2000, 2000, 3000, 3000, 4000, 4000});
    CHECK(mixer.QueueState(player).play_index == 1U);
    mixer.Clear(player);
    mixer.DestroyPlayer(player);
    CHECK_FALSE(mixer.HasPlayer(player));
    CHECK_THROWS(static_cast<void>(mixer.QueueState(player)));
}

TEST_CASE("AudioTrack byte budget blocks until playback frees space") {
    ogplay::audio::OpenSlesPcmMixer mixer;
    const auto player = mixer.CreatePlayer({48000U, 1U, 16U}, 255U);
    mixer.SetPlayerKind(player, ogplay::audio::OpenSlesPlayerKind::audio_track_stream);
    const auto pcm = Pcm16({1000, 2000, 3000, 4000});
    REQUIRE(mixer.EnqueueBlocking(player, pcm, pcm.size()) ==
            ogplay::audio::OpenSlesEnqueueResult::enqueued);
    CHECK(mixer.QueuedBytes(player) == pcm.size());

    std::atomic result{ogplay::audio::OpenSlesEnqueueResult::interrupted};
    ogplay::audio::OpenSlesEnqueueProgress progress;
    std::jthread writer([&] { result = mixer.EnqueueBlocking(player, pcm, pcm.size(), &progress); });
    bool parked{};
    for (std::size_t attempt = 0; attempt < 100000U; ++attempt) {
        if (mixer.BlockingWriterCount() == 1U) {
            parked = true;
            break;
        }
        std::this_thread::yield();
    }
    if (!parked) static_cast<void>(mixer.InterruptBlockingWaits());
    REQUIRE(parked);
    CHECK(mixer.QueuedBytes(player) == pcm.size());

    mixer.SetPlayState(player, ogplay::audio::OpenSlesPlayState::playing);
    std::array<std::int16_t, 2> output{};
    static_cast<void>(mixer.MixAdditiveStereoPcm16(output, 48000U));
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (mixer.QueuedBytes(player) < pcm.size() && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::yield();
    }
    if (mixer.QueuedBytes(player) < pcm.size()) {
        static_cast<void>(mixer.InterruptBlockingWaits());
    }
    writer.join();
    CHECK(result.load() == ogplay::audio::OpenSlesEnqueueResult::enqueued);
    CHECK(progress.bytes == 2U);
    CHECK(mixer.QueuedBytes(player) == pcm.size());
}

TEST_CASE("AudioTrack budget-sized write refills in parts before the queue drains") {
    using namespace ogplay::audio;
    OpenSlesPcmMixer mixer;
    const auto player = mixer.CreatePlayer({48000U, 1U, 16U}, 255U);
    mixer.SetPlayerKind(player, OpenSlesPlayerKind::audio_track_stream);
    const auto pcm = Pcm16({1000, 2000, 3000, 4000});
    REQUIRE(mixer.EnqueueBlocking(player, pcm, pcm.size()) == OpenSlesEnqueueResult::enqueued);
    mixer.SetPlayState(player, OpenSlesPlayState::playing);

    std::atomic<std::size_t> written{};
    std::jthread writer([&] {
        OpenSlesEnqueueProgress progress;
        auto remaining = std::span<const std::byte>{pcm};
        while (!remaining.empty() &&
               mixer.EnqueueBlocking(player, remaining, pcm.size(), &progress) == OpenSlesEnqueueResult::enqueued) {
            remaining = remaining.subspan(progress.bytes);
            written.store(pcm.size() - remaining.size());
        }
    });

    for (const std::size_t expected : {4U, 8U}) {
        std::array<std::int16_t, 4> output{};
        static_cast<void>(mixer.MixAdditiveStereoPcm16(output, 48000U));
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        while (written.load() < expected && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::yield();
        }
        const auto actual = written.load();
        if (actual != expected) {
            static_cast<void>(mixer.InterruptBlockingWaits());
            writer.join();
        }
        REQUIRE(actual == expected);
        CHECK(mixer.QueuedBytes(player) == pcm.size());
    }
    writer.join();
    CHECK(mixer.Snapshot(player).underrun_count == 0U);
}

TEST_CASE("AudioTrack blocking enqueue is interrupted by teardown") {
    ogplay::audio::OpenSlesPcmMixer mixer;
    const auto player = mixer.CreatePlayer({48000U, 1U, 16U}, 255U);
    mixer.SetPlayerKind(player, ogplay::audio::OpenSlesPlayerKind::audio_track_stream);
    const auto pcm = Pcm16({1000, 2000, 3000, 4000});
    REQUIRE(mixer.EnqueueBlocking(player, pcm, pcm.size()) ==
            ogplay::audio::OpenSlesEnqueueResult::enqueued);

    std::atomic result{ogplay::audio::OpenSlesEnqueueResult::enqueued};
    std::jthread writer([&] {
        result = mixer.EnqueueBlocking(player, pcm, pcm.size());
    });
    bool parked{};
    for (std::size_t attempt = 0; attempt < 100000U; ++attempt) {
        if (mixer.BlockingWriterCount() == 1U) {
            parked = true;
            break;
        }
        std::this_thread::yield();
    }
    const auto interrupted = mixer.InterruptBlockingWaits();
    writer.join();
    REQUIRE(parked);
    CHECK(interrupted == 1U);
    CHECK(result.load() == ogplay::audio::OpenSlesEnqueueResult::interrupted);
    CHECK(mixer.EnqueueBlocking(player, pcm, pcm.size()) ==
          ogplay::audio::OpenSlesEnqueueResult::interrupted);
}

TEST_CASE("AudioTrack blocking enqueue wakes when its player is destroyed") {
    ogplay::audio::OpenSlesPcmMixer mixer;
    const auto player = mixer.CreatePlayer({48000U, 1U, 16U}, 255U);
    mixer.SetPlayerKind(player, ogplay::audio::OpenSlesPlayerKind::audio_track_stream);
    const auto pcm = Pcm16({1000, 2000, 3000, 4000});
    REQUIRE(mixer.EnqueueBlocking(player, pcm, pcm.size()) ==
            ogplay::audio::OpenSlesEnqueueResult::enqueued);

    std::atomic result{ogplay::audio::OpenSlesEnqueueResult::enqueued};
    std::jthread writer([&] {
        result = mixer.EnqueueBlocking(player, pcm, pcm.size());
    });
    while (mixer.BlockingWriterCount() == 0U) std::this_thread::yield();
    mixer.DestroyPlayer(player);
    writer.join();
    CHECK(result.load() ==
          ogplay::audio::OpenSlesEnqueueResult::player_destroyed);
}

TEST_CASE("AudioTrack stop interrupts a blocked enqueue") {
    ogplay::audio::OpenSlesPcmMixer mixer;
    const auto player = mixer.CreatePlayer({48000U, 1U, 16U}, 255U);
    mixer.SetPlayerKind(
        player, ogplay::audio::OpenSlesPlayerKind::audio_track_stream);
    const auto pcm = Pcm16({1000, 2000, 3000, 4000});
    REQUIRE(mixer.EnqueueBlocking(player, pcm, pcm.size()) ==
            ogplay::audio::OpenSlesEnqueueResult::enqueued);
    std::atomic result{ogplay::audio::OpenSlesEnqueueResult::enqueued};
    std::jthread writer([&] {
        result = mixer.EnqueueBlocking(player, pcm, pcm.size());
    });
    while (mixer.BlockingWriterCount() == 0U) std::this_thread::yield();
    mixer.SetPlayState(player, ogplay::audio::OpenSlesPlayState::stopped);
    writer.join();
    CHECK(result.load() == ogplay::audio::OpenSlesEnqueueResult::interrupted);
}

TEST_CASE("OpenSL double speed refills across buffers within one mix") {
    using namespace ogplay::audio;
    OpenSlesPcmMixer mixer;
    const auto player = mixer.CreatePlayer({48000U, 1U, 16U}, 3U);
    mixer.SetPrefetchFrames(player, 4);
    mixer.SetPlaybackRate(player, 2.0F);
    for (int i = 0; i < 3; ++i)
        REQUIRE(mixer.Enqueue(player, Pcm16({100, 200, 300, 400})));
    mixer.SetPlayState(player, OpenSlesPlayState::playing);
    std::array<std::int16_t, 12> output{};
    CHECK(mixer.MixAdditiveStereoPcm16(output, 48000).size() == 3);
    CHECK(output == std::array<std::int16_t, 12>{100, 100, 300, 300, 100, 100, 300, 300, 100, 100, 300, 300});
    CHECK(mixer.PositionFrames(player) == 12);
    CHECK(mixer.Snapshot(player).underrun_count == 0);
}

TEST_CASE("OpenSL channel controls and mono pan change gain without stopping playback") {
    using namespace ogplay::audio;
    OpenSlesPcmMixer mixer;
    const auto sample = [&]() {
        std::array<std::int16_t, 2> output{};
        static_cast<void>(mixer.MixAdditiveStereoPcm16(output, 48000));
        return output;
    };
    SUBCASE("mute takes precedence over solo and direct level scales both channels") {
        const auto player = mixer.CreatePlayer({48000U, 2U, 16U}, 1U);
        mixer.SetPrefetchFrames(player, 4);
        REQUIRE(mixer.Enqueue(player, Pcm16({1000, 2000, 1000, 2000, 1000, 2000, 1000, 2000})));
        mixer.SetPlayState(player, OpenSlesPlayState::playing);
        mixer.SetOpenSlesVolume(player, {.solo_mask = 1});
        CHECK(sample() == std::array<std::int16_t, 2>{1000, 0});
        mixer.SetOpenSlesVolume(player, {.mute_mask = 1, .solo_mask = 1});
        CHECK(sample() == std::array<std::int16_t, 2>{0, 0});
        mixer.SetOpenSlesVolume(player, {.mute_mask = 1});
        CHECK(sample() == std::array<std::int16_t, 2>{0, 2000});
        mixer.SetOpenSlesVolume(player, {.direct_level = -2000});
        CHECK(sample() == std::array<std::int16_t, 2>{100, 200});
        CHECK(mixer.PositionFrames(player) == 4);
    }
    SUBCASE("disabled pan preserves position and enabled mono uses equal power") {
        const auto player = mixer.CreatePlayer({48000U, 1U, 16U}, 1U);
        mixer.SetPrefetchFrames(player, 4);
        REQUIRE(mixer.Enqueue(player, Pcm16({1000, 1000, 1000, 1000})));
        mixer.SetPlayState(player, OpenSlesPlayState::playing);
        mixer.SetStereoPosition(player, 500);
        CHECK(sample() == std::array<std::int16_t, 2>{1000, 1000});
        mixer.EnableStereoPosition(player, true);
        CHECK(sample() == std::array<std::int16_t, 2>{382, 923});
        mixer.EnableStereoPosition(player, false);
        CHECK(sample() == std::array<std::int16_t, 2>{1000, 1000});
        mixer.EnableStereoPosition(player, true);
        CHECK(sample() == std::array<std::int16_t, 2>{382, 923});
    }
}

TEST_CASE("OpenSL mixer decodes PCM8 resamples and applies volume mute pan") {
    ogplay::audio::OpenSlesPcmMixer mixer;
    const auto player = mixer.CreatePlayer({24000U, 1U, 8U}, 2U);
    mixer.SetPrefetchFrames(player, 2048U);
    const std::array pcm{std::byte{128}, std::byte{192}, std::byte{255}};
    REQUIRE(mixer.Enqueue(player, pcm));
    mixer.SetVolume(player, -602);
    mixer.SetStereoPosition(player, 1000);
    mixer.EnableStereoPosition(player, true);
    mixer.SetPlayState(player, ogplay::audio::OpenSlesPlayState::playing);
    std::array<std::int16_t, 8> output{};
    const auto early_consumed = mixer.MixAdditiveStereoPcm16(output, 48000U);
    REQUIRE(early_consumed.size() == 1U);
    CHECK(output[0] == 0);
    CHECK(output[1] == 0);
    CHECK(output[2] == 0);
    CHECK(output[3] > 3000);
    CHECK(output[4] == 0);
    CHECK(output[5] > output[3]);
    mixer.SetMute(player, true);
    output.fill(7);
    const auto muted_consumed =
        mixer.MixAdditiveStereoPcm16(output, 48000U);
    CHECK(output == std::array<std::int16_t, 8>{7, 7, 7, 7, 7, 7, 7, 7});
    CHECK(muted_consumed.empty());
    CHECK(early_consumed[0].player == player);
    CHECK(mixer.QueueState(player).count == 0U);
    CHECK(mixer.QueueState(player).play_index == 1U);
}

TEST_CASE("OpenSL mixer additively saturates multiple players and serializes controls") {
    ogplay::audio::OpenSlesPcmMixer mixer;
    const auto left = mixer.CreatePlayer({48000U, 2U, 16U}, 2U);
    mixer.SetPrefetchFrames(left, 2048U);
    const auto right = mixer.CreatePlayer({48000U, 2U, 16U}, 2U);
    mixer.SetPrefetchFrames(right, 2048U);
    const auto pcm = Pcm16({30000, 30000, 30000, 30000});
    REQUIRE(mixer.Enqueue(left, pcm));
    REQUIRE(mixer.Enqueue(right, pcm));
    mixer.SetPlayState(left, ogplay::audio::OpenSlesPlayState::playing);
    mixer.SetPlayState(right, ogplay::audio::OpenSlesPlayState::playing);
    std::array<std::int16_t, 4> output{1000, 1000, 1000, 1000};
    const auto consumed = mixer.MixAdditiveStereoPcm16(output, 48000U);
    CHECK(consumed.size() == 2U);
    CHECK(output == std::array<std::int16_t, 4>{32767, 32767, 32767, 32767});

    const auto concurrent = mixer.CreatePlayer({48000U, 1U, 16U}, 8U);
    mixer.SetPrefetchFrames(concurrent, 2048U);
    std::jthread renderer{[&] {
        std::array<std::int16_t, 16> block{};
        for (std::size_t iteration = 0; iteration < 64U; ++iteration) {
            static_cast<void>(mixer.MixAdditiveStereoPcm16(block, 48000U));
        }
    }};
    for (std::size_t iteration = 0; iteration < 64U; ++iteration) {
        mixer.SetMute(concurrent, iteration % 2U == 0U);
        mixer.SetPlayState(concurrent, ogplay::audio::OpenSlesPlayState::paused);
    }
    renderer.join();
    CHECK(mixer.HasPlayer(concurrent));
}

TEST_CASE("OpenSL mixer keeps resample phase across buffer boundaries") {
    ogplay::audio::OpenSlesPcmMixer mixer;
    const auto player = mixer.CreatePlayer({24000U, 1U, 16U}, 4U);
    mixer.SetPrefetchFrames(player, 2048U);
    const auto first = Pcm16({0, 20000});
    const auto second = Pcm16({20000, 0});
    REQUIRE(mixer.Enqueue(player, first));
    REQUIRE(mixer.Enqueue(player, second));
    mixer.SetPlayState(player, ogplay::audio::OpenSlesPlayState::playing);
    std::array<std::int16_t, 16> split{};
    static_cast<void>(mixer.MixAdditiveStereoPcm16(
        std::span{split}.first(2U), 48000U));
    static_cast<void>(mixer.MixAdditiveStereoPcm16(
        std::span{split}.subspan(2U, 2U), 48000U));
    static_cast<void>(mixer.MixAdditiveStereoPcm16(
        std::span{split}.subspan(4U, 12U), 48000U));

    ogplay::audio::OpenSlesPcmMixer whole;
    const auto other = whole.CreatePlayer({24000U, 1U, 16U}, 4U);
    whole.SetPrefetchFrames(other, 2048U);
    REQUIRE(whole.Enqueue(other, Pcm16({0, 20000, 20000, 0})));
    whole.SetPlayState(other, ogplay::audio::OpenSlesPlayState::playing);
    std::array<std::int16_t, 16> combined{};
    static_cast<void>(whole.MixAdditiveStereoPcm16(combined, 48000U));
    CHECK(split == combined);
}

TEST_CASE("OpenSL mixer cancels opposite signals without intermediate clip") {
    ogplay::audio::OpenSlesPcmMixer mixer;
    const auto left = mixer.CreatePlayer({48000U, 1U, 16U}, 1U);
    mixer.SetPrefetchFrames(left, 2048U);
    const auto right = mixer.CreatePlayer({48000U, 1U, 16U}, 1U);
    mixer.SetPrefetchFrames(right, 2048U);
    REQUIRE(mixer.Enqueue(left, Pcm16({30000})));
    REQUIRE(mixer.Enqueue(right, Pcm16({-30000})));
    mixer.SetPlayState(left, ogplay::audio::OpenSlesPlayState::playing);
    mixer.SetPlayState(right, ogplay::audio::OpenSlesPlayState::playing);
    std::array<std::int16_t, 2> output{};
    static_cast<void>(mixer.MixAdditiveStereoPcm16(output, 48000U));
    CHECK(output == std::array<std::int16_t, 2>{0, 0});
}

TEST_CASE("AudioTrack static buffers replay after stop without being consumed") {
    ogplay::audio::OpenSlesPcmMixer mixer;
    const auto player = mixer.CreatePlayer({48000U, 1U, 16U}, 1U);
    mixer.SetPlayerKind(player, ogplay::audio::OpenSlesPlayerKind::audio_track_static);
    REQUIRE(mixer.Enqueue(player, Pcm16({1000, 2000})));
    mixer.SetPlayState(player, ogplay::audio::OpenSlesPlayState::playing);
    std::array<std::int16_t, 4> first{};
    static_cast<void>(mixer.MixAdditiveStereoPcm16(first, 48000U));
    CHECK(first == std::array<std::int16_t, 4>{1000, 1000, 2000, 2000});
    mixer.SetPlayState(player, ogplay::audio::OpenSlesPlayState::stopped);
    mixer.SetPlayState(player, ogplay::audio::OpenSlesPlayState::playing);
    std::array<std::int16_t, 4> second{};
    static_cast<void>(mixer.MixAdditiveStereoPcm16(second, 48000U));
    CHECK(second == first);
}

TEST_CASE("OpenSL mixer 44.1 kHz resample matches across 1 and 17 frame pumps") {
    std::vector<std::byte> pcm;
    for (std::int16_t value = 0; value < 64; ++value) {
        const auto frame = Pcm16({static_cast<std::int16_t>(value * 400)});
        pcm.insert(pcm.end(), frame.begin(), frame.end());
    }
    const auto mix = [&](const std::size_t frames_per_call) {
        ogplay::audio::OpenSlesPcmMixer mixer;
        const auto player = mixer.CreatePlayer({44100U, 1U, 16U}, 1U);
        mixer.SetPrefetchFrames(player, 2048U);
        REQUIRE(mixer.Enqueue(player, pcm));
        mixer.SetPlayState(player, ogplay::audio::OpenSlesPlayState::playing);
        std::array<std::int16_t, 140> output{};
        std::size_t filled{};
        while (filled + frames_per_call <= 70U) {
            static_cast<void>(mixer.MixAdditiveStereoPcm16(
                std::span{output}.subspan(filled * 2U, frames_per_call * 2U),
                48000U));
            filled += frames_per_call;
        }
        if (filled < 70U) {
            static_cast<void>(mixer.MixAdditiveStereoPcm16(
                std::span{output}.subspan(filled * 2U, (70U - filled) * 2U),
                48000U));
        }
        return output;
    };
    CHECK(mix(1U) == mix(17U));
    CHECK(mix(1U) == mix(70U));
}

TEST_CASE("OpenSL mixer output is independent of mix block size") {
    const auto pcm = Pcm16({1000, 2000, 3000, 4000, 5000, 6000, 7000, 8000});
    const auto mix = [&](const std::size_t frames_per_call) {
        ogplay::audio::OpenSlesPcmMixer mixer;
        const auto player = mixer.CreatePlayer({48000U, 1U, 16U}, 1U);
        mixer.SetPrefetchFrames(player, 2048U);
        REQUIRE(mixer.Enqueue(player, pcm));
        mixer.SetPlayState(player, ogplay::audio::OpenSlesPlayState::playing);
        std::array<std::int16_t, 16> output{};
        for (std::size_t frame = 0; frame < 8U; frame += frames_per_call) {
            static_cast<void>(mixer.MixAdditiveStereoPcm16(
                std::span{output}.subspan(frame * 2U, frames_per_call * 2U),
                48000U));
        }
        return output;
    };
    CHECK(mix(1U) == mix(8U));
    CHECK(mix(1U) == mix(2U));
}

TEST_CASE("OpenSL mixer Clear resets play_index") {
    ogplay::audio::OpenSlesPcmMixer mixer;
    const auto player = mixer.CreatePlayer({48000U, 1U, 16U}, 2U);
    mixer.SetPrefetchFrames(player, 2048U);
    REQUIRE(mixer.Enqueue(player, Pcm16({1})));
    mixer.SetPlayState(player, ogplay::audio::OpenSlesPlayState::playing);
    std::array<std::int16_t, 2> output{};
    static_cast<void>(mixer.MixAdditiveStereoPcm16(output, 48000U));
    CHECK(mixer.QueueState(player).play_index == 1U);
    mixer.Clear(player);
    CHECK(mixer.QueueState(player).play_index == 0U);
    CHECK(mixer.QueueState(player).count == 0U);
}

TEST_CASE("OpenSL mixer 8 kHz resample matches 1 17 and 1024 frame pumps") {
    std::vector<std::byte> pcm;
    for (std::int16_t value = 0; value < 200; ++value) {
        const auto frame = Pcm16({static_cast<std::int16_t>(value * 50)});
        pcm.insert(pcm.end(), frame.begin(), frame.end());
    }
    const auto mix = [&](const std::size_t frames_per_call) {
        ogplay::audio::OpenSlesPcmMixer mixer;
        const auto player = mixer.CreatePlayer({8000U, 1U, 16U}, 1U);
        mixer.SetPrefetchFrames(player, 2048U);
        REQUIRE(mixer.Enqueue(player, pcm));
        mixer.SetPlayState(player, ogplay::audio::OpenSlesPlayState::playing);
        std::array<std::int16_t, 2400> output{};
        std::size_t filled{};
        const std::size_t total = 1200U;
        while (filled < total) {
            const auto chunk = std::min(frames_per_call, total - filled);
            static_cast<void>(mixer.MixAdditiveStereoPcm16(
                std::span{output}.subspan(filled * 2U, chunk * 2U), 48000U));
            filled += chunk;
        }
        return output;
    };
    CHECK(mix(1U) == mix(17U));
    CHECK(mix(1U) == mix(1024U));
}

TEST_CASE("AudioTrack static loop and rate replay the same buffer") {
    ogplay::audio::OpenSlesPcmMixer mixer;
    const auto player = mixer.CreatePlayer({48000U, 1U, 16U}, 1U);
    mixer.SetPlayerKind(player, ogplay::audio::OpenSlesPlayerKind::audio_track_static);
    mixer.SetLoop(player, 0U, 2U, 1);
    REQUIRE(mixer.Enqueue(player, Pcm16({1000, 2000})));
    mixer.SetPlayState(player, ogplay::audio::OpenSlesPlayState::playing);
    std::array<std::int16_t, 8> output{};
    static_cast<void>(mixer.MixAdditiveStereoPcm16(output, 48000U));
    CHECK(output == std::array<std::int16_t, 8>{
                        1000, 1000, 2000, 2000, 1000, 1000, 2000, 2000});
    mixer.SetPlaybackRate(player, 2.0F);
    mixer.SetPlayState(player, ogplay::audio::OpenSlesPlayState::stopped);
    mixer.SetPlayState(player, ogplay::audio::OpenSlesPlayState::playing);
    std::array<std::int16_t, 4> doubled{};
    static_cast<void>(mixer.MixAdditiveStereoPcm16(doubled, 48000U));
    CHECK(doubled[0] == 1000);
    CHECK(mixer.PositionFrames(player) >= 1U);
}

TEST_CASE("AudioTrack blocking enqueue wakes a second writer") {
    ogplay::audio::OpenSlesPcmMixer mixer;
    const auto player = mixer.CreatePlayer({48000U, 1U, 16U}, 8U);
    mixer.SetPlayerKind(player, ogplay::audio::OpenSlesPlayerKind::audio_track_stream);
    const auto pcm = Pcm16({1000, 2000});
    REQUIRE(mixer.EnqueueBlocking(player, pcm, pcm.size()) ==
            ogplay::audio::OpenSlesEnqueueResult::enqueued);
    std::atomic<int> first{-1};
    std::atomic<int> second{-1};
    std::atomic started{0U};
    std::jthread writer_a([&] {
        started.fetch_add(1U);
        first = static_cast<int>(mixer.EnqueueBlocking(player, pcm, pcm.size()));
    });
    std::jthread writer_b([&] {
        started.fetch_add(1U);
        second = static_cast<int>(mixer.EnqueueBlocking(player, pcm, pcm.size()));
    });
    while (started.load() < 2U) std::this_thread::yield();
    mixer.SetPlayState(player, ogplay::audio::OpenSlesPlayState::playing);
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(2);
    std::array<std::int16_t, 8> output{};
    while ((first.load() < 0 || second.load() < 0) &&
           std::chrono::steady_clock::now() < deadline) {
        static_cast<void>(mixer.MixAdditiveStereoPcm16(output, 48000U));
        std::this_thread::yield();
    }
    static_cast<void>(mixer.InterruptBlockingWaits());
    writer_a.join();
    writer_b.join();
    CHECK(first.load() ==
          static_cast<int>(ogplay::audio::OpenSlesEnqueueResult::enqueued));
    CHECK(second.load() ==
          static_cast<int>(ogplay::audio::OpenSlesEnqueueResult::enqueued));
}

TEST_CASE("AudioTrack stream snapshot counts underrun episodes and frames") {
    ogplay::audio::OpenSlesPcmMixer mixer;
    const auto player = mixer.CreatePlayer({48000U, 1U, 16U}, 4U);
    mixer.SetPlayerKind(
        player, ogplay::audio::OpenSlesPlayerKind::audio_track_stream);
    mixer.SetPlayState(player, ogplay::audio::OpenSlesPlayState::playing);

    std::array<std::int16_t, 20> first_gap{};
    static_cast<void>(mixer.MixAdditiveStereoPcm16(first_gap, 48000U));
    std::array<std::int16_t, 10> same_gap{};
    static_cast<void>(mixer.MixAdditiveStereoPcm16(same_gap, 48000U));
    auto snapshot = mixer.Snapshot(player);
    CHECK(snapshot.consumed_source_frames == 0U);
    CHECK(snapshot.underrun_output_frames == 15U);
    CHECK(snapshot.underrun_count == 1U);

    REQUIRE(mixer.Enqueue(player, Pcm16({1000, 2000})));
    std::array<std::int16_t, 4> recovered{};
    static_cast<void>(mixer.MixAdditiveStereoPcm16(recovered, 48000U));
    std::array<std::int16_t, 6> second_gap{};
    static_cast<void>(mixer.MixAdditiveStereoPcm16(second_gap, 48000U));
    snapshot = mixer.Snapshot(player);
    CHECK(snapshot.queued_bytes == 0U);
    CHECK(snapshot.consumed_source_frames == 2U);
    CHECK(snapshot.underrun_output_frames == 18U);
    CHECK(snapshot.underrun_count == 2U);
}

TEST_CASE("OpenSL prefetch single 1440 frame refill has no block silence") {
    using namespace ogplay::audio;
    OpenSlesPcmMixer mixer;
    const auto player = mixer.CreatePlayer({48000U, 2U, 16U}, 1U);
    mixer.SetPrefetchFrames(player, 2048U);
    const auto constant = [](std::size_t frames) {
        std::vector<std::byte> pcm(frames * 4U);
        for (std::size_t offset = 0; offset < pcm.size(); offset += 2U) {
            pcm[offset] = std::byte{0xe8};
            pcm[offset + 1U] = std::byte{0x03};
        }
        return pcm;
    };
    REQUIRE(mixer.Enqueue(player, constant(7200U)));
    mixer.SetPlayState(player, OpenSlesPlayState::playing);
    const auto block = constant(1440U);
    std::size_t callbacks{}, silence{}, delayed{};
    bool delay_once{};
    SUBCASE("immediate refill") {}
    SUBCASE("occasional whole pump delay during steady supply") {
        delay_once = true;
    }
    for (std::size_t round = 0; round < 300U; ++round) {
        std::array<std::int16_t, 2048> output{};
        const auto consumed = mixer.MixAdditiveStereoPcm16(output, 48000U);
        for (std::size_t frame = 0; frame < 1024U; ++frame) {
            if (round * 1024U + frame >= 7200U && output[frame * 2U] == 0) ++silence;
        }
        // Delay callback 50 by one full pump during steady supply, then resume normal supply.
        if (delayed != 0U) {
            REQUIRE(mixer.Enqueue(player, block));
            --delayed;
        }
        for (const auto& event : consumed) {
            CHECK(event.player == player);
            ++callbacks;
            if (delay_once && callbacks == 50U) {
                ++delayed;
                delay_once = false;
            } else
                REQUIRE(mixer.Enqueue(player, block));
        }
    }
    CHECK(silence == 0U);
    CHECK(callbacks == 210U);  // initial 7200 frames plus 209 complete 1440-frame handoffs.
    CHECK(mixer.QueueState(player).play_index == callbacks);
    CHECK(mixer.Snapshot(player).underrun_count == 0U);
}

TEST_CASE("OpenSL prefetch releases before playback and obeys lifecycle") {
    using namespace ogplay::audio;
    OpenSlesPcmMixer mixer;
    const auto player = mixer.CreatePlayer({48000U, 1U, 16U}, 1U);
    CHECK_THROWS(mixer.SetPrefetchFrames(player, 0U));
    CHECK_THROWS(mixer.SetPlayState(player, OpenSlesPlayState::playing));
    mixer.SetPrefetchFrames(player, 4U);
    const auto first = Pcm16({100, 200, 300});
    const auto second = Pcm16({1000, 2000, 3000});
    REQUIRE(mixer.Enqueue(player, first));
    mixer.SetPlayState(player, OpenSlesPlayState::paused);
    std::span<std::int64_t> empty;
    CHECK(mixer.MixIntoAccumulator(empty, 48000U).empty());
    CHECK(mixer.QueueState(player).count == 1U);
    mixer.SetPlayState(player, OpenSlesPlayState::playing);
    REQUIRE(mixer.MixIntoAccumulator(empty, 48000U).size() == 1U);
    CHECK(mixer.PositionFrames(player) == 0U);
    CHECK(mixer.QueueState(player).count == 0U);
    CHECK(mixer.QueueState(player).play_index == 1U);
    REQUIRE(mixer.Enqueue(player, second));  // released host-owned block does not fill guest capacity
    CHECK_FALSE(mixer.Enqueue(player, second));
    CHECK(mixer.MixIntoAccumulator(empty, 48000U).empty());  // second partially pulled
    mixer.SetPlayState(player, OpenSlesPlayState::paused);
    std::array<std::int16_t, 2> paused{};
    CHECK(mixer.MixAdditiveStereoPcm16(paused, 48000U).empty());
    CHECK(paused[0] == 0);
    CHECK(mixer.PositionFrames(player) == 0U);
    SUBCASE("Clear flushes both prefetched and unreturned buffers") {
        mixer.Clear(player);
        CHECK(mixer.QueueState(player).count == 0U);
        CHECK(mixer.QueueState(player).play_index == 0U);
        mixer.SetPlayState(player, OpenSlesPlayState::playing);
        CHECK(mixer.MixAdditiveStereoPcm16(paused, 48000U).empty());
        CHECK(paused[0] == 0);
        CHECK(mixer.Snapshot(player).underrun_count == 0U);
    }
    SUBCASE("STOPPED drops handed-off data and rewinds partial pull of retained block") {
        mixer.SetPlayState(player, OpenSlesPlayState::stopped);
        CHECK(mixer.QueueState(player).count == 1U);
        CHECK(mixer.QueueState(player).play_index == 1U);
        mixer.SetPlayState(player, OpenSlesPlayState::playing);
        CHECK(mixer.MixAdditiveStereoPcm16(paused, 48000U).size() == 1U);
        CHECK(paused[0] == 1000);
        CHECK(mixer.PositionFrames(player) == 1U);
    }
}

TEST_CASE("OpenSL prefetch counts real starvation episodes and frames") {
    using namespace ogplay::audio;
    OpenSlesPcmMixer mixer;
    const auto player = mixer.CreatePlayer({48000U, 1U, 16U}, 1U);
    mixer.SetPrefetchFrames(player, 4U);
    mixer.SetPlayState(player, OpenSlesPlayState::playing);
    std::array<std::int64_t, 8> output{};
    std::vector<OpenSlesPcmMixer::PlayerId> starved;
    static_cast<void>(mixer.MixIntoAccumulator(output, 48000U, &starved));
    CHECK(mixer.Snapshot(player).underrun_count == 0U);  // never had data
    REQUIRE(mixer.Enqueue(player, Pcm16({100, 200})));
    static_cast<void>(mixer.MixIntoAccumulator(output, 48000U, &starved));
    REQUIRE(starved.size() == 1U);
    CHECK(starved.front() == player);
    CHECK(mixer.Snapshot(player).underrun_output_frames == 2U);
    static_cast<void>(mixer.MixIntoAccumulator(output, 48000U, &starved));
    CHECK(starved.size() == 1U);
    CHECK(mixer.TrySnapshot(player)->underrun_output_frames == 6U);
    REQUIRE(mixer.Enqueue(player, Pcm16({300, 400})));
    static_cast<void>(mixer.MixIntoAccumulator(output, 48000U, &starved));
    CHECK(starved.size() == 2U);
    CHECK(mixer.Snapshot(player).underrun_count == 2U);
    CHECK(mixer.Snapshot(player).underrun_output_frames == 8U);
    CHECK(mixer.TrySnapshotBufferQueues()->front().second.underrun_count == 2U);
    std::uint64_t expected_gap = 8U;
    for (const auto state : {OpenSlesPlayState::paused, OpenSlesPlayState::stopped}) {
        mixer.SetPlayState(player, state);
        static_cast<void>(mixer.MixIntoAccumulator(output, 48000U, &starved));
        CHECK(mixer.Snapshot(player).underrun_output_frames == expected_gap);
        expected_gap += 4U;
        mixer.SetPlayState(player, OpenSlesPlayState::playing);
        static_cast<void>(mixer.MixIntoAccumulator(output, 48000U, &starved));
    }
    CHECK(mixer.Snapshot(player).underrun_count == 4U);
}

TEST_CASE("OpenSL prefetch never plays past a buffer the guest still owns when step exceeds one") {
    using namespace ogplay::audio;
    OpenSlesPcmMixer mixer;
    // A 96 kHz source into 48 kHz output advances two source frames per output frame.
    const auto player = mixer.CreatePlayer({96000U, 1U, 16U}, 1U);
    mixer.SetPrefetchFrames(player, 3U);
    REQUIRE(mixer.Enqueue(player, Pcm16({100, 200, 300, 400})));
    mixer.SetPlayState(player, OpenSlesPlayState::playing);
    std::size_t released{};
    for (std::size_t round = 0; round < 4U; ++round) {
        std::array<std::int64_t, 8> output{};
        released += mixer.MixIntoAccumulator(output, 48000U).size();
        const auto state = mixer.QueueState(player);
        CHECK(state.count + released == 1U);
        CHECK(state.play_index == released);
    }
    CHECK(released == 1U);
    CHECK(mixer.Snapshot(player).consumed_source_frames == 4U);
    CHECK(mixer.Snapshot(player).queued_bytes == 0U);
}

TEST_CASE("OpenSL prefetch preserves 44.1 and 22.05 kHz cross-buffer resampling") {
    using namespace ogplay::audio;
    for (const auto rate : {44100U, 22050U}) {
        const auto render = [rate](bool split) {
            OpenSlesPcmMixer mixer;
            const auto player = mixer.CreatePlayer({rate, 1U, 16U}, 2U);
            mixer.SetPrefetchFrames(player, 1024U * 2U * rate / 48000U);
            if (split) {
                REQUIRE(mixer.Enqueue(player, Pcm16({1000, 2000, 3000})));
                REQUIRE(mixer.Enqueue(player, Pcm16({4000, 5000, 6000})));
            } else
                REQUIRE(mixer.Enqueue(player, Pcm16({1000, 2000, 3000, 4000, 5000, 6000})));
            mixer.SetPlayState(player, OpenSlesPlayState::playing);
            std::array<std::int16_t, 32> output{};
            std::size_t callbacks{};
            for (std::size_t frame = 0; frame < 16U; ++frame)
                callbacks += mixer.MixAdditiveStereoPcm16(std::span{output}.subspan(frame * 2U, 2U), 48000U).size();
            CHECK(callbacks == (split ? 2U : 1U));
            return output;
        };
        CHECK(render(true) == render(false));
    }
}

TEST_CASE("OpenSL prefetch fixed one-pump refill delay reports protocol throughput starvation") {
    using namespace ogplay::audio;
    OpenSlesPcmMixer mixer;
    const auto player = mixer.CreatePlayer({48000U, 1U, 16U}, 1U);
    mixer.SetPrefetchFrames(player, 2048U);
    std::vector<std::byte> startup(7200U * 2U), block(1440U * 2U);
    for (auto* pcm : {&startup, &block})
        for (std::size_t offset = 0; offset < pcm->size(); offset += 2U)
            (*pcm)[offset] = std::byte{1};
    REQUIRE(mixer.Enqueue(player, startup));
    mixer.SetPlayState(player, OpenSlesPlayState::playing);
    std::size_t pending{}, silence{};
    for (std::size_t round = 0; round < 100U; ++round) {
        std::array<std::int16_t, 2048> output{};
        const auto consumed = mixer.MixAdditiveStereoPcm16(output, 48000U);
        for (std::size_t frame = 0; frame < 1024U; ++frame)
            if (output[frame * 2U] == 0) ++silence;
        if (pending != 0U) {
            REQUIRE(mixer.Enqueue(player, block));
            --pending;
        }
        pending += consumed.size();
    }
    const auto snapshot = mixer.Snapshot(player);
    CHECK(silence > 0U);
    CHECK(snapshot.underrun_count > 1U);
    CHECK(snapshot.underrun_output_frames == silence);
}
