#pragma once
#include "ogplay/video/video_player.h"
#include "ogplay/audio/encoded_audio_stream.h"
struct AVFormatContext;
struct AVIOContext;
struct AVInputFormat;

namespace ogplay::video {
// AVIO holds this object's address for the lifetime of the input.
class FfmpegInput {
protected:
    explicit FfmpegInput(std::shared_ptr<const VideoDataSource> source) : source_(std::move(source)) {}

    FfmpegInput(std::shared_ptr<const audio::EncodedAudioDataSource> source, std::stop_token stop)
        : audio_source_(std::move(source)), source_stop_(stop) {}

    FfmpegInput(const FfmpegInput&) = delete;
    FfmpegInput& operator=(const FfmpegInput&) = delete;
    ~FfmpegInput();
    void OpenInput(const AVInputFormat* input = nullptr);
    [[nodiscard]] std::uint64_t SourceSize() const noexcept;
    static int ReadSource(void* opaque, std::uint8_t* destination, int size);
    static std::int64_t SeekSource(void* opaque, std::int64_t offset, int whence);
    AVFormatContext* format_ = nullptr;
    std::shared_ptr<const VideoDataSource> source_;
    std::shared_ptr<const audio::EncodedAudioDataSource> audio_source_;
    std::stop_token source_stop_;
    AVIOContext* avio_ = nullptr;
    std::uint64_t source_offset_{};
};
}  // namespace ogplay::video
