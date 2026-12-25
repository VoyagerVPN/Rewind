#include "MediaCoreCommon.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <cerrno>
#include <cmath>
#include <cstdint>
#include <limits>
#include <string>
#include <vector>

namespace {

using rewind_media::AvDictionaryPtr;
using rewind_media::AvFormatInputPtr;
using rewind_media::AvFormatOutputPtr;
using rewind_media::AvPacketPtr;

constexpr double kDurationEpsilonSeconds = 1e-9;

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

bool getFileSizeUtf8(const char* pathUtf8, int64_t& outSize) noexcept {
    outSize = 0;
    std::wstring widePath;
    if (!utf8ToWide(pathUtf8, widePath)) {
        return false;
    }
    WIN32_FILE_ATTRIBUTE_DATA data{};
    if (!GetFileAttributesExW(widePath.c_str(), GetFileExInfoStandard, &data)) {
        return false;
    }
    if ((data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
        return false;
    }
    LARGE_INTEGER size{};
    size.LowPart = data.nFileSizeLow;
    size.HighPart = static_cast<LONG>(data.nFileSizeHigh);
    if (size.QuadPart < 0) {
        return false;
    }
    outSize = size.QuadPart;
    return true;
}

void removeFileQuietlyUtf8(const char* pathUtf8) noexcept {
    std::wstring widePath;
    if (!utf8ToWide(pathUtf8, widePath)) {
        return;
    }
    (void)DeleteFileW(widePath.c_str());
}

bool isIoError(int avErr) noexcept {
    return avErr == AVERROR(ENOENT) ||
           avErr == AVERROR(EACCES) ||
           avErr == AVERROR(EPERM) ||
           avErr == AVERROR(EIO) ||
           avErr == AVERROR(EISDIR) ||
           avErr == AVERROR(ENOTDIR) ||
           avErr == AVERROR(ENAMETOOLONG) ||
           avErr == AVERROR(EMFILE) ||
           avErr == AVERROR(EBADF) ||
           avErr == AVERROR(ENODEV) ||
           avErr == AVERROR(ENOSPC) ||
           avErr == AVERROR(EROFS);
}

bool isValidTimeBase(AVRational tb) noexcept {
    return tb.num > 0 && tb.den > 0;
}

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

bool safeSubtractInt64(int64_t a, int64_t b, int64_t& outDiff) noexcept {
    if ((b > 0 && a < (std::numeric_limits<int64_t>::min)() + b) ||
        (b < 0 && a > (std::numeric_limits<int64_t>::max)() + b)) {
        return false;
    }
    outDiff = a - b;
    return true;
}

struct DiscoveredStreams {
    int videoStreamIndex = -1;
    std::vector<int> audioStreamIndices;
};

DiscoveredStreams discoverStreams(const AVFormatContext* fmt) {
    DiscoveredStreams result;
    int defaultVideoIndex = -1;
    for (unsigned int i = 0; i < fmt->nb_streams; ++i) {
        const AVStream* stream = fmt->streams[i];
        if (!stream || !stream->codecpar) {
            continue;
        }
        if (stream->codecpar->codec_type == AVMEDIA_TYPE_AUDIO) {
            result.audioStreamIndices.push_back(static_cast<int>(i));
        } else if (stream->codecpar->codec_type == AVMEDIA_TYPE_VIDEO &&
                   (stream->disposition & AV_DISPOSITION_ATTACHED_PIC) == 0) {
            if (result.videoStreamIndex < 0) {
                result.videoStreamIndex = static_cast<int>(i);
            }
            if (defaultVideoIndex < 0 && (stream->disposition & AV_DISPOSITION_DEFAULT) != 0) {
                defaultVideoIndex = static_cast<int>(i);
            }
        }
    }
    if (defaultVideoIndex >= 0) {
        result.videoStreamIndex = defaultVideoIndex;
    }
    return result;
}

struct OutputStreamParams {
    AVCodecParameters* codecpar = nullptr;
    AVRational timeBase{};
    AVRational avgFrameRate{};
    AVRational rFrameRate{};
    AVRational sampleAspectRatio{};
    int disposition = 0;
};

struct OutputTemplate {
    OutputStreamParams video;
    std::vector<OutputStreamParams> audio;
    int64_t baseVideoPts = 0;
    AVRational baseVideoTimeBase{};

    ~OutputTemplate() {
        if (video.codecpar) {
            avcodec_parameters_free(&video.codecpar);
        }
        for (OutputStreamParams& entry : audio) {
            if (entry.codecpar) {
                avcodec_parameters_free(&entry.codecpar);
            }
        }
    }

    OutputTemplate() = default;
    OutputTemplate(const OutputTemplate&) = delete;
    OutputTemplate& operator=(const OutputTemplate&) = delete;
};

bool copyStreamParams(const AVStream* src, OutputStreamParams& dst) noexcept {
    dst.codecpar = avcodec_parameters_alloc();
    if (!dst.codecpar) {
        return false;
    }
    if (avcodec_parameters_copy(dst.codecpar, src->codecpar) < 0) {
        avcodec_parameters_free(&dst.codecpar);
        return false;
    }
    dst.codecpar->codec_tag = 0;
    dst.timeBase = src->time_base;
    dst.avgFrameRate = src->avg_frame_rate;
    dst.rFrameRate = src->r_frame_rate;
    dst.sampleAspectRatio = src->sample_aspect_ratio;
    dst.disposition = src->disposition;
    return true;
}

int32_t probeFirstSegment(
    const char* firstSegmentPath,
    OutputTemplate& outTemplate,
    char* errorBuf,
    int32_t errorBufSize) {
    AVFormatContext* rawFmt = nullptr;
    const int openErr = avformat_open_input(&rawFmt, firstSegmentPath, nullptr, nullptr);
    if (openErr < 0 || !rawFmt) {
        rewind_media::writeAvError(errorBuf, errorBufSize, "Failed to open first segment", openErr);
        return isIoError(openErr) ? REWIND_MEDIA_ERR_IO : REWIND_MEDIA_ERR_FORMAT;
    }
    AvFormatInputPtr fmt(rawFmt);

    const int infoErr = avformat_find_stream_info(fmt.get(), nullptr);
    if (infoErr < 0) {
        rewind_media::writeAvError(errorBuf, errorBufSize, "Failed to inspect first segment streams", infoErr);
        return isIoError(infoErr) ? REWIND_MEDIA_ERR_IO : REWIND_MEDIA_ERR_FORMAT;
    }

    const DiscoveredStreams streams = discoverStreams(fmt.get());
    if (streams.videoStreamIndex < 0) {
        rewind_media::writeError(errorBuf, errorBufSize, "First segment has no video stream.");
        return REWIND_MEDIA_ERR_FORMAT;
    }

    const AVStream* inVideo = fmt->streams[streams.videoStreamIndex];
    if (!isValidTimeBase(inVideo->time_base)) {
        rewind_media::writeError(errorBuf, errorBufSize, "First segment video stream has invalid time base.");
        return REWIND_MEDIA_ERR_FORMAT;
    }
    if (inVideo->codecpar->width <= 0 || inVideo->codecpar->height <= 0) {
        rewind_media::writeError(errorBuf, errorBufSize, "First segment video stream has invalid dimensions.");
        return REWIND_MEDIA_ERR_FORMAT;
    }

    if (!copyStreamParams(inVideo, outTemplate.video)) {
        rewind_media::writeError(errorBuf, errorBufSize, "Failed to copy video stream parameters.");
        return REWIND_MEDIA_ERR_INTERNAL;
    }
    outTemplate.baseVideoTimeBase = inVideo->time_base;

    outTemplate.audio.reserve(streams.audioStreamIndices.size());
    for (int audioIdx : streams.audioStreamIndices) {
        const AVStream* inAudio = fmt->streams[audioIdx];
        if (!isValidTimeBase(inAudio->time_base)) {
            rewind_media::writeError(errorBuf, errorBufSize, "First segment audio stream has invalid time base.");
            return REWIND_MEDIA_ERR_FORMAT;
        }
        OutputStreamParams audioParams;
        if (!copyStreamParams(inAudio, audioParams)) {
            rewind_media::writeError(errorBuf, errorBufSize, "Failed to copy audio stream parameters.");
            return REWIND_MEDIA_ERR_INTERNAL;
        }
        outTemplate.audio.push_back(audioParams);
    }

    AvPacketPtr pkt(av_packet_alloc());
    if (!pkt) {
        rewind_media::writeError(errorBuf, errorBufSize, "Could not allocate packet.");
        return REWIND_MEDIA_ERR_INTERNAL;
    }

    bool foundBaseVideoPts = false;
    while (true) {
        const int readErr = av_read_frame(fmt.get(), pkt.get());
        if (readErr == AVERROR_EOF) {
            if (fmt->pb && fmt->pb->error < 0 && fmt->pb->error != AVERROR_EOF) {
                rewind_media::writeAvError(errorBuf, errorBufSize, "I/O error while reading first segment", fmt->pb->error);
                return REWIND_MEDIA_ERR_IO;
            }
            break;
        }
        if (readErr < 0) {
            if (isIoError(readErr)) {
                rewind_media::writeAvError(errorBuf, errorBufSize, "I/O error while reading first segment", readErr);
                return REWIND_MEDIA_ERR_IO;
            }
            break;
        }
        if (pkt->stream_index == streams.videoStreamIndex) {
            const int64_t ts = pkt->pts != AV_NOPTS_VALUE ? pkt->pts : pkt->dts;
            if (ts != AV_NOPTS_VALUE) {
                outTemplate.baseVideoPts = ts;
                foundBaseVideoPts = true;
                av_packet_unref(pkt.get());
                break;
            }
        }
        av_packet_unref(pkt.get());
    }

    if (!foundBaseVideoPts) {
        rewind_media::writeError(errorBuf, errorBufSize, "First segment contains no timestamped video frames.");
        return REWIND_MEDIA_ERR_NO_FRAMES;
    }

    return REWIND_MEDIA_OK;
}

struct StreamState {
    bool hasLastDts = false;
    int64_t lastDts = 0;
    bool reachedEnd = false;
};

struct RemuxAttemptResult {
    int32_t status = REWIND_MEDIA_OK;
    bool moovSizeTooSmall = false;
    uint64_t videoFramesWritten = 0;
    double maxWrittenVideoEndSeconds = 0.0;
};

bool hasPbIoError(const AVFormatContext* ctx) noexcept {
    return ctx && ctx->pb && ctx->pb->error < 0 && ctx->pb->error != AVERROR_EOF;
}

bool isLikelyMoovOverflow(int avErr, const AVFormatContext* outCtx) noexcept {
    if (avErr >= 0 || hasPbIoError(outCtx)) {
        return false;
    }
    // FFmpeg movenc reports reserved_moov_size overflow from mov_write_trailer as
    // AVERROR(EINVAL) (or -1 / AVERROR_BUFFER_TOO_SMALL in older revisions) with pb->error == 0.
    return avErr == AVERROR(EINVAL) ||
           avErr == AVERROR_BUFFER_TOO_SMALL ||
           avErr == AVERROR(ERANGE) ||
           avErr == -1;
}

RemuxAttemptResult executeRemuxAttempt(
    const char* const* segmentPaths,
    int32_t segmentCount,
    const char* destinationPath,
    double targetDurationSeconds,
    const char* commentUtf8,
    const char* const* audioTrackNames,
    int32_t audioTrackCount,
    int64_t reserveMoovBytes,
    const OutputTemplate& tmpl,
    char* errorBuf,
    int32_t errorBufSize) {
    RemuxAttemptResult outcome;

    AVFormatContext* rawOut = nullptr;
    const int allocErr = avformat_alloc_output_context2(&rawOut, nullptr, "mp4", destinationPath);
    if (allocErr < 0 || !rawOut || !rawOut->oformat) {
        rewind_media::writeAvError(errorBuf, errorBufSize, "Failed to allocate MP4 output context", allocErr);
        outcome.status = REWIND_MEDIA_ERR_INTERNAL;
        return outcome;
    }
    AvFormatOutputPtr outFmt(rawOut);

    if (commentUtf8 && commentUtf8[0] != '\0') {
        av_dict_set(&outFmt->metadata, "comment", commentUtf8, 0);
    }

    auto createOutStream = [&](const OutputStreamParams& params) -> AVStream* {
        AVStream* stream = avformat_new_stream(outFmt.get(), nullptr);
        if (!stream) {
            return nullptr;
        }
        if (avcodec_parameters_copy(stream->codecpar, params.codecpar) < 0) {
            return nullptr;
        }
        stream->codecpar->codec_tag = 0;
        stream->time_base = params.timeBase;
        stream->avg_frame_rate = params.avgFrameRate;
        stream->r_frame_rate = params.rFrameRate;
        stream->sample_aspect_ratio = params.sampleAspectRatio;
        stream->disposition = params.disposition;
        return stream;
    };

    if (!createOutStream(tmpl.video)) {
        rewind_media::writeError(errorBuf, errorBufSize, "Failed to create output video stream.");
        outcome.status = REWIND_MEDIA_ERR_INTERNAL;
        return outcome;
    }

    for (size_t i = 0; i < tmpl.audio.size(); ++i) {
        AVStream* outAudio = createOutStream(tmpl.audio[i]);
        if (!outAudio) {
            rewind_media::writeError(errorBuf, errorBufSize, "Failed to create output audio stream.");
            outcome.status = REWIND_MEDIA_ERR_INTERNAL;
            return outcome;
        }
        if (audioTrackNames && static_cast<int32_t>(i) < audioTrackCount) {
            const char* name = audioTrackNames[i];
            if (name && name[0] != '\0') {
                av_dict_set(&outAudio->metadata, "handler_name", name, 0);
                av_dict_set(&outAudio->metadata, "title", name, 0);
            }
        }
    }

    if (!(outFmt->oformat->flags & AVFMT_NOFILE)) {
        const int openOutErr = avio_open(&outFmt->pb, destinationPath, AVIO_FLAG_WRITE);
        if (openOutErr < 0) {
            rewind_media::writeAvError(errorBuf, errorBufSize, "Failed to open destination MP4", openOutErr);
            outcome.status = REWIND_MEDIA_ERR_IO;
            return outcome;
        }
    }

    AVDictionary* rawOpts = nullptr;
    if (reserveMoovBytes > 0) {
        av_dict_set_int(&rawOpts, "moov_size", reserveMoovBytes, 0);
    } else {
        av_dict_set(&rawOpts, "movflags", "+faststart", 0);
    }
    AvDictionaryPtr opts(rawOpts);
    AVDictionary* optsPass = opts.release();
    const int headerErr = avformat_write_header(outFmt.get(), &optsPass);
    opts.reset(optsPass);
    if (headerErr < 0) {
        if (reserveMoovBytes > 0 && isLikelyMoovOverflow(headerErr, outFmt.get())) {
            outcome.moovSizeTooSmall = true;
        }
        rewind_media::writeAvError(errorBuf, errorBufSize, "Failed to write MP4 header", headerErr);
        outcome.status = hasPbIoError(outFmt.get()) || isIoError(headerErr) ? REWIND_MEDIA_ERR_IO : REWIND_MEDIA_ERR_FORMAT;
        outFmt.reset();
        removeFileQuietlyUtf8(destinationPath);
        return outcome;
    }

    AvPacketPtr pkt(av_packet_alloc());
    if (!pkt) {
        rewind_media::writeError(errorBuf, errorBufSize, "Could not allocate packet.");
        outcome.status = REWIND_MEDIA_ERR_INTERNAL;
        outFmt.reset();
        removeFileQuietlyUtf8(destinationPath);
        return outcome;
    }

    const size_t totalOutStreams = 1 + tmpl.audio.size();
    std::vector<StreamState> streamStates(totalOutStreams);

    auto allStreamsReachedEnd = [&]() noexcept -> bool {
        for (const StreamState& state : streamStates) {
            if (!state.reachedEnd) {
                return false;
            }
        }
        return true;
    };

    for (int32_t segIndex = 0; segIndex < segmentCount; ++segIndex) {
        if (allStreamsReachedEnd()) {
            break;
        }
        const bool isLastSegment = (segIndex == segmentCount - 1);
        const char* segPath = segmentPaths[segIndex];

        AVFormatContext* rawIn = nullptr;
        const int openInErr = avformat_open_input(&rawIn, segPath, nullptr, nullptr);
        if (openInErr < 0 || !rawIn) {
            if (isLastSegment && outcome.videoFramesWritten > 0 && !isIoError(openInErr)) {
                break;
            }
            rewind_media::writeAvError(errorBuf, errorBufSize, "Failed to open input segment", openInErr);
            outcome.status = isIoError(openInErr) ? REWIND_MEDIA_ERR_IO : REWIND_MEDIA_ERR_FORMAT;
            outFmt.reset();
            removeFileQuietlyUtf8(destinationPath);
            return outcome;
        }
        AvFormatInputPtr inFmt(rawIn);

        const int infoErr = avformat_find_stream_info(inFmt.get(), nullptr);
        if (infoErr < 0) {
            if (isLastSegment && outcome.videoFramesWritten > 0 && !isIoError(infoErr) && !hasPbIoError(inFmt.get())) {
                break;
            }
            rewind_media::writeAvError(errorBuf, errorBufSize, "Failed to inspect input segment streams", infoErr);
            outcome.status = isIoError(infoErr) || hasPbIoError(inFmt.get()) ? REWIND_MEDIA_ERR_IO : REWIND_MEDIA_ERR_FORMAT;
            outFmt.reset();
            removeFileQuietlyUtf8(destinationPath);
            return outcome;
        }

        const DiscoveredStreams discovered = discoverStreams(inFmt.get());
        if (discovered.videoStreamIndex < 0) {
            if (isLastSegment && outcome.videoFramesWritten > 0) {
                break;
            }
            rewind_media::writeError(errorBuf, errorBufSize, "Input segment has no video stream.");
            outcome.status = REWIND_MEDIA_ERR_FORMAT;
            outFmt.reset();
            removeFileQuietlyUtf8(destinationPath);
            return outcome;
        }

        std::vector<int> inToOutMap(inFmt->nb_streams, -1);
        std::vector<int64_t> originByInStream(inFmt->nb_streams, 0);

        auto configureMapping = [&](int inIdx, int outIdx) -> bool {
            if (inIdx < 0 || static_cast<unsigned int>(inIdx) >= inFmt->nb_streams) {
                return false;
            }
            const AVStream* inStream = inFmt->streams[inIdx];
            if (!inStream || !isValidTimeBase(inStream->time_base)) {
                return false;
            }
            inToOutMap[static_cast<size_t>(inIdx)] = outIdx;
            originByInStream[static_cast<size_t>(inIdx)] = av_rescale_q(
                tmpl.baseVideoPts, tmpl.baseVideoTimeBase, inStream->time_base);
            return true;
        };

        if (!configureMapping(discovered.videoStreamIndex, 0)) {
            if (isLastSegment && outcome.videoFramesWritten > 0) {
                break;
            }
            rewind_media::writeError(errorBuf, errorBufSize, "Input segment video stream has invalid time base.");
            outcome.status = REWIND_MEDIA_ERR_FORMAT;
            outFmt.reset();
            removeFileQuietlyUtf8(destinationPath);
            return outcome;
        }

        const size_t mappedAudioCount = (std::min)(tmpl.audio.size(), discovered.audioStreamIndices.size());
        for (size_t a = 0; a < mappedAudioCount; ++a) {
            configureMapping(discovered.audioStreamIndices[a], static_cast<int>(1 + a));
        }

        while (true) {
            if (allStreamsReachedEnd()) {
                break;
            }
            const int readErr = av_read_frame(inFmt.get(), pkt.get());
            if (readErr == AVERROR_EOF) {
                if (hasPbIoError(inFmt.get())) {
                    rewind_media::writeAvError(errorBuf, errorBufSize, "I/O error while reading segment", inFmt->pb->error);
                    outcome.status = REWIND_MEDIA_ERR_IO;
                    outFmt.reset();
                    removeFileQuietlyUtf8(destinationPath);
                    return outcome;
                }
                break;
            }
            if (readErr < 0) {
                if (hasPbIoError(inFmt.get())) {
                    rewind_media::writeAvError(errorBuf, errorBufSize, "I/O error while reading segment", inFmt->pb->error);
                    outcome.status = REWIND_MEDIA_ERR_IO;
                    outFmt.reset();
                    removeFileQuietlyUtf8(destinationPath);
                    return outcome;
                }
                if (isLastSegment && outcome.videoFramesWritten > 0 && !isIoError(readErr)) {
                    break;
                }
                rewind_media::writeAvError(errorBuf, errorBufSize, "Failed to read packet from segment", readErr);
                outcome.status = isIoError(readErr) ? REWIND_MEDIA_ERR_IO : REWIND_MEDIA_ERR_FORMAT;
                outFmt.reset();
                removeFileQuietlyUtf8(destinationPath);
                return outcome;
            }

            const int inIdx = pkt->stream_index;
            if (inIdx < 0 || static_cast<unsigned int>(inIdx) >= inToOutMap.size()) {
                av_packet_unref(pkt.get());
                continue;
            }
            const int outIdx = inToOutMap[static_cast<size_t>(inIdx)];
            if (outIdx < 0 || static_cast<size_t>(outIdx) >= streamStates.size()) {
                av_packet_unref(pkt.get());
                continue;
            }

            if ((pkt->flags & AV_PKT_FLAG_CORRUPT) != 0) {
                av_packet_unref(pkt.get());
                if (isLastSegment && outcome.videoFramesWritten > 0) {
                    break;
                }
                rewind_media::writeError(errorBuf, errorBufSize, "Input segment contains a corrupt packet.");
                outcome.status = REWIND_MEDIA_ERR_FORMAT;
                outFmt.reset();
                removeFileQuietlyUtf8(destinationPath);
                return outcome;
            }

            StreamState& state = streamStates[static_cast<size_t>(outIdx)];
            if (state.reachedEnd) {
                av_packet_unref(pkt.get());
                continue;
            }

            const int64_t rawPts = pkt->pts != AV_NOPTS_VALUE ? pkt->pts : pkt->dts;
            const int64_t rawDts = pkt->dts != AV_NOPTS_VALUE ? pkt->dts : pkt->pts;
            if (rawPts == AV_NOPTS_VALUE || rawDts == AV_NOPTS_VALUE) {
                av_packet_unref(pkt.get());
                continue;
            }

            const int64_t origin = originByInStream[static_cast<size_t>(inIdx)];
            int64_t normPtsIn = 0;
            int64_t normDtsIn = 0;
            if (!safeSubtractInt64(rawPts, origin, normPtsIn) ||
                !safeSubtractInt64(rawDts, origin, normDtsIn)) {
                av_packet_unref(pkt.get());
                if (isLastSegment && outcome.videoFramesWritten > 0) {
                    break;
                }
                rewind_media::writeError(errorBuf, errorBufSize, "Segment packet timestamp overflow.");
                outcome.status = REWIND_MEDIA_ERR_FORMAT;
                outFmt.reset();
                removeFileQuietlyUtf8(destinationPath);
                return outcome;
            }

            // Drop pre-roll packets whose normalized PTS precedes session origin.
            if (normPtsIn < 0) {
                av_packet_unref(pkt.get());
                continue;
            }

            const AVRational inTb = inFmt->streams[inIdx]->time_base;
            const AVRational outTb = outFmt->streams[outIdx]->time_base;
            const double inTbSec = av_q2d(inTb);

            // In decode order DTS is monotonic and PTS >= DTS, so once DTS reaches the target
            // duration no later packet in this stream can fall inside [0, target_duration_seconds).
            const double normDtsSec = static_cast<double>(normDtsIn) * inTbSec;
            if (normDtsSec >= targetDurationSeconds - kDurationEpsilonSeconds) {
                state.reachedEnd = true;
                av_packet_unref(pkt.get());
                continue;
            }
            const double normPtsSec = static_cast<double>(normPtsIn) * inTbSec;
            if (normPtsSec >= targetDurationSeconds - kDurationEpsilonSeconds) {
                av_packet_unref(pkt.get());
                continue;
            }

            int64_t outPts = av_rescale_q(normPtsIn, inTb, outTb);
            int64_t outDts = av_rescale_q(normDtsIn, inTb, outTb);
            int64_t outDur = pkt->duration > 0 ? av_rescale_q(pkt->duration, inTb, outTb) : 0;
            if (outDur < 0) {
                outDur = 0;
            }

            // Enforce strictly monotonic DTS across segment boundaries and timebase rounding.
            if (state.hasLastDts && outDts <= state.lastDts) {
                outDts = state.lastDts + 1;
            }
            if (outPts < outDts) {
                outPts = outDts;
            }
            state.hasLastDts = true;
            state.lastDts = outDts;

            const double pktEndSec =
                normPtsSec + (pkt->duration > 0 ? static_cast<double>(pkt->duration) * inTbSec : 0.0);

            pkt->pts = outPts;
            pkt->dts = outDts;
            pkt->duration = outDur;
            pkt->pos = -1;
            pkt->stream_index = outIdx;

            const int writeErr = av_interleaved_write_frame(outFmt.get(), pkt.get());
            av_packet_unref(pkt.get());
            if (writeErr < 0) {
                rewind_media::writeAvError(errorBuf, errorBufSize, "Failed to write packet to destination MP4", writeErr);
                outcome.status = (hasPbIoError(outFmt.get()) || isIoError(writeErr))
                    ? REWIND_MEDIA_ERR_IO
                    : REWIND_MEDIA_ERR_FORMAT;
                outFmt.reset();
                removeFileQuietlyUtf8(destinationPath);
                return outcome;
            }

            if (outIdx == 0) {
                ++outcome.videoFramesWritten;
                if (std::isfinite(pktEndSec) && pktEndSec > outcome.maxWrittenVideoEndSeconds) {
                    outcome.maxWrittenVideoEndSeconds = pktEndSec;
                }
            }
        }
    }

    if (outcome.videoFramesWritten == 0) {
        rewind_media::writeError(errorBuf, errorBufSize, "No video frames were written to destination MP4.");
        outcome.status = REWIND_MEDIA_ERR_NO_FRAMES;
        outFmt.reset();
        removeFileQuietlyUtf8(destinationPath);
        return outcome;
    }

    const int trailerErr = av_write_trailer(outFmt.get());
    if (trailerErr < 0) {
        if (reserveMoovBytes > 0 && isLikelyMoovOverflow(trailerErr, outFmt.get())) {
            outcome.moovSizeTooSmall = true;
        }
        rewind_media::writeAvError(errorBuf, errorBufSize, "Failed to finalize destination MP4", trailerErr);
        outcome.status = (hasPbIoError(outFmt.get()) || isIoError(trailerErr))
            ? REWIND_MEDIA_ERR_IO
            : REWIND_MEDIA_ERR_FORMAT;
        outFmt.reset();
        removeFileQuietlyUtf8(destinationPath);
        return outcome;
    }

    if (outFmt->pb && !(outFmt->oformat->flags & AVFMT_NOFILE)) {
        const int closeErr = avio_closep(&outFmt->pb);
        if (closeErr < 0) {
            rewind_media::writeAvError(errorBuf, errorBufSize, "Failed to close destination MP4", closeErr);
            outcome.status = REWIND_MEDIA_ERR_IO;
            outFmt.reset();
            removeFileQuietlyUtf8(destinationPath);
            return outcome;
        }
    }

    return outcome;
}

int32_t verifyOutputMp4(
    const char* destinationPath,
    uint64_t videoFramesWritten,
    double fallbackDurationSeconds,
    RewindRemuxResult& outResult,
    char* errorBuf,
    int32_t errorBufSize) {
    int64_t outputBytes = 0;
    if (!getFileSizeUtf8(destinationPath, outputBytes) || outputBytes <= 0) {
        rewind_media::writeError(errorBuf, errorBufSize, "Destination MP4 file is missing or empty after remux.");
        return REWIND_MEDIA_ERR_IO;
    }

    AVFormatContext* rawVerify = nullptr;
    const int openErr = avformat_open_input(&rawVerify, destinationPath, nullptr, nullptr);
    if (openErr < 0 || !rawVerify) {
        rewind_media::writeAvError(errorBuf, errorBufSize, "Failed to reopen destination MP4 for verification", openErr);
        return isIoError(openErr) ? REWIND_MEDIA_ERR_IO : REWIND_MEDIA_ERR_FORMAT;
    }
    AvFormatInputPtr verifyFmt(rawVerify);

    const int infoErr = avformat_find_stream_info(verifyFmt.get(), nullptr);
    if (infoErr < 0) {
        rewind_media::writeAvError(errorBuf, errorBufSize, "Failed to verify destination MP4 streams", infoErr);
        return isIoError(infoErr) ? REWIND_MEDIA_ERR_IO : REWIND_MEDIA_ERR_FORMAT;
    }

    const DiscoveredStreams streams = discoverStreams(verifyFmt.get());
    if (streams.videoStreamIndex < 0) {
        rewind_media::writeError(errorBuf, errorBufSize, "Verified destination MP4 has no video stream.");
        return REWIND_MEDIA_ERR_FORMAT;
    }

    const AVStream* videoStream = verifyFmt->streams[streams.videoStreamIndex];
    const int32_t width = videoStream->codecpar->width;
    const int32_t height = videoStream->codecpar->height;
    if (width <= 0 || height <= 0) {
        rewind_media::writeError(errorBuf, errorBufSize, "Verified destination MP4 has invalid video dimensions.");
        return REWIND_MEDIA_ERR_FORMAT;
    }

    double durationSeconds = 0.0;
    if (verifyFmt->duration != AV_NOPTS_VALUE && verifyFmt->duration > 0) {
        durationSeconds = static_cast<double>(verifyFmt->duration) / static_cast<double>(AV_TIME_BASE);
    }
    if ((!std::isfinite(durationSeconds) || durationSeconds <= 0.0) &&
        videoStream->duration != AV_NOPTS_VALUE && videoStream->duration > 0 && isValidTimeBase(videoStream->time_base)) {
        durationSeconds = static_cast<double>(videoStream->duration) * av_q2d(videoStream->time_base);
    }
    if (!std::isfinite(durationSeconds) || durationSeconds <= 0.0) {
        for (int audioIdx : streams.audioStreamIndices) {
            const AVStream* audioStream = verifyFmt->streams[audioIdx];
            if (audioStream->duration != AV_NOPTS_VALUE && audioStream->duration > 0 && isValidTimeBase(audioStream->time_base)) {
                const double candidate = static_cast<double>(audioStream->duration) * av_q2d(audioStream->time_base);
                if (std::isfinite(candidate) && candidate > durationSeconds) {
                    durationSeconds = candidate;
                }
            }
        }
    }
    if ((!std::isfinite(durationSeconds) || durationSeconds <= 0.0) &&
        std::isfinite(fallbackDurationSeconds) && fallbackDurationSeconds > 0.0) {
        durationSeconds = fallbackDurationSeconds;
    }
    if (!std::isfinite(durationSeconds) || durationSeconds <= 0.0) {
        rewind_media::writeError(errorBuf, errorBufSize, "Verified destination MP4 duration is unavailable.");
        return REWIND_MEDIA_ERR_FORMAT;
    }

    double avgFps = 0.0;
    if (!tryParseRationalFps(videoStream->avg_frame_rate, avgFps)) {
        if (!tryParseRationalFps(videoStream->r_frame_rate, avgFps)) {
            if (videoFramesWritten > 0 && durationSeconds > 0.0) {
                const double computed = static_cast<double>(videoFramesWritten) / durationSeconds;
                if (std::isfinite(computed) && computed > 0.0) {
                    avgFps = computed;
                }
            }
        }
    }

    outResult.duration_seconds = durationSeconds;
    outResult.width = width;
    outResult.height = height;
    outResult.avg_fps = avgFps;
    outResult.audio_stream_count = static_cast<int32_t>(streams.audioStreamIndices.size());
    outResult.output_bytes = outputBytes;
    return REWIND_MEDIA_OK;
}

} // namespace

extern "C" {

REWIND_MEDIA_API int32_t rewind_remux_segments(
    const char* const* segment_paths_utf8,
    int32_t segment_count,
    const char* destination_mp4_utf8,
    double target_duration_seconds,
    const char* comment_utf8,
    const char* const* audio_track_names_utf8,
    int32_t audio_track_count,
    int64_t reserve_moov_bytes,
    RewindRemuxResult* out_result,
    char* error_buf,
    int32_t error_buf_size) {
    if (out_result) {
        *out_result = {};
    }
    rewind_media::writeError(error_buf, error_buf_size, "");

    // Ensure one-time libav log initialization even when remux is the first exported call.
    (void)rewind_media_version();

    if (!out_result) {
        rewind_media::writeError(error_buf, error_buf_size, "Output result pointer is required.");
        return REWIND_MEDIA_ERR_INVALID_ARG;
    }
    if (!segment_paths_utf8 || segment_count <= 0) {
        rewind_media::writeError(error_buf, error_buf_size, "At least one input segment path is required.");
        return REWIND_MEDIA_ERR_INVALID_ARG;
    }
    if (!destination_mp4_utf8 || destination_mp4_utf8[0] == '\0') {
        rewind_media::writeError(error_buf, error_buf_size, "Destination MP4 path is required.");
        return REWIND_MEDIA_ERR_INVALID_ARG;
    }
    if (!std::isfinite(target_duration_seconds) || target_duration_seconds <= 0.0) {
        rewind_media::writeError(error_buf, error_buf_size, "Target duration must be finite and positive.");
        return REWIND_MEDIA_ERR_INVALID_ARG;
    }
    if (audio_track_count < 0 || (audio_track_count > 0 && !audio_track_names_utf8)) {
        rewind_media::writeError(error_buf, error_buf_size, "Audio track names array is invalid.");
        return REWIND_MEDIA_ERR_INVALID_ARG;
    }
    if (reserve_moov_bytes < 0) {
        rewind_media::writeError(error_buf, error_buf_size, "Reserved moov size cannot be negative.");
        return REWIND_MEDIA_ERR_INVALID_ARG;
    }

    int64_t totalInputBytes = 0;
    for (int32_t i = 0; i < segment_count; ++i) {
        const char* path = segment_paths_utf8[i];
        if (!path || path[0] == '\0') {
            rewind_media::writeError(error_buf, error_buf_size, "Input segment path cannot be empty.");
            return REWIND_MEDIA_ERR_INVALID_ARG;
        }
        int64_t fileSize = 0;
        if (!getFileSizeUtf8(path, fileSize)) {
            rewind_media::writeError(error_buf, error_buf_size, "Input segment file is missing or inaccessible.");
            return REWIND_MEDIA_ERR_IO;
        }
        if (fileSize > (std::numeric_limits<int64_t>::max)() - totalInputBytes) {
            rewind_media::writeError(error_buf, error_buf_size, "Total input segment size overflows int64.");
            return REWIND_MEDIA_ERR_INVALID_ARG;
        }
        totalInputBytes += fileSize;
    }

    try {
        OutputTemplate tmpl;
        const int32_t probeStatus = probeFirstSegment(segment_paths_utf8[0], tmpl, error_buf, error_buf_size);
        if (probeStatus != REWIND_MEDIA_OK) {
            return probeStatus;
        }

        int32_t headerReserved = 0;
        RemuxAttemptResult attempt;
        if (reserve_moov_bytes > 0) {
            headerReserved = 1;
            attempt = executeRemuxAttempt(
                segment_paths_utf8,
                segment_count,
                destination_mp4_utf8,
                target_duration_seconds,
                comment_utf8,
                audio_track_names_utf8,
                audio_track_count,
                reserve_moov_bytes,
                tmpl,
                error_buf,
                error_buf_size);
            if (attempt.status != REWIND_MEDIA_OK && attempt.moovSizeTooSmall) {
                removeFileQuietlyUtf8(destination_mp4_utf8);
                rewind_media::writeError(error_buf, error_buf_size, "");
                headerReserved = 0;
                attempt = executeRemuxAttempt(
                    segment_paths_utf8,
                    segment_count,
                    destination_mp4_utf8,
                    target_duration_seconds,
                    comment_utf8,
                    audio_track_names_utf8,
                    audio_track_count,
                    0,
                    tmpl,
                    error_buf,
                    error_buf_size);
            }
        } else {
            attempt = executeRemuxAttempt(
                segment_paths_utf8,
                segment_count,
                destination_mp4_utf8,
                target_duration_seconds,
                comment_utf8,
                audio_track_names_utf8,
                audio_track_count,
                0,
                tmpl,
                error_buf,
                error_buf_size);
        }

        if (attempt.status != REWIND_MEDIA_OK) {
            return attempt.status;
        }

        RewindRemuxResult verified{};
        verified.input_bytes = totalInputBytes;
        verified.header_reserved = headerReserved;
        const int32_t verifyStatus = verifyOutputMp4(
            destination_mp4_utf8,
            attempt.videoFramesWritten,
            attempt.maxWrittenVideoEndSeconds,
            verified,
            error_buf,
            error_buf_size);
        if (verifyStatus != REWIND_MEDIA_OK) {
            removeFileQuietlyUtf8(destination_mp4_utf8);
            return verifyStatus;
        }

        *out_result = verified;
        rewind_media::writeError(error_buf, error_buf_size, "");
        return REWIND_MEDIA_OK;
    } catch (...) {
        removeFileQuietlyUtf8(destination_mp4_utf8);
        rewind_media::writeError(error_buf, error_buf_size, "Unexpected internal error during segment remux.");
        return REWIND_MEDIA_ERR_INTERNAL;
    }
}

} // extern "C"
