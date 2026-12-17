#include "ogplay/video/media_codec.h"
#include "ogplay/video/ffmpeg_video_player.h"
#include "media_codecs.h"
#include <cstring>
extern "C" {
#include <libavutil/imgutils.h>
#include <libswresample/swresample.h>
#include <libswscale/swscale.h>
}

namespace ogplay::video {
const std::vector<DecoderInfo>& MediaDecoders() {
    static const auto available = [] {
        std::vector<DecoderInfo> list;
        if (FfmpegAvailable())
            for (auto& spec : codecs)
                if (avcodec_find_decoder(spec.id)) list.push_back({spec.mime, spec.name});
        return list;
    }();
    return available;
}

namespace {
void Check(int rc) {
    if (rc >= 0) return;
    char msg[AV_ERROR_MAX_STRING_SIZE]{};
    av_strerror(rc, msg, sizeof(msg));
    throw VideoPlayerError(std::string("FFmpeg decoder: ") + msg);
}

MediaBytes Extra(const MediaFormat& f) {
    MediaBytes out;
    if (f.mime == "audio/vorbis") {
        if (f.csd.size() != 2) throw VideoPlayerError("missing Vorbis headers");
        // Xiph lacing and a minimal empty comment packet between info and books.
        out.push_back(2);
        out.insert(out.end(), f.csd.front().size() / 255, 255);
        out.push_back(static_cast<uint8_t>(f.csd.front().size() % 255));
        out.push_back(16);
        out.insert(out.end(), f.csd.front().begin(), f.csd.front().end());
        out.insert(out.end(), {3, 'v', 'o', 'r', 'b', 'i', 's', 0, 0, 0, 0, 0, 0, 0, 0, 1});
        out.insert(out.end(), f.csd.back().begin(), f.csd.back().end());
    } else
        for (auto& bytes : f.csd)
            out.insert(out.end(), bytes.begin(), bytes.end());
    return out;
}

MediaBytes Pixels(AVFrame* frame, AVPixelFormat target) {
    int w = frame->width, h = frame->height;
    auto src = static_cast<AVPixelFormat>(frame->format);
    int size = av_image_get_buffer_size(target, w, h, 1);
    Check(size);
    MediaBytes bytes(static_cast<size_t>(size) + AV_INPUT_BUFFER_PADDING_SIZE);
    if (src == target)
        Check(av_image_copy_to_buffer(bytes.data(), size, frame->data, frame->linesize, target, w, h, 1));
    else {
        uint8_t* dst[4]{};
        int strides[4]{};
        Check(av_image_fill_arrays(dst, strides, bytes.data(), target, w, h, 1));
        auto sws = sws_getContext(w, h, src, w, h, target, SWS_BILINEAR, nullptr, nullptr, nullptr);
        if (!sws) throw VideoPlayerError("cannot convert pixels");
        int rows = sws_scale(sws, frame->data, frame->linesize, 0, h, dst, strides);
        sws_freeContext(sws);
        if (rows != h) throw VideoPlayerError("incomplete image");
    }
    bytes.resize(static_cast<size_t>(size));
    return bytes;
}
}  // namespace

struct MediaDecoder::Impl {
    MediaFormat format;
    const AVCodec* codec{};
    AVCodecContext* ctx{};
    bool config_started{}, draining{};
    int valid_samples = -1;

    ~Impl() { avcodec_free_context(&ctx); }

