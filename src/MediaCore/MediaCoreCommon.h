#pragma once
#include "MediaCore.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/avutil.h>
#include <libavutil/channel_layout.h>
#include <libavutil/dict.h>
#include <libavutil/error.h>
#include <libavutil/imgutils.h>
#include <libavutil/log.h>
#include <libavutil/opt.h>
#include <libavutil/rational.h>
#include <libswresample/swresample.h>
#include <libswscale/swscale.h>
}

namespace rewind_media {

struct AvFormatInputDeleter {
    void operator()(AVFormatContext* ctx) const noexcept {
        if (ctx) avformat_close_input(&ctx);
    }
};
using AvFormatInputPtr = std::unique_ptr<AVFormatContext, AvFormatInputDeleter>;

struct AvFormatOutputDeleter {
    void operator()(AVFormatContext* ctx) const noexcept {
        if (!ctx) return;
        if (ctx->pb && !(ctx->oformat && (ctx->oformat->flags & AVFMT_NOFILE))) {
            avio_closep(&ctx->pb);
        }
        avformat_free_context(ctx);
    }
};
using AvFormatOutputPtr = std::unique_ptr<AVFormatContext, AvFormatOutputDeleter>;

struct AvCodecContextDeleter {
    void operator()(AVCodecContext* ctx) const noexcept {
        if (ctx) avcodec_free_context(&ctx);
    }
};
using AvCodecContextPtr = std::unique_ptr<AVCodecContext, AvCodecContextDeleter>;

struct AvPacketDeleter {
    void operator()(AVPacket* pkt) const noexcept {
        if (pkt) av_packet_free(&pkt);
    }
};
using AvPacketPtr = std::unique_ptr<AVPacket, AvPacketDeleter>;

struct AvFrameDeleter {
    void operator()(AVFrame* frame) const noexcept {
        if (frame) av_frame_free(&frame);
    }
};
using AvFramePtr = std::unique_ptr<AVFrame, AvFrameDeleter>;

struct SwrContextDeleter {
    void operator()(SwrContext* swr) const noexcept {
        if (swr) swr_free(&swr);
    }
};
using SwrContextPtr = std::unique_ptr<SwrContext, SwrContextDeleter>;

struct SwsContextDeleter {
    void operator()(SwsContext* sws) const noexcept {
        if (sws) sws_freeContext(sws);
    }
};
using SwsContextPtr = std::unique_ptr<SwsContext, SwsContextDeleter>;

struct AvDictionaryDeleter {
    void operator()(AVDictionary* dict) const noexcept {
        if (dict) av_dict_free(&dict);
    }
};
using AvDictionaryPtr = std::unique_ptr<AVDictionary, AvDictionaryDeleter>;

inline void writeError(char* errorBuf, int32_t errorBufSize, const char* message) noexcept {
    if (!errorBuf || errorBufSize <= 0) return;
    if (!message) {
        errorBuf[0] = '\0';
        return;
    }
    const size_t maxCopy = static_cast<size_t>(errorBufSize - 1);
    const size_t len = (std::min)(std::strlen(message), maxCopy);
    std::memcpy(errorBuf, message, len);
    errorBuf[len] = '\0';
}

inline void writeAvError(char* errorBuf, int32_t errorBufSize, const char* context, int avErr) noexcept {
    char avMsg[AV_ERROR_MAX_STRING_SIZE] = {};
    av_strerror(avErr, avMsg, sizeof(avMsg));
    std::string full = context ? std::string(context) + ": " + avMsg : std::string(avMsg);
    writeError(errorBuf, errorBufSize, full.c_str());
}

} // namespace rewind_media
