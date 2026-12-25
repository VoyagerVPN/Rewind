#include "MediaCoreCommon.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <string>
#include <vector>

namespace {

using rewind_media::AvCodecContextPtr;
using rewind_media::AvFormatInputPtr;
using rewind_media::AvFramePtr;
using rewind_media::AvPacketPtr;
using rewind_media::SwsContextPtr;

bool tryParseRationalFps(AVRational rate, double& outFps) noexcept {
    if (rate.num <= 0 || rate.den <= 0) {
        return false;
    }
    const double candidate = av_q2d(rate);
    if (!std::isfinite(candidate) || candidate <= 0.0 || candidate > 1000.0) {
        return false;
    }
    outFps = candidate;
    return true;
}

bool startsWithAsciiCaseInsensitive(const char* text, const char* prefix) noexcept {
    if (!text || !prefix) {
        return false;
    }
    while (*prefix) {
        const unsigned char a = static_cast<unsigned char>(*text);
        const unsigned char b = static_cast<unsigned char>(*prefix);
        if (a == 0 || std::tolower(a) != std::tolower(b)) {
            return false;
        }
        ++text;
        ++prefix;
    }
    return true;
}

bool parseUnsignedComponent(const char*& p, int maxDigits, uint64_t& outValue) noexcept {
    if (!p || !std::isdigit(static_cast<unsigned char>(*p))) {
        return false;
    }
    uint64_t value = 0;
    int digits = 0;
    while (std::isdigit(static_cast<unsigned char>(*p))) {
        if (maxDigits > 0 && digits >= maxDigits) {
            return false;
        }
        const uint64_t digit = static_cast<uint64_t>(*p - '0');
        if (value > (std::numeric_limits<uint64_t>::max() - digit) / 10) {
            return false;
        }
        value = value * 10 + digit;
        ++p;
        ++digits;
    }
    outValue = value;
    return true;
}

bool parseDurationTagValue(const char* raw, double& outSeconds) noexcept {
    if (!raw) {
        return false;
    }
    const char* p = raw;
    while (*p && std::isspace(static_cast<unsigned char>(*p))) {
        ++p;
    }
    uint64_t hours = 0;
    uint64_t minutes = 0;
    uint64_t seconds = 0;
    if (!parseUnsignedComponent(p, 0, hours) || *p != ':') {
        return false;
    }
    ++p;
    if (!parseUnsignedComponent(p, 2, minutes) || minutes >= 60 || *p != ':') {
        return false;
    }
    ++p;
    if (!parseUnsignedComponent(p, 2, seconds) || seconds >= 60) {
        return false;
    }

    double fractional = 0.0;
    if (*p == '.') {
        ++p;
        if (!std::isdigit(static_cast<unsigned char>(*p))) {
            return false;
        }
        double scale = 0.1;
        int fracDigits = 0;
        while (std::isdigit(static_cast<unsigned char>(*p))) {
            if (fracDigits < 9) {
                fractional += static_cast<double>(*p - '0') * scale;
                scale *= 0.1;
                ++fracDigits;
            }
            ++p;
        }
    }

    while (*p && std::isspace(static_cast<unsigned char>(*p))) {
        ++p;
    }
    if (*p != '\0') {
        return false;
    }

    const double total = static_cast<double>(hours) * 3600.0 +
                         static_cast<double>(minutes) * 60.0 +
                         static_cast<double>(seconds) +
                         fractional;
    if (!std::isfinite(total) || total <= 0.0) {
        return false;
    }
    outSeconds = total;
    return true;
}

bool tryReadDurationTag(const AVDictionary* metadata, double& outSeconds) noexcept {
    if (!metadata) {
        return false;
    }
    const AVDictionaryEntry* entry = nullptr;
    while ((entry = av_dict_iterate(metadata, entry)) != nullptr) {
        if (!startsWithAsciiCaseInsensitive(entry->key, "DURATION")) {
            continue;
        }
        if (parseDurationTagValue(entry->value, outSeconds)) {
            return true;
        }
    }
    return false;
}

bool tryExtractDuration(const AVFormatContext* fmt, const AVStream* videoStream, double& outSeconds) noexcept {
    if (fmt->duration != AV_NOPTS_VALUE && fmt->duration > 0) {
        const double seconds = static_cast<double>(fmt->duration) / static_cast<double>(AV_TIME_BASE);
        if (std::isfinite(seconds) && seconds > 0.0) {
            outSeconds = seconds;
            return true;
        }
    }
    if (videoStream->duration != AV_NOPTS_VALUE && videoStream->duration > 0 &&
        videoStream->time_base.num > 0 && videoStream->time_base.den > 0) {
        const double seconds = static_cast<double>(videoStream->duration) * av_q2d(videoStream->time_base);
        if (std::isfinite(seconds) && seconds > 0.0) {
            outSeconds = seconds;
            return true;
        }
    }
    if (tryReadDurationTag(videoStream->metadata, outSeconds)) {
        return true;
    }
    if (tryReadDurationTag(fmt->metadata, outSeconds)) {
        return true;
    }
    return false;
}

bool utf8ToWide(const char* utf8, std::wstring& outWide) {
    outWide.clear();
    if (!utf8 || utf8[0] == '\0') {
        return false;
    }
    const int needed = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, utf8, -1, nullptr, 0);
    if (needed <= 1) {
        return false;
    }
    outWide.resize(static_cast<size_t>(needed - 1));
    const int written = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, utf8, -1, outWide.data(), needed);
    if (written != needed) {
        outWide.clear();
        return false;
    }
    return true;
}

