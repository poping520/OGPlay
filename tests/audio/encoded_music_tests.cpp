#include <doctest/doctest.h>

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <vector>
#include <chrono>
#include <thread>
#include <utility>

#include "ogplay/audio/encoded_music.h"
#include "ogplay/audio/pcm_mix.h"
#include "ogplay/video/ffmpeg_video_player.h"

namespace {

class CountingSource final : public ogplay::audio::EncodedAudioDataSource {
public:
    explicit CountingSource(std::vector<std::byte> bytes)
        : bytes_(std::move(bytes)) {}
    [[nodiscard]] std::uint64_t Size() const noexcept override {
        return bytes_.size();
    }
    [[nodiscard]] std::size_t ReadAt(
        const std::uint64_t offset, const std::span<std::byte> destination,
        const std::stop_token stop) const override {
        if (stop.stop_requested() || offset >= bytes_.size()) return 0;
        maximum_request = std::max(maximum_request, destination.size());
        total_read += destination.size();
        const auto count = std::min<std::size_t>(
            destination.size(), bytes_.size() - static_cast<std::size_t>(offset));
        std::copy_n(bytes_.begin() + static_cast<std::ptrdiff_t>(offset), count,
                    destination.begin());
        return count;
    }
    mutable std::size_t maximum_request{};
    mutable std::size_t total_read{};
private:
    std::vector<std::byte> bytes_;
};

[[nodiscard]] std::vector<std::byte> ReadSound(const char* name = "short-vorbis.ogg") {
    const auto path = std::filesystem::path{OGPLAY_SOURCE_DIR} /
                      "tests/fixtures/audio" / name;
    std::ifstream input(path, std::ios::binary);
    const std::vector<char> bytes{std::istreambuf_iterator<char>{input}, {}};
    std::vector<std::byte> result;
    result.reserve(bytes.size());
    for (const auto value : bytes) {
        result.push_back(static_cast<std::byte>(
            static_cast<unsigned char>(value)));
    }
    return result;
}

}  // namespace

TEST_CASE("encoded music players keep independent seek duration and mix") {
    const auto encoded = ReadSound();
    ogplay::audio::EncodedMusicMixer mixer;
    const auto first = mixer.Create();
    const auto second = mixer.Create();
    REQUIRE(mixer.SetEncoded(first, encoded));
    REQUIRE(mixer.SetEncoded(second, encoded));
    REQUIRE(mixer.Prepare(first));
    REQUIRE(mixer.Prepare(second));
    CHECK(mixer.DurationMs(first) > 0);
    mixer.SetVolume(first, 1.0F, 0.0F);
    mixer.SetVolume(second, 0.0F, 1.0F);
    mixer.SetLooping(second, true);
    mixer.Start(first);
    mixer.Start(second);
    mixer.SeekMs(first, mixer.DurationMs(first));
    std::vector<std::int16_t> pcm(128U * 2U);
    std::vector<std::int64_t> accumulator(pcm.size());
    mixer.MixIntoAccumulator(accumulator, 48000U);
    ogplay::audio::SaturateStereoPcm16(accumulator, pcm);
    CHECK(std::ranges::any_of(pcm, [](const std::int16_t sample) {
        return sample != 0;
    }));
    mixer.Reset(first);
    CHECK_FALSE(mixer.IsPlaying(first));
    CHECK(mixer.IsPlaying(second));
    mixer.Destroy(first);
    mixer.Destroy(second);
}

TEST_CASE("encoded music rate advances and completes in source time") {
    for (const double rate : {0.5, 2.0}) {
        CAPTURE(rate);
        ogplay::audio::EncodedMusicMixer mixer{ogplay::video::MakeFfmpegAudioDecoder()};
        const auto player = mixer.Create();
        REQUIRE(mixer.SetEncoded(player, ReadSound("short-cbr-mp3.mp3")));
        mixer.SetPlaybackRate(player, rate);
        REQUIRE(mixer.Prepare(player));
        REQUIRE(mixer.DurationMs(player) == 300);
        mixer.Start(player);
        std::vector<std::int64_t> first(1600 * 2);
        mixer.MixIntoAccumulator(first, 16000);
        CHECK(mixer.PositionMs(player) == static_cast<int>(100 * rate));
        CHECK_FALSE(mixer.Completed(player));
        std::vector<std::int64_t> rest((static_cast<std::size_t>(4800 / rate) - 1600 + 1) * 2);
        mixer.MixIntoAccumulator(rest, 16000);
        CHECK(mixer.Completed(player));
        CHECK(mixer.PositionMs(player) == 300);
    }
}

