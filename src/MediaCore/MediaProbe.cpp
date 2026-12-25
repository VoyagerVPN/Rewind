#include "MediaCoreCommon.h"

#include <cerrno>
#include <cmath>
#include <limits>

namespace {

constexpr double kDefaultProbeWindowSeconds = 0.5;
constexpr double kWindowEpsilonSeconds = 1e-6;
constexpr int kStrictErrorRecognition =
    AV_EF_CRCCHECK | AV_EF_BITSTREAM | AV_EF_BUFFER | AV_EF_EXPLODE;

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
    codecCtx->err_recognition = kStrictErrorRecognition;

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

    if (position_seconds > 0.0) {
        const double targetUsDouble = targetStartSeconds * static_cast<double>(AV_TIME_BASE);
        if (!std::isfinite(targetUsDouble) ||
            targetUsDouble > static_cast<double>((std::numeric_limits<int64_t>::max)() / 2)) {
            rewind_media::writeError(error_buf, error_buf_size, "No readable video frames in the requested segment.");
            return REWIND_MEDIA_ERR_NO_FRAMES;
        }
        const int64_t targetUs = static_cast<int64_t>(std::llround(targetUsDouble));
        const int seekStream = streamTimeBase > 0.0 ? videoStreamIndex : -1;
        const int64_t seekTs = streamTimeBase > 0.0
            ? av_rescale_q(targetUs, AVRational{1, AV_TIME_BASE}, videoStream->time_base)
            : targetUs;

        avErr = av_seek_frame(formatCtx.get(), seekStream, seekTs, AVSEEK_FLAG_BACKWARD);
        if (avErr < 0) {
            if (avErr == AVERROR_EOF) {
                rewind_media::writeError(error_buf, error_buf_size, "No readable video frames in the requested segment.");
                return REWIND_MEDIA_ERR_NO_FRAMES;
            }
            rewind_media::writeAvError(error_buf, error_buf_size, "Could not seek to target position", avErr);
            return isIoError(avErr) ? REWIND_MEDIA_ERR_IO : REWIND_MEDIA_ERR_FORMAT;
        }
        avcodec_flush_buffers(codecCtx.get());
    }

    rewind_media::AvPacketPtr packet(av_packet_alloc());
    rewind_media::AvFramePtr frame(av_frame_alloc());
    if (!packet || !frame) {
        rewind_media::writeError(error_buf, error_buf_size, "Could not allocate packet or frame.");
        return REWIND_MEDIA_ERR_INTERNAL;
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

    while (!reachedWindowEnd) {
        const int readErr = av_read_frame(formatCtx.get(), packet.get());
        if (readErr == AVERROR_EOF) {
            if (formatCtx->pb && formatCtx->pb->error < 0 && formatCtx->pb->error != AVERROR_EOF) {
                const int ioErr = formatCtx->pb->error;
                rewind_media::writeAvError(error_buf, error_buf_size, "I/O error while reading media file", ioErr);
                return isIoError(ioErr) ? REWIND_MEDIA_ERR_IO : REWIND_MEDIA_ERR_FORMAT;
            }
            break;
        }
        if (readErr < 0) {
            rewind_media::writeAvError(error_buf, error_buf_size, "Error reading packet from media file", readErr);
            return isIoError(readErr) ? REWIND_MEDIA_ERR_IO : REWIND_MEDIA_ERR_FORMAT;
        }

        if (packet->stream_index != videoStreamIndex) {
            av_packet_unref(packet.get());
            continue;
        }
        if ((packet->flags & AV_PKT_FLAG_CORRUPT) != 0) {
            av_packet_unref(packet.get());
            rewind_media::writeError(error_buf, error_buf_size, "Demuxer reported a corrupt video packet.");
            return REWIND_MEDIA_ERR_FORMAT;
        }
        if (packet->data == nullptr && packet->size == 0) {
            av_packet_unref(packet.get());
            continue;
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