AVPixelFormat chooseMjpegPixelFormat(const AVCodecContext* encCtx, const AVCodec* encoder) noexcept {
    const void* rawFormats = nullptr;
    int count = 0;
    if (avcodec_get_supported_config(encCtx, encoder, AV_CODEC_CONFIG_PIX_FORMAT, 0, &rawFormats, &count) >= 0 &&
        rawFormats && count > 0) {
        const auto* formats = static_cast<const AVPixelFormat*>(rawFormats);
        for (int i = 0; i < count; ++i) {
            if (formats[i] == AV_PIX_FMT_YUVJ420P) {
                return AV_PIX_FMT_YUVJ420P;
            }
        }
        for (int i = 0; i < count; ++i) {
            if (formats[i] == AV_PIX_FMT_YUV420P) {
                return AV_PIX_FMT_YUV420P;
            }
        }
        if (formats[0] != AV_PIX_FMT_NONE) {
            return formats[0];
        }
    }
    return AV_PIX_FMT_YUVJ420P;
}

bool isFullRangeYuvjFormat(AVPixelFormat fmt) noexcept {
    return fmt == AV_PIX_FMT_YUVJ420P || fmt == AV_PIX_FMT_YUVJ422P ||
           fmt == AV_PIX_FMT_YUVJ444P || fmt == AV_PIX_FMT_YUVJ440P ||
           fmt == AV_PIX_FMT_YUVJ411P;
}

