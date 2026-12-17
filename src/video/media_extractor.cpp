#include "media_codecs.h"
#include "ffmpeg_input.h"
#include "ogplay/video/ffmpeg_video_player.h"
#include "ogplay/video/media_codec.h"
#include <algorithm>
#include <cstring>
extern "C" {
#include <libavformat/avformat.h>
#include <libavcodec/avcodec.h>
}

namespace ogplay::video {
namespace {
constexpr int max_packet = 8 * 1024 * 1024;
constexpr AVRational micros{1, 1000000};

struct Cursor final : FfmpegInput {
    explicit Cursor(std::shared_ptr<const VideoDataSource> source) : FfmpegInput(std::move(source)) {
        OpenInput();
        if (format_->nb_streams > 16 || avformat_find_stream_info(format_, nullptr) < 0 || format_->nb_streams > 16)
            throw VideoPlayerError("invalid stream table");
    }

    AVFormatContext* Format() const { return format_; }
};

struct Reader {
    std::span<const uint8_t> bytes;

    std::span<const uint8_t> Take(size_t n) {
        if (n > bytes.size()) throw VideoPlayerError("truncated codec data");
        auto part = bytes.first(n);
        bytes = bytes.subspan(n);
        return part;
    }

    unsigned Number(int n = 1) {
        unsigned result = 0;
        for (auto byte : Take(static_cast<size_t>(n)))
            result = result * 256 + byte;
        return result;
    }

    void Nal(MediaBytes& out, int length, int type = 0) {
        auto payload = Take(Number(length));
        if (payload.empty() || (type && (payload.front() & 31) != type) || out.size() + payload.size() + 4 > max_packet)
            throw VideoPlayerError("invalid AVC NAL");
        out.insert(out.end(), {0, 0, 0, 1});
        out.insert(out.end(), payload.begin(), payload.end());
    }

    size_t Lace() {
        size_t size = 0;
        for (;;) {
            auto value = Number();
            size += value;
            if (value < 255) return size;
        }
    }
};

struct Track {
    int stream{}, length{};
    std::unique_ptr<Cursor> cursor;
    std::optional<MediaSample> pending;
    bool ended{};
};

MediaFormat Describe(AVStream* stream, Track& track) {
    auto& p = *stream->codecpar;
    auto codec = avcodec_find_decoder(p.codec_id);
    if (codec)
        for (auto& entry : codecs) {
            if (entry.id == p.codec_id) {
                MediaFormat f;
                f.mime = entry.mime;
                f.width = p.width;
                f.height = p.height;
                f.channels = p.ch_layout.nb_channels;
                f.sample_rate = p.sample_rate;
                if (stream->duration != AV_NOPTS_VALUE)
                    f.duration_us = av_rescale_q(stream->duration, stream->time_base, micros);
                if (p.width > 4096 || p.height > 4096 || p.width < 0 || p.height < 0 || p.extradata_size < 0 ||
                    p.extradata_size > 1024 * 1024)
                    throw VideoPlayerError("stream exceeds bounds");
                f.max_input = std::clamp(p.width * p.height * 3 / 2, 65536, max_packet);
                for (int i = 0; i < avformat_index_get_entries_count(stream); ++i) {
                    auto size = avformat_index_get_entry(stream, i)->size;
                    if (size > max_packet) throw VideoPlayerError("sample too large");
                    f.max_input = std::max(f.max_input, static_cast<int>(size));
                }
                Reader r{{p.extradata, static_cast<size_t>(p.extradata_size)}};
                if (p.codec_id == AV_CODEC_ID_H264) {
                    if (r.Number() != 1) throw VideoPlayerError("invalid avcC");
                    r.Take(3);
                    track.length = (r.Number() & 3) + 1;
                    if (track.length < 4) f.max_input = std::min(max_packet, f.max_input * 3);
                    for (int type : {7, 8}) {
                        auto count = r.Number() & (type == 7 ? 31 : 255);
                        if (!count) throw VideoPlayerError("missing AVC parameter set");
                        auto& data = f.csd.emplace_back();
                        while (count--)
                            r.Nal(data, 2, type);
                    }
                } else if (p.codec_id == AV_CODEC_ID_VORBIS) {
                    if (r.Number() != 2) throw VideoPlayerError("invalid Vorbis headers");
                    auto info = r.Lace(), comment = r.Lace();
                    auto first = r.Take(info);
                    r.Take(comment);
                    if (first.empty() || first.front() != 1 || r.bytes.empty() || r.bytes.front() != 5)
                        throw VideoPlayerError("missing Vorbis headers");
                    f.csd.emplace_back(first.begin(), first.end());
                    f.csd.emplace_back(r.bytes.begin(), r.bytes.end());
                } else if (!r.bytes.empty())
                    f.csd.emplace_back(r.bytes.begin(), r.bytes.end());
                return f;
            }
        }
    throw VideoCodecUnsupportedError(p.codec_type == AVMEDIA_TYPE_VIDEO ? "video" : "audio",
                                     avcodec_get_name(p.codec_id));
}
}  // namespace

struct MediaExtractor::Impl {
    std::shared_ptr<const VideoDataSource> source;
    std::vector<MediaFormat> formats;
    std::vector<Track> tracks;
    std::string mime;

