#include "MediaCoreCommon.h"

#include <cerrno>
#include <cmath>
#include <cstring>
#include <limits>

namespace {

constexpr double kDefaultProbeWindowSeconds = 0.5;
constexpr double kWindowEpsilonSeconds = 1e-6;
constexpr double kInitialKeyframeBackoffSeconds = 1.0;
constexpr double kMaxKeyframeSearchSeconds = 60.0;
constexpr int kMaxKeyframeSearchAttempts = 10;
constexpr int32_t kMaxOpenGopLeadingFrames = 16;
constexpr int kStrictErrorRecognition =
    AV_EF_CRCCHECK | AV_EF_BITSTREAM | AV_EF_BUFFER | AV_EF_EXPLODE;
// Open-GOP H.264 recovery points can emit benign post-seek "mmco: unref short failure"
// warnings for previous-GOP DPB entries; keep CRC/bitstream/buffer checks enabled so
// corrupt frames still fail via AV_FRAME_FLAG_CORRUPT / decode_error_flags.
constexpr int kPostSeekH264ErrorRecognition =
    AV_EF_CRCCHECK | AV_EF_BITSTREAM | AV_EF_BUFFER;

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
           avErr == AVERROR(ENODEV);
}

double resolveFallbackFrameDuration(const AVStream* stream) noexcept {
    if (!stream) return 0.0;
    const auto computeFromRate = [](AVRational rate) noexcept -> double {
        if (rate.num <= 0 || rate.den <= 0) return 0.0;
        const double fps = av_q2d(rate);
        if (!std::isfinite(fps) || fps <= 0.0) return 0.0;
        return (std::min)(1.0, 1.0 / fps);
    };
    const double fromReal = computeFromRate(stream->r_frame_rate);
    return fromReal > 0.0 ? fromReal : computeFromRate(stream->avg_frame_rate);
}

bool isMpegTsFormat(const AVFormatContext* formatCtx) noexcept {
    return formatCtx && formatCtx->iformat && formatCtx->iformat->name &&
           std::strstr(formatCtx->iformat->name, "mpegts") != nullptr;
}

double packetTimeSeconds(const AVPacket* packet, double timeBase, bool preferPts) noexcept {
    if (!packet || timeBase <= 0.0) {
        return std::numeric_limits<double>::quiet_NaN();
    }
    const int64_t ts = preferPts
        ? (packet->pts != AV_NOPTS_VALUE ? packet->pts : packet->dts)
        : (packet->dts != AV_NOPTS_VALUE ? packet->dts : packet->pts);
    return ts != AV_NOPTS_VALUE
        ? static_cast<double>(ts) * timeBase
        : std::numeric_limits<double>::quiet_NaN();
}

bool readNextVideoPacket(
    AVFormatContext* formatCtx,
    int videoStreamIndex,
    AVPacket* packet,
    char* errorBuf,
    int32_t errorBufSize,
    int32_t& outStatus) noexcept {
    while (true) {
        const int readErr = av_read_frame(formatCtx, packet);
        if (readErr == AVERROR_EOF) {
            if (formatCtx->pb && formatCtx->pb->error < 0 && formatCtx->pb->error != AVERROR_EOF) {
                const int ioErr = formatCtx->pb->error;
                rewind_media::writeAvError(errorBuf, errorBufSize, "I/O error while reading media file", ioErr);
                outStatus = isIoError(ioErr) ? REWIND_MEDIA_ERR_IO : REWIND_MEDIA_ERR_FORMAT;
                return false;
            }
            outStatus = REWIND_MEDIA_EOF;
            return false;
        }
        if (readErr < 0) {
            rewind_media::writeAvError(errorBuf, errorBufSize, "Error reading packet from media file", readErr);
            outStatus = isIoError(readErr) ? REWIND_MEDIA_ERR_IO : REWIND_MEDIA_ERR_FORMAT;
            return false;
        }
        if (packet->stream_index != videoStreamIndex) {
            av_packet_unref(packet);
            continue;
        }
        if (packet->data == nullptr && packet->size == 0) {
            av_packet_unref(packet);
            continue;
        }
        outStatus = REWIND_MEDIA_OK;
        return true;
    }
}

