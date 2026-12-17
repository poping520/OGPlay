#include "ogplay/video/media_codec.h"
#include <doctest/doctest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <span>
#include <vector>

#include "ogplay/video/ffmpeg_video_player.h"
#include "ogplay/video/decoded_video_player.h"
#include "ogplay/video/video_player.h"

namespace {

[[nodiscard]] std::filesystem::path FixturePath() {
    return std::filesystem::path{OGPLAY_SOURCE_DIR} /
           "tests/fixtures/video/short-mp4v-aac.mp4";
}

class FixtureSource final : public ogplay::video::VideoDataSource {
public:
    explicit FixtureSource(std::filesystem::path path = FixturePath()) {
        std::ifstream input(path, std::ios::binary);
        const std::vector<char> raw{std::istreambuf_iterator<char>{input}, {}};
        bytes_.reserve(raw.size());
        for (const auto value : raw)
            bytes_.push_back(static_cast<std::byte>(static_cast<unsigned char>(value)));
    }
    [[nodiscard]] std::uint64_t Size() const noexcept override { return bytes_.size(); }
    [[nodiscard]] std::size_t ReadAt(
        const std::uint64_t offset,
        const std::span<std::byte> destination) const override {
        if (offset >= bytes_.size()) return 0U;
        const auto count = std::min<std::size_t>(
            destination.size(), bytes_.size() - static_cast<std::size_t>(offset));
        maximum_request = std::max(maximum_request, destination.size());
        std::copy_n(bytes_.begin() + static_cast<std::ptrdiff_t>(offset), count,
                    destination.begin());
        return count;
    }
    mutable std::size_t maximum_request{};
private:
    std::vector<std::byte> bytes_;
};

}  // namespace

TEST_CASE("ffmpeg availability follows the linked SDK and is diagnosable") {
    const bool available = ogplay::video::FfmpegAvailable();
    const std::string reason = ogplay::video::FfmpegUnavailableReason();
    CHECK(available);
    if (available) {
        CHECK(reason.empty());
    } else {
        CHECK_FALSE(reason.empty());
        CHECK_THROWS_AS((void)ogplay::video::OpenFfmpegVideo(FixturePath()),
                        ogplay::video::VideoPlayerError);
    }
    CHECK(ogplay::video::FfmpegAvailable() == available);
}

TEST_CASE("ffmpeg backend decodes the mp4v+aac fixture") {
    auto player = ogplay::video::OpenFfmpegVideo(FixturePath());
    const auto& metadata = player->Metadata();
    CHECK(metadata.width == 64U);
    CHECK(metadata.height == 32U);
    CHECK(metadata.duration_ms > 800);
    CHECK(metadata.duration_ms < 1500);
    REQUIRE(metadata.HasAudio());
    CHECK(metadata.audio_channels == 1U);
    CHECK(metadata.audio_sample_rate == 8000U);

    // Fixture is 8 fps for 1 s; walking the clock must deliver each frame
    // exactly once and in order.
    int frames = 0;
    std::int64_t last_pts = -1;
    for (std::int64_t position = 0; position <= metadata.duration_ms + 500;
         position += 25) {
        auto frame = player->TakeFrame(position);
        if (!frame.has_value()) continue;
        ++frames;
        CHECK(frame->width == 64U);
        CHECK(frame->height == 32U);
        CHECK(frame->rgba8.size() == 64U * 32U * 4U);
        CHECK(frame->position_ms > last_pts);
        last_pts = frame->position_ms;
    }
    CHECK(frames == 8);

    std::vector<std::int16_t> pcm(1024U);
    std::size_t total = 0;
    while (true) {
        const std::size_t got = player->ReadPcm(pcm);
        if (got == 0U) break;
        total += got;
    }
    // ~1 s at 8 kHz mono, allow for encoder priming/padding.
    CHECK(total > 6000U);
    CHECK(total < 10000U);
}

