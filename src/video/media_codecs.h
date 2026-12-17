#pragma once
extern "C" {
#include <libavcodec/avcodec.h>
}

namespace ogplay::video {
inline constexpr struct CodecSpec {
    AVCodecID id;
    const char* mime;
    const char* name;
} codecs[] = {{AV_CODEC_ID_H264, "video/avc", "OMX.google.h264.decoder"},
              {AV_CODEC_ID_MPEG4, "video/mp4v-es", "OMX.google.mpeg4.decoder"},
              {AV_CODEC_ID_H263, "video/3gpp", "OMX.google.h263.decoder"},
              {AV_CODEC_ID_AAC, "audio/mp4a-latm", "OMX.google.aac.decoder"},
              {AV_CODEC_ID_MP3, "audio/mpeg", "OMX.google.mp3.decoder"},
              {AV_CODEC_ID_VORBIS, "audio/vorbis", "OMX.google.vorbis.decoder"}};
}  // namespace ogplay::video