bool decodeFirstVideoFrame(AVFormatContext* fmt, int videoStreamIndex, AVStream* videoStream, AvFramePtr& outFrame) {
    const AVCodec* decoder = avcodec_find_decoder(videoStream->codecpar->codec_id);
    if (!decoder) {
        return false;
    }
    AvCodecContextPtr decCtx(avcodec_alloc_context3(decoder));
    if (!decCtx) {
        return false;
    }
    if (avcodec_parameters_to_context(decCtx.get(), videoStream->codecpar) < 0) {
        return false;
    }
    decCtx->thread_count = 1;
    if (avcodec_open2(decCtx.get(), decoder, nullptr) < 0) {
        return false;
    }

    AvPacketPtr pkt(av_packet_alloc());
    AvFramePtr frame(av_frame_alloc());
    if (!pkt || !frame) {
        return false;
    }

    constexpr int kMaxVideoPackets = 512;
    int videoPackets = 0;
    bool gotFrame = false;

    while (videoPackets < kMaxVideoPackets && av_read_frame(fmt, pkt.get()) >= 0) {
        if (pkt->stream_index != videoStreamIndex) {
            av_packet_unref(pkt.get());
            continue;
        }
        ++videoPackets;
        const int sendErr = avcodec_send_packet(decCtx.get(), pkt.get());
        av_packet_unref(pkt.get());
        if (sendErr < 0 && sendErr != AVERROR(EAGAIN) && sendErr != AVERROR_INVALIDDATA) {
            break;
        }
        if (sendErr == AVERROR_INVALIDDATA) {
            continue;
        }
        const int recvErr = avcodec_receive_frame(decCtx.get(), frame.get());
        if (recvErr == 0) {
            gotFrame = true;
            break;
        }
        if (recvErr != AVERROR(EAGAIN)) {
            break;
        }
    }

    if (!gotFrame) {
        if (avcodec_send_packet(decCtx.get(), nullptr) >= 0) {
            if (avcodec_receive_frame(decCtx.get(), frame.get()) == 0) {
                gotFrame = true;
            }
        }
    }

    if (!gotFrame || frame->width <= 0 || frame->height <= 0 || frame->format == AV_PIX_FMT_NONE) {
        return false;
    }
    outFrame = std::move(frame);
    return true;
}

bool writeBufferToUtf8Path(const char* pathUtf8, const uint8_t* data, size_t size) {
    if (!data || size == 0) {
        return false;
    }
    std::wstring widePath;
    if (!utf8ToWide(pathUtf8, widePath)) {
        return false;
    }
    FILE* fp = nullptr;
    if (_wfopen_s(&fp, widePath.c_str(), L"wb") != 0 || !fp) {
        return false;
    }
    const size_t written = std::fwrite(data, 1, size, fp);
    const int flushed = std::fflush(fp);
    const int closed = std::fclose(fp);
    if (written != size || flushed != 0 || closed != 0) {
        _wremove(widePath.c_str());
        return false;
    }
    return true;
}