TEST_CASE("ffmpeg backend seek rewinds frame delivery") {
    auto player = ogplay::video::OpenFfmpegVideo(FixturePath());
    auto late = player->TakeFrame(700);
    REQUIRE(late.has_value());
    CHECK(late->position_ms > 500);
    CHECK_THROWS_AS((void)player->TakeFrame(100),
                    ogplay::video::VideoPlayerError);

    player->SeekTo(0);
    auto rewound = player->TakeFrame(0);
    REQUIRE(rewound.has_value());
    CHECK(rewound->position_ms == 0);

    CHECK_THROWS_AS(player->SeekTo(999999), ogplay::video::VideoPlayerError);
}

TEST_CASE("ffmpeg custom IO decodes and seeks without a host path") {
    auto source = std::make_shared<FixtureSource>();
    auto player = ogplay::video::OpenFfmpegVideo(source);
    CHECK(player->Metadata().width == 64U);
    REQUIRE(player->TakeFrame(500).has_value());
    player->SeekTo(0);
    REQUIRE(player->TakeFrame(0).has_value());
    CHECK(source->maximum_request <= 32U * 1024U);
}

TEST_CASE("ffmpeg backend rejects missing and non-video files") {
    CHECK_THROWS_AS((void)ogplay::video::OpenFfmpegVideo(
                        std::filesystem::path{"does-not-exist.mp4"}),
                    ogplay::video::VideoPlayerError);
    CHECK_THROWS_AS(
        (void)ogplay::video::OpenFfmpegVideo(std::filesystem::path{
            OGPLAY_SOURCE_DIR} / "tests/fixtures/audio/short-vorbis.ogg"),
        ogplay::video::VideoPlayerError);
}

TEST_CASE("ffmpeg native picture owns pixels across seek and player retirement") {
    auto player = ogplay::video::OpenFfmpegVideo(FixturePath());
    auto* staged = dynamic_cast<ogplay::video::DecodedVideoPlayer*>(player.get());
    REQUIRE(staged != nullptr);
    auto picture = staged->TakeDecodedPicture(0);
    REQUIRE(picture != nullptr);
    CHECK(picture->PositionMs() == 0);
    CHECK(picture->StorageBytes() > 0U);
    player->SeekTo(700);
    player.reset();
    const auto rgba = picture->ToRgba();
    CHECK(rgba.position_ms == 0);
    CHECK(rgba.width == 64U);
    CHECK(rgba.height == 32U);
    CHECK(rgba.rgba8.size() == 64U * 32U * 4U);
    auto reference = ogplay::video::OpenFfmpegVideo(FixturePath());
    const auto first = reference->TakeFrame(0);
    REQUIRE(first.has_value());
    CHECK(rgba.rgba8 == first->rgba8);
    CHECK_THROWS_AS((void)picture->ToRgba(), ogplay::video::VideoPlayerError);
}

TEST_CASE("ffmpeg 4k native buffering backpressures bytes and resumes without losing PCM") {
    auto player = ogplay::video::OpenFfmpegVideo(
        std::filesystem::path{OGPLAY_SOURCE_DIR} / "tests/fixtures/video/4k60-h264-aac.mp4");
    auto* staged = dynamic_cast<ogplay::video::DecodedVideoPlayer*>(player.get());
    REQUIRE(staged != nullptr);
    std::vector<std::int16_t> pcm(48000);
    std::size_t total = player->ReadPcm(pcm);
    // At 4k/60 fps the pixel-byte watermark is reached well before 48
    // pictures. Backpressure must remain a temporary short read, not EOF.
    CHECK(total > 0U);
    CHECK(total < 30000U);
    CHECK_FALSE(player->PcmEnded());
    for (std::int64_t position = 0; position <= 1500; position += 20) {
        (void)staged->TakeDecodedPicture(position);
        total += player->ReadPcm(pcm);
    }
    CHECK(player->PcmEnded());
    CHECK(total >= 48000U);
    CHECK(total <= 49152U); // one AAC frame of trailing encoder padding
    player->SeekTo(0);
    const auto first = staged->TakeDecodedPicture(0);
    REQUIRE(first != nullptr);
    CHECK(first->PositionMs() == 0);
}