TEST_CASE("encoded music restarts from zero after natural completion") {
    ogplay::audio::EncodedMusicMixer mixer;
    const auto player = mixer.Create();
    REQUIRE(mixer.SetEncoded(player, ReadSound()));
    REQUIRE(mixer.Prepare(player));
    mixer.Start(player);
    std::vector<std::int64_t> drain(48000U * 2U);
    mixer.MixIntoAccumulator(drain, 48000U);
    REQUIRE(mixer.Completed(player));
    mixer.Start(player);
    std::vector<std::int64_t> replay(64U * 2U);
    mixer.MixIntoAccumulator(replay, 48000U);
    CHECK(std::ranges::any_of(replay, [](const auto sample) {
        return sample != 0;
    }));
}

TEST_CASE("incremental music agrees with full decoding across blocks and seeks") {
    using namespace ogplay::audio;
    const auto decoder = ogplay::video::MakeFfmpegAudioDecoder();
    for (const auto* name : {"short-vorbis.ogg", "short-cbr-mp3.mp3"}) {
        CAPTURE(name);
        auto bytes = std::make_shared<const std::vector<std::byte>>(ReadSound(name));
        const auto reference = DecodeEncodedAudio(*bytes, decoder);
        EncodedAudioStream stream(bytes, {}, decoder);
        REQUIRE(stream.Rate() == reference.sample_rate);
        REQUIRE(stream.Channels() == reference.channels);
        REQUIRE(stream.Frames() == reference.Frames());
        bool matches = true;
        for (std::size_t frame = 0; frame < reference.Frames(); ++frame) {
            const auto sample = stream.Sample(frame);
            matches &= sample[0] == reference.interleaved_samples[frame * reference.channels];
            matches &= sample[1] == reference.interleaved_samples[
                frame * reference.channels + (reference.channels == 1 ? 0 : 1)];
        }
        CHECK(matches);
        for (auto frame : {reference.Frames() / 2, std::size_t{0}, reference.Frames() - 1}) {
            CHECK(stream.Sample(frame)[0] == reference.interleaved_samples[frame * reference.channels]);
        }
        CHECK(stream.BufferedPcmBytes() <= 16384U);
        std::stop_source cancelled;
        cancelled.request_stop();
        CHECK_THROWS(EncodedAudioStream(bytes, cancelled.get_token(), decoder));
    }
}

TEST_CASE("music data source is consumed in bounded blocks without ReadAll") {
    using namespace ogplay::audio;
    const auto decoder = ogplay::video::MakeFfmpegAudioDecoder();
    for (const auto* name : {"short-vorbis.ogg", "short-cbr-mp3.mp3"}) {
        auto repeated = ReadSound(name);
        const auto part = repeated;
        while (repeated.size() < 256U * 1024U) {
            repeated.insert(repeated.end(), part.begin(), part.end());
        }
        auto source = std::make_shared<CountingSource>(std::move(repeated));
        std::stop_source cancelled;
        cancelled.request_stop();
        CHECK_THROWS(EncodedAudioStream(source, cancelled.get_token(), decoder));
        EncodedAudioStream stream(source, {}, decoder);
        CHECK(stream.Frames() > 0U);
        CHECK(source->maximum_request <= 64U * 1024U);
        CHECK(source->maximum_request < source->Size());
        CHECK_NOTHROW(static_cast<void>(stream.Sample(stream.Frames() - 1U)));
    }
}