    AVFormatContext* Open(Track& t) {
        if (!t.cursor) t.cursor = std::make_unique<Cursor>(source);
        auto fmt = t.cursor->Format();
        if (static_cast<unsigned>(t.stream) >= fmt->nb_streams) throw VideoPlayerError("stream disappeared");
        return fmt;
    }
};

MediaExtractor::MediaExtractor(std::shared_ptr<const VideoDataSource> source) : impl_(std::make_unique<Impl>()) {
    if (!FfmpegAvailable()) throw VideoPlayerError(FfmpegUnavailableReason());
    if (!source || source->Size() > INT64_MAX) throw VideoPlayerError("invalid source");
    impl_->source = source;
    auto cursor = std::make_unique<Cursor>(source);
    auto fmt = cursor->Format();
    impl_->mime = fmt->iformat == av_find_input_format("ogg")   ? "application/ogg"
                  : fmt->iformat == av_find_input_format("mp3") ? "audio/mpeg"
                                                                : "audio/mp4";
    for (unsigned i = 0; i < fmt->nb_streams; ++i) {
        auto stream = fmt->streams[i];
        if (stream->disposition & AV_DISPOSITION_ATTACHED_PIC) continue;
        if (stream->codecpar->codec_type == AVMEDIA_TYPE_VIDEO) impl_->mime = "video/mp4";
        auto& t = impl_->tracks.emplace_back();
        t.stream = static_cast<int>(i);
        auto f = Describe(stream, t);
        if (!f.duration_us && fmt->duration > 0) f.duration_us = fmt->duration;
        impl_->formats.push_back(std::move(f));
    }
    if (impl_->tracks.empty()) throw VideoPlayerError("no media tracks");
    impl_->tracks.front().cursor = std::move(cursor);
}

MediaExtractor::~MediaExtractor() = default;

const std::vector<MediaFormat>& MediaExtractor::Tracks() const {
    return impl_->formats;
}

std::string MediaExtractor::FileMime() const {
    return impl_->mime;
}

void MediaExtractor::Reset(size_t index) {
    auto& t = impl_->tracks.at(index);
    t.cursor.reset();
    t.ended = false;
    t.pending.reset();
}

std::optional<MediaSample> MediaExtractor::Read(size_t index) {
    auto& t = impl_->tracks.at(index);
    if (t.pending) return std::exchange(t.pending, std::nullopt);
    if (t.ended) return {};
    auto fmt = impl_->Open(t);
    auto release = [](AVPacket* p) { av_packet_free(&p); };
    std::unique_ptr<AVPacket, decltype(release)> packet(av_packet_alloc());
    if (!packet) throw VideoPlayerError("packet allocation failed");
    for (;;) {
        av_packet_unref(packet.get());
        int rc = av_read_frame(fmt, packet.get());
        if (rc == AVERROR_EOF) {
            t.ended = true;
            return {};
        }
        if (rc < 0 || packet->size < 0 || packet->size > max_packet) throw VideoPlayerError("cannot read media packet");
        if (packet->stream_index != t.stream || !packet->size) continue;
        MediaSample result;
        auto pts = packet->pts == AV_NOPTS_VALUE ? packet->dts : packet->pts;
        if (pts == AV_NOPTS_VALUE) throw VideoPlayerError("sample has no timestamp");
        result.time_us = av_rescale_q(pts, fmt->streams[t.stream]->time_base, micros);
        result.sync = (packet->flags & AV_PKT_FLAG_KEY) != 0;
        Reader r{{packet->data, static_cast<size_t>(packet->size)}};
        if (t.length)
            while (!r.bytes.empty())
                r.Nal(result.data, t.length);
        else
            result.data.assign(r.bytes.begin(), r.bytes.end());
        if (Tracks()[index].mime == "audio/vorbis") result.data.insert(result.data.end(), 4, 255);
        return result;
    }
}

void MediaExtractor::Seek(size_t index, int64_t time, SeekMode mode) {
    auto& t = impl_->tracks.at(index);
    time = std::max<int64_t>(time, 0);
    auto locate = [&](int64_t pos) {
        Reset(index);
        if (pos == 0) return;
        auto fmt = impl_->Open(t);
        auto ts = av_rescale_q(pos, micros, fmt->streams[t.stream]->time_base);
        if (av_seek_frame(fmt, t.stream, ts, AVSEEK_FLAG_BACKWARD) < 0) Reset(index);
    };
    // A mov index is in DTS order. Compare sync samples in presentation time.
    locate(time);
    std::optional<int64_t> previous;
    for (;;) {
        auto sample = Read(index);
        if (!sample) break;
        if (!sample->sync) continue;
        auto pts = sample->time_us;
        if (pts < time) {
            previous = pts;
            continue;
        }
        if (pts > time && !previous && time > 0 && t.cursor && pts > 0) {
            locate(0);
            while (auto earlier = Read(index)) {
                if (!earlier->sync) continue;
                if (earlier->time_us >= time) {
                    sample = std::move(earlier);
                    pts = sample->time_us;
                    break;
                }
                previous = earlier->time_us;
            }
        }
        if (!previous || mode == SeekMode::next || pts == time ||
            (mode == SeekMode::closest && pts - time < time - *previous)) {
            t.pending = std::move(sample);
            return;
        }
        break;
    }
    if (previous && mode != SeekMode::next) {
        locate(*previous);
        while (auto sample = Read(index))
            if (sample->sync && sample->time_us == *previous) {
                t.pending = std::move(sample);
                break;
            }
    }
}
}  // namespace ogplay::video