TEST_CASE("ffmpeg names a video codec the SDK was not built with") {
    try {
        (void)ogplay::video::OpenFfmpegVideo(
            std::filesystem::path{OGPLAY_SOURCE_DIR} / "tests/fixtures/video/hevc-aac.mp4");
        FAIL("hevc must not open");
    } catch (const ogplay::video::VideoCodecUnsupportedError& error) {
        CHECK(error.stream() == "video");
        CHECK(error.codec() == "hevc");
    }
}

TEST_CASE("ffmpeg rejects an undecodable audio track instead of dropping it") {
    try {
        (void)ogplay::video::OpenFfmpegVideo(
            std::filesystem::path{OGPLAY_SOURCE_DIR} / "tests/fixtures/video/h264-ac3.mp4");
        FAIL("ac3 audio must not be silently dropped");
    } catch (const ogplay::video::VideoCodecUnsupportedError& error) {
        CHECK(error.stream() == "audio");
        CHECK(error.codec() == "ac3");
    }
}

TEST_CASE("ffmpeg video without audio reports PCM ended from open") {
    auto player = ogplay::video::OpenFfmpegVideo(
        std::filesystem::path{OGPLAY_SOURCE_DIR} / "tests/fixtures/video/h264-silent.mp4");
    CHECK_FALSE(player->Metadata().HasAudio());
    CHECK(player->PcmEnded());
    REQUIRE(player->TakeFrame(0).has_value());
}

TEST_CASE("MediaExtractor Annex B and MediaDecoder reordered AVC drain") {
    using namespace ogplay::video;
    MediaExtractor demux(std::make_shared<FixtureSource>(FixturePath().parent_path() / "h264-silent.mp4"));
    REQUIRE(demux.Tracks().size() == 1);
    const auto& f = demux.Tracks()[0];
    REQUIRE(f.mime == "video/avc");
    REQUIRE(f.csd.size() == 2);
    auto nal = [](const MediaBytes& data) {
        REQUIRE(data.size() >= 5);
        CHECK(data[0] == 0);
        CHECK(data[1] == 0);
        CHECK(data[2] == 0);
        CHECK(data[3] == 1);
        return data[4] & 31;
    };
    CHECK(nal(f.csd[0]) == 7);
    CHECK(nal(f.csd[1]) == 8);
    MediaDecoder decoder(f);
    std::vector<int64_t> pts;
    int frames = 0;
    auto receive = [&] {
        while (auto frame = decoder.Receive()) {
            CHECK(frame->bytes.size() == 64 * 32 * 3 / 2);
            CHECK(frame->time_us == frames * 125000);
            ++frames;
        }
    };
    while (auto sample = demux.Read(0)) {
        nal(sample->data);
        pts.push_back(sample->time_us);
        decoder.Send(&*sample);
        receive();
    }
    CHECK_FALSE(std::is_sorted(pts.begin(), pts.end()));
    CHECK(frames < 8);
    decoder.Send(nullptr);
    receive();
    CHECK(frames == 8);
    CHECK_FALSE(decoder.Receive().has_value());
}

TEST_CASE("MediaExtractor independent MPEG4 and AAC reads and sync seek") {
    using namespace ogplay::video;
    MediaExtractor demux(std::make_shared<FixtureSource>());
    REQUIRE(demux.Tracks().size() == 2);
    auto& audio = demux.Tracks()[1];
    REQUIRE(audio.mime == "audio/mp4a-latm");
    REQUIRE(audio.csd.size() == 1);
    CHECK_FALSE(audio.csd.front().empty());
    MediaDecoder decoder(audio);
    auto first = demux.Read(0);
    REQUIRE(first);
    CHECK(first->sync);
    auto packet = demux.Read(1);
    REQUIRE(packet);
    decoder.Send(&*packet);
    auto frame = decoder.Receive();
    REQUIRE(frame);
    CHECK(frame->format.sample_rate == 8000);
    CHECK(frame->bytes.size() == 2048);
    REQUIRE(demux.Read(0)->time_us > first->time_us);
    demux.Seek(0, 500000, SeekMode::previous);
    CHECK(demux.Read(0)->time_us == first->time_us);
    demux.Seek(1, 500000, SeekMode::next);
    CHECK(demux.Read(1)->time_us == 512000);
    demux.Seek(1, 500000, SeekMode::closest);
    CHECK(demux.Read(1)->time_us == 512000);
}