TEST_CASE("encoded music async owners cancel and playback voices remain reserved") {
    using namespace ogplay::audio;
    EncodedMusicMixer mixer;
    std::vector<std::uint32_t> players;
    const auto encoded = ReadSound();
    for (std::size_t i = 0; i < EncodedMusicMixer::kMaximumVoices; ++i) {
        const auto player = mixer.Create();
        players.push_back(player);
        REQUIRE(mixer.SetEncoded(player, encoded));
        REQUIRE(mixer.BeginPrepare(player));
        CHECK_FALSE(mixer.BeginPrepare(player));
    }
    const auto extra = mixer.Create();
    REQUIRE(mixer.SetEncoded(extra, encoded));
    REQUIRE(mixer.Prepare(extra));
    CHECK(mixer.CachedDecodedBytes() <= (players.size() + 1) * (encoded.size() + 16384U));
    for (const auto player : players) {
        mixer.Reset(player);
        CHECK(mixer.PollPrepare(player) == EncodedMusicMixer::PrepareStatus::failed);
        REQUIRE(mixer.SetEncoded(player, encoded));
        REQUIRE(mixer.BeginPrepare(player));
        mixer.Destroy(player);
        CHECK(mixer.PollPrepare(player) == EncodedMusicMixer::PrepareStatus::failed);
    }
    players.clear();
    using StartStatus = EncodedMusicMixer::StartStatus;
    for (std::size_t i = 0; i < EncodedMusicMixer::kMaximumVoices; ++i) {
        const auto player = mixer.Create();
        players.push_back(player);
        REQUIRE(mixer.SetEncoded(player, encoded));
        REQUIRE(mixer.Prepare(player));
        REQUIRE(mixer.Start(player) == StartStatus::started);
        if (i != 0) mixer.Pause(player);
    }
    CHECK(mixer.Start(extra) == StartStatus::voice_limit);
    CHECK_FALSE(mixer.IsPlaying(extra));

    constexpr std::uint32_t output_rate = 48000;
    std::vector<std::int64_t> pcm(2U * output_rate * (1 + mixer.DurationMs(players[0]) / 1000));
    mixer.MixIntoAccumulator(pcm, output_rate);
    REQUIRE(mixer.Completed(players[0]));
    mixer.Stop(players[1]);
    CHECK(mixer.Start(extra) == StartStatus::voice_limit);
    CHECK(mixer.Start(players[0]) == StartStatus::started);
    CHECK(mixer.Start(players[1]) == StartStatus::started);

    mixer.Reset(players[0]);
    CHECK(mixer.Start(extra) == StartStatus::started);
    REQUIRE(mixer.SetEncoded(players[0], encoded));
    REQUIRE(mixer.Prepare(players[0]));
    CHECK(mixer.Start(players[0]) == StartStatus::voice_limit);
    REQUIRE(mixer.SetEncoded(extra, encoded));
    CHECK(mixer.Start(players[0]) == StartStatus::started);
    REQUIRE(mixer.Prepare(extra));
    CHECK(mixer.Start(extra) == StartStatus::voice_limit);
    mixer.Destroy(players[1]);
    CHECK(mixer.Start(extra) == StartStatus::started);
    CHECK(mixer.Stats().peak_reserved_voices == 32U);
    for (const auto player : players)
        mixer.Destroy(player);
    mixer.Destroy(extra);
    CHECK(mixer.CachedDecodedBytes() == 0U);
}

TEST_CASE("encoded music rejects aggregate input overflow before preparation") {
    using namespace ogplay::audio;
    EncodedMusicMixer mixer;
    auto a = mixer.Create(), b = mixer.Create(), c = mixer.Create();
    REQUIRE(mixer.SetEncoded(a, std::vector<std::byte>(kMaximumEncodedAudioBytes)));
    REQUIRE(mixer.SetEncoded(b, std::vector<std::byte>(kMaximumEncodedAudioBytes)));
    CHECK_FALSE(mixer.SetEncoded(c, {std::byte{1}}));
    mixer.Destroy(a);
    CHECK(mixer.SetEncoded(c, {std::byte{1}}));
}