bool tryWriteThumbnail(
    AVFormatContext* fmt,
    int videoStreamIndex,
    AVStream* videoStream,
    const char* thumbnailJpgUtf8,
    int32_t maxThumbnailWidth) {
    AvFramePtr srcFrame;
    if (!decodeFirstVideoFrame(fmt, videoStreamIndex, videoStream, srcFrame)) {
        return false;
    }

    const int32_t effectiveMaxWidth = maxThumbnailWidth > 0 ? maxThumbnailWidth : 480;
    int dstW = (std::min)(srcFrame->width, static_cast<int>(effectiveMaxWidth));
    if (dstW < 2) {
        dstW = 2;
    } else if (dstW % 2 != 0) {
        dstW -= 1;
    }
    const double scaledHeight = (static_cast<double>(srcFrame->height) * static_cast<double>(dstW)) /
                                static_cast<double>(srcFrame->width);
    int dstH = static_cast<int>(std::llround(scaledHeight / 2.0)) * 2;
    if (dstH < 2) {
        dstH = 2;
    }

    const AVCodec* encoder = avcodec_find_encoder(AV_CODEC_ID_MJPEG);
    if (!encoder) {
        return false;
    }
    AvCodecContextPtr encCtx(avcodec_alloc_context3(encoder));
    if (!encCtx) {
        return false;
    }

    const AVPixelFormat dstFmt = chooseMjpegPixelFormat(encCtx.get(), encoder);
    encCtx->width = dstW;
    encCtx->height = dstH;
    encCtx->pix_fmt = dstFmt;
    encCtx->color_range = AVCOL_RANGE_JPEG;
    encCtx->time_base = AVRational{ 1, 25 };
    encCtx->flags |= AV_CODEC_FLAG_QSCALE;
    encCtx->global_quality = FF_QP2LAMBDA * 4;
    if (avcodec_open2(encCtx.get(), encoder, nullptr) < 0) {
        return false;
    }

    const AVPixelFormat srcFmt = static_cast<AVPixelFormat>(srcFrame->format);
    SwsContextPtr sws(sws_getContext(
        srcFrame->width,
        srcFrame->height,
        srcFmt,
        dstW,
        dstH,
        dstFmt,
        SWS_BILINEAR,
        nullptr,
        nullptr,
        nullptr));
    if (!sws) {
        return false;
    }

    int* invTable = nullptr;
    int* table = nullptr;
    int srcRange = 0;
    int dstRange = 0;
    int brightness = 0;
    int contrast = 0;
    int saturation = 0;
    if (sws_getColorspaceDetails(sws.get(), &invTable, &srcRange, &table, &dstRange, &brightness, &contrast, &saturation) >= 0) {
        const int desiredSrcRange = (isFullRangeYuvjFormat(srcFmt) || srcFrame->color_range == AVCOL_RANGE_JPEG) ? 1 : 0;
        const int srcColorspace = (srcFrame->colorspace == AVCOL_SPC_BT709) ? SWS_CS_ITU709 : SWS_CS_ITU601;
        sws_setColorspaceDetails(
            sws.get(),
            sws_getCoefficients(srcColorspace),
            desiredSrcRange,
            sws_getCoefficients(SWS_CS_ITU601),
            1,
            brightness,
            contrast,
            saturation);
    }

    AvFramePtr dstFrame(av_frame_alloc());
    if (!dstFrame) {
        return false;
    }
    dstFrame->format = dstFmt;
    dstFrame->width = dstW;
    dstFrame->height = dstH;
    dstFrame->color_range = AVCOL_RANGE_JPEG;
    dstFrame->pts = 0;
    if (av_frame_get_buffer(dstFrame.get(), 0) < 0 || av_frame_make_writable(dstFrame.get()) < 0) {
        return false;
    }
    if (sws_scale(
            sws.get(),
            srcFrame->data,
            srcFrame->linesize,
            0,
            srcFrame->height,
            dstFrame->data,
            dstFrame->linesize) <= 0) {
        return false;
    }

    AvPacketPtr encPkt(av_packet_alloc());
    if (!encPkt) {
        return false;
    }
    if (avcodec_send_frame(encCtx.get(), dstFrame.get()) < 0) {
        return false;
    }

    int recvErr = avcodec_receive_packet(encCtx.get(), encPkt.get());
    if (recvErr == AVERROR(EAGAIN)) {
        if (avcodec_send_frame(encCtx.get(), nullptr) < 0) {
            return false;
        }
        recvErr = avcodec_receive_packet(encCtx.get(), encPkt.get());
    }
    if (recvErr != 0 || encPkt->size <= 0) {
        return false;
    }

    // Write only after encoding succeeds so failed encodes leave no partial JPEG behind.
    return writeBufferToUtf8Path(thumbnailJpgUtf8, encPkt->data, static_cast<size_t>(encPkt->size));
}

int32_t mapOpenError(int avErr) noexcept {
    if (avErr == AVERROR(ENOENT) || avErr == AVERROR(EACCES) || avErr == AVERROR(EIO) || avErr == AVERROR(EISDIR)) {
        return REWIND_MEDIA_ERR_IO;
    }
    return REWIND_MEDIA_ERR_FORMAT;
}

} // namespace