    void Open() {
        if (ctx) return;
        auto extra = Extra(format);
        ctx = avcodec_alloc_context3(codec);
        if (!ctx) throw VideoPlayerError("decoder allocation failed");
        ctx->width = format.width;
        ctx->height = format.height;
        ctx->sample_rate = format.sample_rate;
        if (format.channels) av_channel_layout_default(&ctx->ch_layout, format.channels);
        ctx->pkt_timebase = {1, 1000000};
        ctx->thread_count = 1;
        ctx->max_pixels = 4096 * 4096;
        if (!extra.empty()) {
            ctx->extradata = static_cast<uint8_t*>(av_mallocz(extra.size() + AV_INPUT_BUFFER_PADDING_SIZE));
            if (!ctx->extradata) throw VideoPlayerError("codec data allocation failed");
            std::memcpy(ctx->extradata, extra.data(), extra.size());
            ctx->extradata_size = static_cast<int>(extra.size());
        }
        Check(avcodec_open2(ctx, codec, nullptr));
    }
};

MediaDecoder::MediaDecoder(MediaFormat f) : impl_(std::make_unique<Impl>()) {
    if (!FfmpegAvailable()) throw VideoPlayerError(FfmpegUnavailableReason());
    for (auto& spec : codecs)
        if (f.mime == spec.mime) impl_->codec = avcodec_find_decoder(spec.id);
    if (!impl_->codec) throw VideoCodecUnsupportedError("media", f.mime);
    if (f.width < 0 || f.width > 4096 || f.height < 0 || f.height > 4096 || f.channels < 0 || f.channels > 8 ||
        f.sample_rate < 0 || f.sample_rate > 192000 || f.csd.size() > 4)
        throw VideoPlayerError("invalid media format");
    for (auto& data : f.csd)
        if (data.size() > 1024 * 1024) throw VideoPlayerError("codec data too large");
    impl_->format = std::move(f);
}

MediaDecoder::~MediaDecoder() = default;

void MediaDecoder::ConfigurePacket(MediaBytes bytes) {
    auto& d = *impl_;
    if (!d.config_started) {
        d.format.csd.clear();
        avcodec_free_context(&d.ctx);
        d.config_started = true;
    }
    if (bytes.size() > 1024 * 1024 || d.format.csd.size() >= 4) throw VideoPlayerError("too much codec data");
    d.format.csd.push_back(std::move(bytes));
}

void MediaDecoder::Flush() {
    auto& d = *impl_;
    if (d.ctx) avcodec_flush_buffers(d.ctx);
    d.config_started = d.draining = false;
    d.valid_samples = -1;
}

void MediaDecoder::Send(const MediaSample* sample) {
    auto& d = *impl_;
    if (d.draining) throw VideoPlayerError("packet after EOS");
    d.Open();
    d.config_started = false;
    if (!sample) {
        Check(avcodec_send_packet(d.ctx, nullptr));
        d.draining = true;
        return;
    }
    auto size = sample->data.size();
    if (!size || size > 8 * 1024 * 1024) throw VideoPlayerError("invalid packet size");
    if (d.codec->id == AV_CODEC_ID_VORBIS) {
        if (size <= 4) throw VideoPlayerError("missing Vorbis sample count");
        size -= 4;
        int32_t valid;
        std::memcpy(&valid, sample->data.data() + size, 4);
        if (valid >= 0) d.valid_samples = valid;
    }
    std::unique_ptr<AVPacket, void (*)(AVPacket*)> packet(av_packet_alloc(), [](AVPacket* p) { av_packet_free(&p); });
    if (!packet) throw VideoPlayerError("packet allocation failed");
    Check(av_new_packet(packet.get(), static_cast<int>(size)));
    std::memcpy(packet->data, sample->data.data(), size);
    packet->pts = sample->time_us;
    if (sample->sync) packet->flags |= AV_PKT_FLAG_KEY;
    Check(avcodec_send_packet(d.ctx, packet.get()));
}

std::optional<DecodedSample> MediaDecoder::Receive(bool surface) {
    auto& d = *impl_;
    if (!d.ctx) return {};
    std::shared_ptr<AVFrame> frame(av_frame_alloc(), [](AVFrame* f) { av_frame_free(&f); });
    if (!frame) throw VideoPlayerError("frame allocation failed");
    int rc = avcodec_receive_frame(d.ctx, frame.get());
    if (rc == AVERROR(EAGAIN) || rc == AVERROR_EOF) return {};
    Check(rc);
    DecodedSample result;
    result.time_us = frame->pts;
    result.sync = (frame->flags & AV_FRAME_FLAG_KEY) != 0;
    auto& f = result.format;
    if (d.codec->type == AVMEDIA_TYPE_VIDEO) {
        f.mime = "video/raw";
        f.width = frame->width;
        f.height = frame->height;
        if (f.width < 1 || f.width > 4096 || f.height < 1 || f.height > 4096)
            throw VideoPlayerError("invalid video dimensions");
        if (surface)
            result.rgba = [frame] {
                return VideoFrame{frame->pts / 1000, static_cast<uint32_t>(frame->width),
                                  static_cast<uint32_t>(frame->height), Pixels(frame.get(), AV_PIX_FMT_RGBA)};
            };
        else
            result.bytes = Pixels(frame.get(), AV_PIX_FMT_YUV420P);
    } else {
        f.mime = "audio/raw";
        f.channels = frame->ch_layout.nb_channels;
        f.sample_rate = frame->sample_rate;
        int n = frame->nb_samples;
        if (n < 0 || n > 65536 || f.channels < 1 || f.channels > 8 || f.sample_rate < 4000 || f.sample_rate > 192000)
            throw VideoPlayerError("invalid audio frame");
        if (d.valid_samples >= 0) {
            n = std::min(n, d.valid_samples);
            d.valid_samples -= n;
        }
        result.bytes.resize(static_cast<size_t>(n * f.channels * 2));
        SwrContext* swr = nullptr;
        auto layout = &frame->ch_layout;
        int status = swr_alloc_set_opts2(&swr, layout, AV_SAMPLE_FMT_S16, f.sample_rate, layout,
                                         static_cast<AVSampleFormat>(frame->format), f.sample_rate, 0, nullptr);
        if (status >= 0) status = swr_init(swr);
        auto dst = result.bytes.data();
        if (status >= 0) status = swr_convert(swr, &dst, n, frame->extended_data, n);
        swr_free(&swr);
        Check(status);
        result.bytes.resize(static_cast<size_t>(status * f.channels * 2));
    }
    return result;
}
}  // namespace ogplay::video