TEST_CASE("encoded music stream gains isolate mute without pausing playback") {
    using namespace ogplay::audio;
    EncodedMusicMixer mixer;
    auto a = mixer.Create(), b = mixer.Create();
    REQUIRE(mixer.SetEncoded(a, ReadSound()));
    REQUIRE(mixer.SetEncoded(b, ReadSound()));
    REQUIRE(mixer.Prepare(a)); REQUIRE(mixer.Prepare(b));
    mixer.SetAudioStream(a, 3); mixer.SetAudioStream(b, 4);
    mixer.SetVolume(a, 1, 0); mixer.SetVolume(b, 0, 1);
    mixer.SetStreamGain(3, 0);
    mixer.Start(a); mixer.Start(b);
    std::vector<std::int64_t> pcm(1024 * 2);
    mixer.MixIntoAccumulator(pcm, 48000);
    bool right{};
    for (std::size_t i = 0; i < pcm.size(); i += 2) {
        REQUIRE(pcm[i] == 0); right |= pcm[i+1] != 0;
    }
    CHECK(right);
    CHECK(mixer.PositionMs(a) > 0);
    CHECK(mixer.PositionMs(a) == mixer.PositionMs(b));
}

TEST_CASE("long encoded music prepares without allocating the complete PCM song") {
    using namespace ogplay::audio;
    const auto part = ReadSound("short-cbr-mp3.mp3");
    const auto decoder = ogplay::video::MakeFfmpegAudioDecoder();
    const auto decoded = DecodeEncodedAudio(part, decoder);
    const auto repeats = kMaximumDecodedPcmBytes / (decoded.interleaved_samples.size() * sizeof(std::int16_t)) + 1;
    REQUIRE(decoded.interleaved_samples.size() * sizeof(std::int16_t) * repeats > kMaximumDecodedPcmBytes);
    std::vector<std::byte> encoded;
    encoded.reserve(part.size() * repeats);
    for (std::size_t i = 0; i < repeats; ++i) encoded.insert(encoded.end(), part.begin(), part.end());
    const auto bytes = encoded.size();
    REQUIRE(bytes < kMaximumEncodedAudioBytes);
    EncodedMusicMixer mixer(decoder);
    const auto player = mixer.Create();
    REQUIRE(mixer.SetEncoded(player, std::move(encoded)));
    REQUIRE(mixer.Prepare(player));
    CHECK(mixer.DurationMs(player) > 600000);
    CHECK(mixer.CachedDecodedBytes() <= bytes + 16384U);
    mixer.Start(player);
    std::vector<std::int64_t> pcm(2048);
    mixer.MixIntoAccumulator(pcm, decoded.sample_rate);
    CHECK(mixer.IsPlaying(player));
    CHECK(mixer.CachedDecodedBytes() <= bytes + 16384U);
}

TEST_CASE("encoded music retains codec information for block decode failure") {
    class FailingStream final : public ogplay::audio::ExternalAudioStream {
    public:
        std::uint32_t Rate() const noexcept override { return 16000; }

        std::uint8_t Channels() const noexcept override { return 1; }

        std::size_t Frames() const noexcept override { return 16000; }

        std::size_t ReadPcm(std::span<std::int16_t> output, std::stop_token) override {
            if (std::exchange(first, false)) {
                std::fill(output.begin(), output.end(), 1);
                return output.size();
            }
            return 0;
        }

        void Rewind() override {}

        bool first{true};
    };

    ogplay::audio::EncodedMusicMixer mixer([](auto, auto) { return std::make_unique<FailingStream>(); });
    const auto player = mixer.Create();
    REQUIRE(mixer.SetEncoded(player, ReadSound("short-cbr-mp3.mp3")));
    REQUIRE(mixer.Prepare(player));
    REQUIRE(mixer.Start(player) == ogplay::audio::EncodedMusicMixer::StartStatus::started);
    std::vector<std::int64_t> pcm(2U * (ogplay::audio::kAudioPcmBlockSamples + 1U));
    mixer.MixIntoAccumulator(pcm, 16000);
    ogplay::audio::AudioDecodeFailure failure;
    REQUIRE(mixer.TakeDecodeFailure(player, &failure));
    CHECK(failure.codec == "mp3");
    CHECK_FALSE(failure.message.empty());
    CHECK_FALSE(mixer.TakeDecodeFailure(player));
    CHECK_FALSE(mixer.IsPlaying(player));
}