// MPEG-TS binary-searches by PCR/DTS rather than a keyframe index, so av_seek_frame often
// lands mid-GOP or slightly past a B-frame keyframe. Walk backward to the preceding sync
// packet before feeding the strict decoder.
int32_t seekVideoToReadableKeyframe(
    AVFormatContext* formatCtx,
    int videoStreamIndex,
    const AVStream* videoStream,
    double streamTimeBase,
    double originSeconds,
    double targetStartSeconds,
    AVPacket* packet,
    bool& outHasPrefetchedPacket,
    char* errorBuf,
    int32_t errorBufSize) noexcept {
    outHasPrefetchedPacket = false;

    const double targetUsDouble = targetStartSeconds * static_cast<double>(AV_TIME_BASE);
    if (!std::isfinite(targetUsDouble) ||
        targetUsDouble > static_cast<double>((std::numeric_limits<int64_t>::max)() / 2)) {
        rewind_media::writeError(errorBuf, errorBufSize, "No readable video frames in the requested segment.");
        return REWIND_MEDIA_ERR_NO_FRAMES;
    }
    const int64_t targetUs = static_cast<int64_t>(std::llround(targetUsDouble));
    const int seekStream = streamTimeBase > 0.0 ? videoStreamIndex : -1;
    const int64_t targetTs = streamTimeBase > 0.0
        ? av_rescale_q(targetUs, AVRational{1, AV_TIME_BASE}, videoStream->time_base)
        : targetUs;

    int avErr = av_seek_frame(formatCtx, seekStream, targetTs, AVSEEK_FLAG_BACKWARD);
    if (avErr < 0) {
        if (avErr == AVERROR_EOF) {
            rewind_media::writeError(errorBuf, errorBufSize, "No readable video frames in the requested segment.");
            return REWIND_MEDIA_ERR_NO_FRAMES;
        }
        rewind_media::writeAvError(errorBuf, errorBufSize, "Could not seek to target position", avErr);
        return isIoError(avErr) ? REWIND_MEDIA_ERR_IO : REWIND_MEDIA_ERR_FORMAT;
    }

    int32_t readStatus = REWIND_MEDIA_OK;
    if (!readNextVideoPacket(formatCtx, videoStreamIndex, packet, errorBuf, errorBufSize, readStatus)) {
        if (readStatus == REWIND_MEDIA_EOF) {
            rewind_media::writeError(errorBuf, errorBufSize, "No readable video frames in the requested segment.");
            return REWIND_MEDIA_ERR_NO_FRAMES;
        }
        return readStatus;
    }

    const bool initialIsKey = (packet->flags & AV_PKT_FLAG_KEY) != 0;
    const double initialPts = packetTimeSeconds(packet, streamTimeBase, /*preferPts=*/true);
    const double initialDts = packetTimeSeconds(packet, streamTimeBase, /*preferPts=*/false);
    const int64_t initialPos = packet->pos;
    if (initialIsKey && (!std::isfinite(initialPts) || initialPts <= targetStartSeconds + kWindowEpsilonSeconds)) {
        outHasPrefetchedPacket = true;
        return REWIND_MEDIA_OK;
    }

    if (seekStream < 0 || streamTimeBase <= 0.0) {
        av_packet_unref(packet);
        avErr = av_seek_frame(formatCtx, seekStream, targetTs, AVSEEK_FLAG_BACKWARD);
        if (avErr < 0) {
            if (avErr == AVERROR_EOF) {
                rewind_media::writeError(errorBuf, errorBufSize, "No readable video frames in the requested segment.");
                return REWIND_MEDIA_ERR_NO_FRAMES;
            }
            rewind_media::writeAvError(errorBuf, errorBufSize, "Could not seek to target position", avErr);
            return isIoError(avErr) ? REWIND_MEDIA_ERR_IO : REWIND_MEDIA_ERR_FORMAT;
        }
        return REWIND_MEDIA_OK;
    }

    // Anchor backward search and the 60s backoff budget to the actual landing timestamp when
    // av_seek_frame stops before targetStartSeconds (for example, near EOF on far-past-EOF probes).
    double searchAnchorSeconds = targetStartSeconds;
    if (std::isfinite(initialDts) && initialDts < searchAnchorSeconds) {
        searchAnchorSeconds = initialDts;
    } else if (std::isfinite(initialPts) && initialPts < searchAnchorSeconds) {
        searchAnchorSeconds = initialPts;
    }

    bool hasBestKey = false;
    int64_t bestKeyPos = -1;
    int64_t bestKeySeekTs = AV_NOPTS_VALUE;
    bool hasEarliestKey = false;
    int64_t earliestKeyPos = -1;
    int64_t earliestKeySeekTs = AV_NOPTS_VALUE;

    // Scan forward from the already-read initial packet before stepping backward so we never
    // treat [initialPos .. pastDecodeStop] as scanned or miss a keyframe inside it.
    bool initialCompletedScan = false;
    while (true) {
        const int64_t pktPos = packet->pos;
        const double pktPts = packetTimeSeconds(packet, streamTimeBase, /*preferPts=*/true);
        const double pktDts = packetTimeSeconds(packet, streamTimeBase, /*preferPts=*/false);
        const bool isKey = (packet->flags & AV_PKT_FLAG_KEY) != 0;
        const int64_t keyTs = packet->dts != AV_NOPTS_VALUE ? packet->dts : packet->pts;

        if (isKey && (!std::isfinite(pktPts) || pktPts <= targetStartSeconds + kWindowEpsilonSeconds)) {
            hasBestKey = true;
            bestKeyPos = pktPos;
            bestKeySeekTs = keyTs;
        }

        const bool pastDecodeStop = std::isfinite(pktDts) && pktDts > targetStartSeconds + kWindowEpsilonSeconds;
        av_packet_unref(packet);
        if (pastDecodeStop) {
            initialCompletedScan = true;
            break;
        }
        if (!readNextVideoPacket(formatCtx, videoStreamIndex, packet, errorBuf, errorBufSize, readStatus)) {
            if (readStatus == REWIND_MEDIA_ERR_IO) {
                return REWIND_MEDIA_ERR_IO;
            }
            if (readStatus == REWIND_MEDIA_EOF) {
                initialCompletedScan = true;
            }
            break;
        }
    }

    const bool canByteSeek =
        formatCtx->pb &&
        (formatCtx->pb->seekable & AVIO_SEEKABLE_NORMAL) != 0 &&
        formatCtx->iformat &&
        (formatCtx->iformat->flags & AVFMT_NO_BYTE_SEEK) == 0;
    const bool isMpegTs = isMpegTsFormat(formatCtx);

    double earliestSeconds = originSeconds;
    if (videoStream->start_time != AV_NOPTS_VALUE) {
        const double vsStart = static_cast<double>(videoStream->start_time) * streamTimeBase;
        if (std::isfinite(vsStart)) {
            earliestSeconds = (std::min)(earliestSeconds, vsStart);
        }
    }

    double scanSeekSeconds = searchAnchorSeconds;
    double backoffSeconds = kInitialKeyframeBackoffSeconds;
    double totalBackoff = 0.0;
    int64_t prevFirstPos = (initialCompletedScan && initialPos >= 0) ? initialPos : -1;

    for (int attempt = 0; !hasBestKey && attempt < kMaxKeyframeSearchAttempts; ++attempt) {
        const bool isFinalStartAttempt =
            (scanSeekSeconds - backoffSeconds <= earliestSeconds + kWindowEpsilonSeconds) ||
            (totalBackoff + backoffSeconds >= kMaxKeyframeSearchSeconds);
        const double attemptSeconds = isFinalStartAttempt
            ? (std::max)(earliestSeconds, searchAnchorSeconds - kMaxKeyframeSearchSeconds)
            : (scanSeekSeconds - backoffSeconds);
        if (attempt > 0 && attemptSeconds >= scanSeekSeconds - kWindowEpsilonSeconds) {
            break;
        }

        const bool hitStreamStart = attemptSeconds <= earliestSeconds + kWindowEpsilonSeconds;
        totalBackoff = searchAnchorSeconds - attemptSeconds;
        scanSeekSeconds = attemptSeconds;
        backoffSeconds *= 2.0;

        int seekRet = -1;
        if (hitStreamStart && canByteSeek && isMpegTs) {
            seekRet = av_seek_frame(formatCtx, -1, 0, AVSEEK_FLAG_BYTE);
        } else if (hitStreamStart && videoStream->start_time != AV_NOPTS_VALUE) {
            seekRet = av_seek_frame(formatCtx, seekStream, videoStream->start_time, AVSEEK_FLAG_BACKWARD);
        } else {
            const double attemptUsDouble = attemptSeconds * static_cast<double>(AV_TIME_BASE);
            const int64_t attemptUs = static_cast<int64_t>(std::llround(attemptUsDouble));
            const int64_t attemptTs = av_rescale_q(attemptUs, AVRational{1, AV_TIME_BASE}, videoStream->time_base);
            seekRet = av_seek_frame(formatCtx, seekStream, attemptTs, AVSEEK_FLAG_BACKWARD);
        }
        if (seekRet < 0) {
            if (isIoError(seekRet)) {
                rewind_media::writeAvError(errorBuf, errorBufSize, "Could not seek to target position", seekRet);
                return REWIND_MEDIA_ERR_IO;
            }
            break;
        }

        bool firstInAttempt = true;
        bool movedEarlier = false;
        int64_t attemptFirstPos = -1;
        bool attemptHasBestKey = false;
        int64_t attemptBestKeyPos = -1;
        int64_t attemptBestKeySeekTs = AV_NOPTS_VALUE;
        bool attemptHasEarliestKey = false;
        int64_t attemptEarliestKeyPos = -1;
        int64_t attemptEarliestKeySeekTs = AV_NOPTS_VALUE;

        bool completedScan = false;
        while (true) {
            if (!readNextVideoPacket(formatCtx, videoStreamIndex, packet, errorBuf, errorBufSize, readStatus)) {
                if (readStatus == REWIND_MEDIA_ERR_IO) {
                    return REWIND_MEDIA_ERR_IO;
                }
                if (readStatus == REWIND_MEDIA_EOF) {
                    completedScan = true;
                }
                break;
            }

            const int64_t pktPos = packet->pos;
            const double pktPts = packetTimeSeconds(packet, streamTimeBase, /*preferPts=*/true);
            const double pktDts = packetTimeSeconds(packet, streamTimeBase, /*preferPts=*/false);
            const bool isKey = (packet->flags & AV_PKT_FLAG_KEY) != 0;
            const int64_t keyTs = packet->dts != AV_NOPTS_VALUE ? packet->dts : packet->pts;

            if (firstInAttempt) {
                firstInAttempt = false;
                attemptFirstPos = pktPos;
                if (prevFirstPos < 0 || (pktPos >= 0 && pktPos < prevFirstPos)) {
                    movedEarlier = true;
                }
            }

            // Record corrupt keyframes too: if the latest sync packet <= targetStart is corrupt,
            // decoding from it immediately reports the failure instead of hiding it via an older GOP.
            if (isKey) {
                if (!attemptHasEarliestKey) {
                    attemptHasEarliestKey = true;
                    attemptEarliestKeyPos = pktPos;
                    attemptEarliestKeySeekTs = keyTs;
                }
                if (!std::isfinite(pktPts) || pktPts <= targetStartSeconds + kWindowEpsilonSeconds) {
                    attemptHasBestKey = true;
                    attemptBestKeyPos = pktPos;
                    attemptBestKeySeekTs = keyTs;
                }
            }

            // Stop on DTS rather than PTS so B-frame/open-GOP reordering cannot skip a keyframe
            // whose PTS is <= targetStart while an earlier decode-order packet has PTS > targetStart.
            const bool pastDecodeStop = std::isfinite(pktDts) && pktDts > targetStartSeconds + kWindowEpsilonSeconds;
            const bool reachedPrevBoundary =
                movedEarlier && prevFirstPos >= 0 && pktPos >= 0 && pktPos >= prevFirstPos;
            av_packet_unref(packet);

            if (pastDecodeStop || reachedPrevBoundary) {
                completedScan = true;
                break;
            }
        }

        if (attemptHasBestKey) {
            hasBestKey = true;
            bestKeyPos = attemptBestKeyPos;
            bestKeySeekTs = attemptBestKeySeekTs;
            break;
        }
        if (hitStreamStart && attemptHasEarliestKey) {
            hasEarliestKey = true;
            earliestKeyPos = attemptEarliestKeyPos;
            earliestKeySeekTs = attemptEarliestKeySeekTs;
        }
        if (completedScan && attemptFirstPos >= 0 && (prevFirstPos < 0 || attemptFirstPos < prevFirstPos)) {
            prevFirstPos = attemptFirstPos;
        }
        if (hitStreamStart) {
            break;
        }
    }

    const bool useSelectedKey = hasBestKey || hasEarliestKey;
    const int64_t chosenPos = hasBestKey ? bestKeyPos : earliestKeyPos;
    const int64_t chosenSeekTs = hasBestKey ? bestKeySeekTs : earliestKeySeekTs;

    if (useSelectedKey && canByteSeek && chosenPos >= 0) {
        avErr = av_seek_frame(formatCtx, -1, chosenPos, AVSEEK_FLAG_BYTE);
        if (avErr >= 0) {
            if (readNextVideoPacket(formatCtx, videoStreamIndex, packet, errorBuf, errorBufSize, readStatus)) {
                const bool readbackIsKey = (packet->flags & AV_PKT_FLAG_KEY) != 0;
                const double readbackPts = packetTimeSeconds(packet, streamTimeBase, /*preferPts=*/true);
                const bool readbackPosMatches = packet->pos == chosenPos;
                const bool readbackWithinTarget =
                    !hasBestKey ||
                    !std::isfinite(readbackPts) ||
                    readbackPts <= targetStartSeconds + kWindowEpsilonSeconds;
                if (readbackIsKey && readbackPosMatches && readbackWithinTarget) {
                    outHasPrefetchedPacket = true;
                    return REWIND_MEDIA_OK;
                }
                av_packet_unref(packet);
            } else if (readStatus == REWIND_MEDIA_ERR_IO) {
                return REWIND_MEDIA_ERR_IO;
            }
        } else if (isIoError(avErr)) {
            rewind_media::writeAvError(errorBuf, errorBufSize, "Could not seek to target position", avErr);
            return REWIND_MEDIA_ERR_IO;
        }
    }

    const int64_t fallbackTs = (useSelectedKey && chosenSeekTs != AV_NOPTS_VALUE) ? chosenSeekTs : targetTs;
    avErr = av_seek_frame(formatCtx, seekStream, fallbackTs, AVSEEK_FLAG_BACKWARD);
    if (avErr < 0) {
        if (avErr == AVERROR_EOF) {
            rewind_media::writeError(errorBuf, errorBufSize, "No readable video frames in the requested segment.");
            return REWIND_MEDIA_ERR_NO_FRAMES;
        }
        rewind_media::writeAvError(errorBuf, errorBufSize, "Could not seek to target position", avErr);
        return isIoError(avErr) ? REWIND_MEDIA_ERR_IO : REWIND_MEDIA_ERR_FORMAT;
    }
    return REWIND_MEDIA_OK;
}

} // namespace