extern "C" {

REWIND_MEDIA_API int32_t rewind_media_inspect_clip(
    const char* file_utf8,
    const char* thumbnail_jpg_utf8,
    int32_t max_thumbnail_width,
    RewindClipInfo* out_info,
    char* error_buf,
    int32_t error_buf_size) {
    if (out_info) {
        *out_info = {};
    }
    rewind_media::writeError(error_buf, error_buf_size, "");
    if (!out_info || !file_utf8 || file_utf8[0] == '\0') {
        rewind_media::writeError(error_buf, error_buf_size, "Clip file path and output pointer are required.");
        return REWIND_MEDIA_ERR_INVALID_ARG;
    }

    try {
        AVFormatContext* rawFmt = nullptr;
        const int openErr = avformat_open_input(&rawFmt, file_utf8, nullptr, nullptr);
        if (openErr < 0 || !rawFmt) {
            rewind_media::writeAvError(error_buf, error_buf_size, "Failed to open media file", openErr);
            return mapOpenError(openErr);
        }
        AvFormatInputPtr fmt(rawFmt);

        const int infoErr = avformat_find_stream_info(fmt.get(), nullptr);
        if (infoErr < 0) {
            rewind_media::writeAvError(error_buf, error_buf_size, "Failed to read stream info", infoErr);
            return REWIND_MEDIA_ERR_FORMAT;
        }

        int videoStreamIndex = -1;
        int defaultVideoStreamIndex = -1;
        int32_t audioCount = 0;

        for (unsigned int i = 0; i < fmt->nb_streams; ++i) {
            const AVStream* stream = fmt->streams[i];
            if (!stream || !stream->codecpar) {
                continue;
            }
            if (stream->codecpar->codec_type == AVMEDIA_TYPE_AUDIO) {
                ++audioCount;
            } else if (stream->codecpar->codec_type == AVMEDIA_TYPE_VIDEO &&
                       (stream->disposition & AV_DISPOSITION_ATTACHED_PIC) == 0) {
                if (videoStreamIndex < 0) {
                    videoStreamIndex = static_cast<int>(i);
                }
                if (defaultVideoStreamIndex < 0 && (stream->disposition & AV_DISPOSITION_DEFAULT) != 0) {
                    defaultVideoStreamIndex = static_cast<int>(i);
                }
            }
        }

        if (defaultVideoStreamIndex >= 0) {
            videoStreamIndex = defaultVideoStreamIndex;
        }
        if (videoStreamIndex < 0) {
            rewind_media::writeError(error_buf, error_buf_size, "Media file has no video stream.");
            return REWIND_MEDIA_ERR_FORMAT;
        }

        AVStream* videoStream = fmt->streams[videoStreamIndex];
        const int32_t width = videoStream->codecpar->width;
        const int32_t height = videoStream->codecpar->height;
        if (width <= 0 || height <= 0) {
            rewind_media::writeError(error_buf, error_buf_size, "Media file video dimensions are unavailable.");
            return REWIND_MEDIA_ERR_FORMAT;
        }

        double fps = 30.0;
        if (!tryParseRationalFps(videoStream->avg_frame_rate, fps)) {
            if (!tryParseRationalFps(videoStream->r_frame_rate, fps)) {
                fps = 30.0;
            }
        }

        double durationSeconds = 0.0;
        if (!tryExtractDuration(fmt.get(), videoStream, durationSeconds)) {
            rewind_media::writeError(error_buf, error_buf_size, "Media file duration is unavailable.");
            return REWIND_MEDIA_ERR_FORMAT;
        }

        int32_t thumbnailWritten = 0;
        if (thumbnail_jpg_utf8 && thumbnail_jpg_utf8[0] != '\0') {
            try {
                if (tryWriteThumbnail(fmt.get(), videoStreamIndex, videoStream, thumbnail_jpg_utf8, max_thumbnail_width)) {
                    thumbnailWritten = 1;
                }
            } catch (...) {
                // Valid metadata must still succeed when optional thumbnail extraction fails.
                thumbnailWritten = 0;
            }
        }

        out_info->width = width;
        out_info->height = height;
        out_info->fps = fps;
        out_info->duration_seconds = durationSeconds;
        out_info->audio_stream_count = audioCount;
        out_info->thumbnail_written = thumbnailWritten;
        return REWIND_MEDIA_OK;
    } catch (...) {
        rewind_media::writeError(error_buf, error_buf_size, "Unexpected internal error during clip inspect.");
        return REWIND_MEDIA_ERR_INTERNAL;
    }
}

} // extern "C"
