#pragma once
#include "ogplay/video/video_player.h"

namespace ogplay::video {
using MediaBytes = std::vector<std::uint8_t>;

struct MediaFormat {
    std::string mime;
    int width{}, height{}, sample_rate{}, channels{}, max_input{};
    std::int64_t duration_us{};
    std::vector<MediaBytes> csd;
};

struct MediaSample {
    MediaBytes data;
    std::int64_t time_us{};
    bool sync{};
};
enum class SeekMode { previous, next, closest };

class MediaExtractor {
public:
    explicit MediaExtractor(std::shared_ptr<const VideoDataSource>);
    ~MediaExtractor();
    const std::vector<MediaFormat>& Tracks() const;
    std::string FileMime() const;
    std::optional<MediaSample> Read(std::size_t track);
    void Seek(std::size_t track, std::int64_t time_us, SeekMode mode);
    void Reset(std::size_t track);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

struct DecoderInfo {
    std::string mime, name;
};

const std::vector<DecoderInfo>& MediaDecoders();

struct DecodedSample {
    MediaFormat format;
    std::int64_t time_us{};
    bool sync{};
    MediaBytes bytes;                  // planar YUV420 or interleaved S16
    std::function<VideoFrame()> rgba;  // deferred surface conversion
};

class MediaDecoder {
public:
    explicit MediaDecoder(MediaFormat format);
    ~MediaDecoder();
    void ConfigurePacket(MediaBytes bytes);
    // Receive until empty before sending the next packet. nullptr drains.
    void Send(const MediaSample* sample);
    std::optional<DecodedSample> Receive(bool surface = false);
    void Flush();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
}  // namespace ogplay::video