extern "C" {

REWIND_MEDIA_API int32_t rewind_media_probe_video(
    const char* file_utf8,
    double position_seconds,
    double window_seconds,
    RewindProbeResult* out_result,
    char* error_buf,
    int32_t error_buf_size) {
    if (out_result) {
        out_result->decoded_frames = 0;
        out_result->first_frame_seconds = 0.0;
    }

    // Ensure one-time libav log initialization even when probe is the first exported call.
    (void)rewind_media_version();

    if (!file_utf8 || file_utf8[0] == '\0') {
        rewind_media::writeError(error_buf, error_buf_size, "Input file path is required.");
        return REWIND_MEDIA_ERR_INVALID_ARG;
    }
    if (!std::isfinite(position_seconds) || !std::isfinite(window_seconds)) {
        rewind_media::writeError(error_buf, error_buf_size, "Probe position and window must be finite.");
        return REWIND_MEDIA_ERR_INVALID_ARG;
    }
    if (position_seconds < 0.0) {
        position_seconds = 0.0;
    }
    if (window_seconds <= 0.0) {
        window_seconds = kDefaultProbeWindowSeconds;
    }

    AVFormatContext* rawFormat = avformat_alloc_context();
    if (!rawFormat) {
        rewind_media::writeError(error_buf, error_buf_size, "Could not allocate AVFormatContext.");
        return REWIND_MEDIA_ERR_INTERNAL;
    }
    rawFormat->error_recognition = kStrictErrorRecognition;

    int avErr = avformat_open_input(&rawFormat, file_utf8, nullptr, nullptr);
    if (avErr < 0) {
        if (isIoError(avErr)) {
            rewind_media::writeAvError(error_buf, error_buf_size, "Could not open media file", avErr);
            return REWIND_MEDIA_ERR_IO;
        }
        rewind_media::writeAvError(error_buf, error_buf_size, "Could not open media container", avErr);
        return REWIND_MEDIA_ERR_FORMAT;
    }
    rewind_media::AvFormatInputPtr formatCtx(rawFormat);

    avErr = avformat_find_stream_info(formatCtx.get(), nullptr);
    if (avErr < 0) {
        rewind_media::writeAvError(error_buf, error_buf_size, "Could not read stream information", avErr);
        return isIoError(avErr) ? REWIND_MEDIA_ERR_IO : REWIND_MEDIA_ERR_FORMAT;
    }

    const AVCodec* decoder = nullptr;
    const int videoStreamIndex = av_find_best_stream(formatCtx.get(), AVMEDIA_TYPE_VIDEO, -1, -1, &decoder, 0);
    if (videoStreamIndex == AVERROR_STREAM_NOT_FOUND) {
        rewind_media::writeError(error_buf, error_buf_size, "No video stream found.");
        return REWIND_MEDIA_ERR_FORMAT;
    }
    if (videoStreamIndex == AVERROR_DECODER_NOT_FOUND || !decoder) {
        rewind_media::writeError(error_buf, error_buf_size, "No compatible video decoder found.");
        return REWIND_MEDIA_ERR_CODEC;
    }
    if (videoStreamIndex < 0) {
        rewind_media::writeAvError(error_buf, error_buf_size, "Could not select video stream", videoStreamIndex);
        return REWIND_MEDIA_ERR_FORMAT;
    }

    for (unsigned int i = 0; i < formatCtx->nb_streams; ++i) {
        if (static_cast<int>(i) != videoStreamIndex) {
            formatCtx->streams[i]->discard = AVDISCARD_ALL;
        }
    }

    AVStream* videoStream = formatCtx->streams[videoStreamIndex];
    rewind_media::AvCodecContextPtr codecCtx(avcodec_alloc_context3(decoder));
    if (!codecCtx) {
        rewind_media::writeError(error_buf, error_buf_size, "Could not allocate video decoder context.");
        return REWIND_MEDIA_ERR_INTERNAL;
    }

    avErr = avcodec_parameters_to_context(codecCtx.get(), videoStream->codecpar);
    if (avErr < 0) {
        rewind_media::writeAvError(error_buf, error_buf_size, "Could not copy video stream parameters", avErr);
        return REWIND_MEDIA_ERR_CODEC;
    }

    codecCtx->thread_count = 2;
    codecCtx->err_recognition =
        (position_seconds > 0.0 && videoStream->codecpar->codec_id == AV_CODEC_ID_H264)
            ? kPostSeekH264ErrorRecognition
            : kStrictErrorRecognition;

    avErr = avcodec_open2(codecCtx.get(), decoder, nullptr);
    if (avErr < 0) {
        rewind_media::writeAvError(error_buf, error_buf_size, "Could not open video decoder", avErr);
        return REWIND_MEDIA_ERR_CODEC;
    }

    const double streamTimeBase =
        (videoStream->time_base.num > 0 && videoStream->time_base.den > 0)
            ? av_q2d(videoStream->time_base)
            : 0.0;

    double originSeconds = 0.0;
    if (formatCtx->start_time != AV_NOPTS_VALUE && formatCtx->start_time > 0) {
        originSeconds = static_cast<double>(formatCtx->start_time) / static_cast<double>(AV_TIME_BASE);
    } else if (videoStream->start_time != AV_NOPTS_VALUE && videoStream->start_time > 0 && streamTimeBase > 0.0) {
        originSeconds = static_cast<double>(videoStream->start_time) * streamTimeBase;
    }

    const double targetStartSeconds = originSeconds + position_seconds;
    const double targetEndSeconds = targetStartSeconds + window_seconds;
    const double fallbackFrameDuration = resolveFallbackFrameDuration(videoStream);

    rewind_media::AvPacketPtr packet(av_packet_alloc());
    rewind_media::AvFramePtr frame(av_frame_alloc());
    if (!packet || !frame) {
        rewind_media::writeError(error_buf, error_buf_size, "Could not allocate packet or frame.");
        return REWIND_MEDIA_ERR_INTERNAL;
    }

    bool hasPrefetchedPacket = false;
    if (position_seconds > 0.0) {
        const int32_t seekStatus = seekVideoToReadableKeyframe(
            formatCtx.get(),
            videoStreamIndex,
            videoStream,
            streamTimeBase,
            originSeconds,
            targetStartSeconds,
            packet.get(),
            hasPrefetchedPacket,
            error_buf,
            error_buf_size);
        if (seekStatus != REWIND_MEDIA_OK) {
            av_packet_unref(packet.get());
            return seekStatus;
        }
        avcodec_flush_buffers(codecCtx.get());
    }

    int32_t decodedFrames = 0;
    double firstFrameSeconds = 0.0;
    bool reachedWindowEnd = false;
    int32_t untimedFrames = 0;

    auto handleDecodedFrame = [&](AVFrame* decoded) -> int32_t {
        if ((decoded->flags & AV_FRAME_FLAG_CORRUPT) != 0 || decoded->decode_error_flags != 0) {
            rewind_media::writeError(error_buf, error_buf_size, "Decoded video frame is corrupt.");
            return REWIND_MEDIA_ERR_CODEC;
        }

        int64_t ts = decoded->best_effort_timestamp;
        if (ts == AV_NOPTS_VALUE) {
            ts = decoded->pts;
        }

        if (ts == AV_NOPTS_VALUE || streamTimeBase <= 0.0) {
            if (position_seconds <= 0.0) {
                if (decodedFrames == 0) {
                    firstFrameSeconds = 0.0;
                }
                ++decodedFrames;
                ++untimedFrames;
                if (untimedFrames >= 30) {
                    reachedWindowEnd = true;
                }
            }
            return REWIND_MEDIA_OK;
        }

        const double frameSeconds = static_cast<double>(ts) * streamTimeBase;
        const double frameDuration = decoded->duration > 0
            ? static_cast<double>(decoded->duration) * streamTimeBase
            : fallbackFrameDuration;

        if (frameSeconds >= targetEndSeconds - kWindowEpsilonSeconds) {
            reachedWindowEnd = true;
            return REWIND_MEDIA_OK;
        }

        const bool startsInWindow = frameSeconds >= targetStartSeconds - kWindowEpsilonSeconds;
        const bool overlapsWindowStart =
            frameDuration > 0.0 &&
            frameSeconds < targetStartSeconds - kWindowEpsilonSeconds &&
            (frameSeconds + frameDuration) > targetStartSeconds + kWindowEpsilonSeconds;

        if (startsInWindow || overlapsWindowStart) {
            if (decodedFrames == 0) {
                firstFrameSeconds = frameSeconds - originSeconds;
            }
            ++decodedFrames;
        }
        return REWIND_MEDIA_OK;
    };

    auto drainFrames = [&](int32_t& outPopped) -> int32_t {
        outPopped = 0;
        while (true) {
            const int recvErr = avcodec_receive_frame(codecCtx.get(), frame.get());
            if (recvErr == AVERROR(EAGAIN) || recvErr == AVERROR_EOF) {
                return REWIND_MEDIA_OK;
            }
            if (recvErr < 0) {
                rewind_media::writeAvError(error_buf, error_buf_size, "Video decoder failed to decode frame", recvErr);
                return REWIND_MEDIA_ERR_CODEC;
            }
            ++outPopped;
            const int32_t status = handleDecodedFrame(frame.get());
            av_frame_unref(frame.get());
            if (status != REWIND_MEDIA_OK) {
                return status;
            }
            if (reachedWindowEnd) {
                return REWIND_MEDIA_OK;
            }
        }
    };

    bool usingPrefetched = hasPrefetchedPacket;
    bool awaitSeekRecoveryPoint = position_seconds > 0.0;
    bool hasSeekKeyPts = false;
    double seekKeyPtsSeconds = 0.0;
    int32_t leadingDropped = 0;
    while (!reachedWindowEnd) {
        if (usingPrefetched) {
            usingPrefetched = false;
        } else {
            int32_t readStatus = REWIND_MEDIA_OK;
            if (!readNextVideoPacket(formatCtx.get(), videoStreamIndex, packet.get(), error_buf, error_buf_size, readStatus)) {
                if (readStatus == REWIND_MEDIA_EOF) {
                    break;
                }
                return readStatus;
            }
        }
        if ((packet->flags & AV_PKT_FLAG_CORRUPT) != 0) {
            av_packet_unref(packet.get());
            rewind_media::writeError(error_buf, error_buf_size, "Demuxer reported a corrupt video packet.");
            return REWIND_MEDIA_ERR_FORMAT;
        }

        const bool isKeyPacket = (packet->flags & AV_PKT_FLAG_KEY) != 0;
        const bool hasPacketPts = packet->pts != AV_NOPTS_VALUE && streamTimeBase > 0.0;
        const double packetPtsSeconds = hasPacketPts
            ? static_cast<double>(packet->pts) * streamTimeBase
            : std::numeric_limits<double>::quiet_NaN();
        if (awaitSeekRecoveryPoint) {
            awaitSeekRecoveryPoint = false;
            if (isKeyPacket && hasPacketPts) {
                hasSeekKeyPts = true;
                seekKeyPtsSeconds = packetPtsSeconds;
            }
        } else if (hasSeekKeyPts) {
            // Skip open-GOP leading pictures whose PTS precedes the seek recovery point so
            // strict decoding does not fail on missing previous-GOP references (for example,
            // H.264 mmco errors). Stop after the next keyframe or once target frames decode.
            if (isKeyPacket || decodedFrames > 0) {
                hasSeekKeyPts = false;
            } else if (hasPacketPts &&
                       packetPtsSeconds < seekKeyPtsSeconds - kWindowEpsilonSeconds &&
                       leadingDropped < kMaxOpenGopLeadingFrames) {
                ++leadingDropped;
                av_packet_unref(packet.get());
                continue;
            }
        }

        bool packetPending = true;
        while (packetPending && !reachedWindowEnd) {
            const int sendErr = avcodec_send_packet(codecCtx.get(), packet.get());
            bool needRetry = false;
            if (sendErr == AVERROR(EAGAIN)) {
                needRetry = true;
            } else if (sendErr < 0) {
                av_packet_unref(packet.get());
                rewind_media::writeAvError(error_buf, error_buf_size, "Video decoder rejected packet", sendErr);
                return REWIND_MEDIA_ERR_CODEC;
            } else {
                packetPending = false;
            }

            int32_t popped = 0;
            const int32_t drainStatus = drainFrames(popped);
            if (drainStatus != REWIND_MEDIA_OK) {
                av_packet_unref(packet.get());
                return drainStatus;
            }
            if (needRetry && popped == 0 && !reachedWindowEnd) {
                av_packet_unref(packet.get());
                rewind_media::writeError(error_buf, error_buf_size, "Video decoder stalled without producing frames.");
                return REWIND_MEDIA_ERR_CODEC;
            }
        }
        av_packet_unref(packet.get());
    }

    if (!reachedWindowEnd) {
        const int flushErr = avcodec_send_packet(codecCtx.get(), nullptr);
        if (flushErr < 0 && flushErr != AVERROR_EOF) {
            rewind_media::writeAvError(error_buf, error_buf_size, "Video decoder flush failed", flushErr);
            return REWIND_MEDIA_ERR_CODEC;
        }
        int32_t popped = 0;
        const int32_t drainStatus = drainFrames(popped);
        if (drainStatus != REWIND_MEDIA_OK) {
            return drainStatus;
        }
    }

    if (decodedFrames < 1) {
        rewind_media::writeError(error_buf, error_buf_size, "No readable video frames in the requested segment.");
        return REWIND_MEDIA_ERR_NO_FRAMES;
    }

    if (out_result) {
        out_result->decoded_frames = decodedFrames;
        out_result->first_frame_seconds = firstFrameSeconds;
    }
    rewind_media::writeError(error_buf, error_buf_size, "");
    return REWIND_MEDIA_OK;
}

} // extern "C"
