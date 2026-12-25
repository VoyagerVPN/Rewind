#include "MediaCoreCommon.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <filesystem>
#include <limits>
#include <mutex>
#include <string>
#include <vector>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

namespace {

constexpr int64_t kVideoTimeBaseDen = 90000;
constexpr int64_t kAudioTimeBaseDen = REWIND_AUDIO_SAMPLE_RATE;
constexpr int32_t kDefaultAudioBitrate = 192000;
constexpr int32_t kDefaultSegmentSeconds = 2;
constexpr int32_t kMaxVideoTracks = 64;
constexpr int64_t kPreKeyframeAudioPreroll90k = 4500; // 0.05 s at 90 kHz
constexpr int64_t kPreKeyframeAudioMaxSpan48k = 2LL * kAudioTimeBaseDen;
constexpr int64_t kAudioForwardJumpThreshold48k = kAudioTimeBaseDen / 2; // 0.5 s jump -> Standby resume reset
constexpr int64_t kFragmentFlushInterval90k = kVideoTimeBaseDen / 2; // 0.5 s
constexpr auto kClosingSegmentAudioStallTimeout = std::chrono::milliseconds(500);

constexpr uint8_t kAnnexBStartCode4[4] = { 0x00, 0x00, 0x00, 0x01 };

std::wstring utf8ToWide(const std::string& utf8) {
    if (utf8.empty()) return {};
    const int needed = MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
    if (needed <= 0) return {};
    std::wstring wide(static_cast<size_t>(needed), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), wide.data(), needed);
    return wide;
}

std::string defaultSlotName(int32_t slot) {
    switch (slot) {
    case 0: return "system";
    case 1: return "discord";
    case 2: return "microphone";
    default: return "audio";
    }
}

AVCodecID mapVideoCodecId(int32_t codec) noexcept {
    switch (codec) {
    case REWIND_VIDEO_CODEC_H264: return AV_CODEC_ID_H264;
    case REWIND_VIDEO_CODEC_HEVC: return AV_CODEC_ID_HEVC;
    case REWIND_VIDEO_CODEC_AV1: return AV_CODEC_ID_AV1;
    default: return AV_CODEC_ID_NONE;
    }
}

int64_t pts100nsTo90k(int64_t pts100ns) noexcept {
    if (pts100ns >= 0) {
        return (pts100ns * 9 + 500) / 1000;
    }
    return (pts100ns * 9 - 500) / 1000;
}

int64_t queryFileSizeBytes(const std::string& pathUtf8) noexcept {
    const std::wstring wide = utf8ToWide(pathUtf8);
    if (wide.empty()) return 0;
    WIN32_FILE_ATTRIBUTE_DATA data{};
    if (!GetFileAttributesExW(wide.c_str(), GetFileExInfoStandard, &data)) {
        return 0;
    }
    LARGE_INTEGER size{};
    size.LowPart = data.nFileSizeLow;
    size.HighPart = static_cast<LONG>(data.nFileSizeHigh);
    return size.QuadPart;
}

std::string buildSegmentPathUtf8(const std::string& dirUtf8, int32_t sequence) {
    char fileName[32] = {};
    std::snprintf(fileName, sizeof(fileName), "part%08d.mp4", sequence);
    std::string result = dirUtf8;
    while (result.size() > 1 && (result.back() == '/' || result.back() == '\\')) {
        if (result.size() == 3 && result[1] == ':' && (result[2] == '\\' || result[2] == '/')) {
            break;
        }
        result.pop_back();
    }
    if (!result.empty() && result.back() != '/' && result.back() != '\\') {
        result.push_back('\\');
    }
    result += fileName;
    return result;
}

void updateAtomicMaxDouble(std::atomic<double>& target, double value) noexcept {
    if (value < 0.0) return;
    double current = target.load(std::memory_order_relaxed);
    while (current < value &&
           !target.compare_exchange_weak(current, value, std::memory_order_relaxed, std::memory_order_relaxed)) {
    }
}

struct NalSlice {
    const uint8_t* data = nullptr;
    size_t size = 0;
};

bool findNextStartCode(const uint8_t* data, size_t size, size_t from, size_t& outStart, size_t& outPayload) noexcept {
    size_t i = from;
    while (i + 3 <= size) {
        if (data[i] == 0x00 && data[i + 1] == 0x00) {
            if (data[i + 2] == 0x01) {
                outStart = i;
                outPayload = i + 3;
                return true;
            }
            if (i + 4 <= size && data[i + 2] == 0x00 && data[i + 3] == 0x01) {
                outStart = i;
                outPayload = i + 4;
                return true;
            }
        }
        ++i;
    }
    return false;
}

void appendAnnexBNals(std::vector<uint8_t>& out, const std::vector<NalSlice>& nals) {
    for (const NalSlice& nal : nals) {
        out.insert(out.end(), kAnnexBStartCode4, kAnnexBStartCode4 + sizeof(kAnnexBStartCode4));
        out.insert(out.end(), nal.data, nal.data + nal.size);
    }
}

void appendLeb128(std::vector<uint8_t>& out, uint64_t value) {
    do {
        uint8_t byte = static_cast<uint8_t>(value & 0x7F);
        value >>= 7;
        if (value != 0) byte |= 0x80;
        out.push_back(byte);
    } while (value != 0);
}

std::vector<uint8_t> extractH264Extradata(const uint8_t* data, size_t size) {
    std::vector<NalSlice> sps;
    std::vector<NalSlice> pps;
    size_t scStart = 0;
    size_t nalStart = 0;
    if (!findNextStartCode(data, size, 0, scStart, nalStart)) {
        return {};
    }

    while (nalStart < size) {
        size_t nextSc = size;
        size_t nextNal = size;
        const bool hasNext = findNextStartCode(data, size, nalStart, nextSc, nextNal);
        size_t nalEnd = hasNext ? nextSc : size;
        while (nalEnd > nalStart && data[nalEnd - 1] == 0x00) {
            --nalEnd;
        }
        if (nalEnd > nalStart) {
            const uint8_t nalType = data[nalStart] & 0x1F;
            if (nalType == 7) {
                sps.push_back({ data + nalStart, nalEnd - nalStart });
            } else if (nalType == 8) {
                pps.push_back({ data + nalStart, nalEnd - nalStart });
            }
        }
        if (!hasNext) break;
        nalStart = nextNal;
    }

    if (sps.empty() || pps.empty()) {
        return {};
    }
    std::vector<uint8_t> out;
    appendAnnexBNals(out, sps);
    appendAnnexBNals(out, pps);
    return out;
}

std::vector<uint8_t> extractHevcExtradata(const uint8_t* data, size_t size) {
    std::vector<NalSlice> vps;
    std::vector<NalSlice> sps;
    std::vector<NalSlice> pps;
    size_t scStart = 0;
    size_t nalStart = 0;
    if (!findNextStartCode(data, size, 0, scStart, nalStart)) {
        return {};
    }

    while (nalStart < size) {
        size_t nextSc = size;
        size_t nextNal = size;
        const bool hasNext = findNextStartCode(data, size, nalStart, nextSc, nextNal);
        size_t nalEnd = hasNext ? nextSc : size;
        while (nalEnd > nalStart && data[nalEnd - 1] == 0x00) {
            --nalEnd;
        }
        if (nalEnd - nalStart >= 2) {
            const uint8_t nalType = static_cast<uint8_t>((data[nalStart] >> 1) & 0x3F);
            if (nalType == 32) {
                vps.push_back({ data + nalStart, nalEnd - nalStart });
            } else if (nalType == 33) {
                sps.push_back({ data + nalStart, nalEnd - nalStart });
            } else if (nalType == 34) {
                pps.push_back({ data + nalStart, nalEnd - nalStart });
            }
        }
        if (!hasNext) break;
        nalStart = nextNal;
    }

    if (vps.empty() || sps.empty() || pps.empty()) {
        return {};
    }
    std::vector<uint8_t> out;
    appendAnnexBNals(out, vps);
    appendAnnexBNals(out, sps);
    appendAnnexBNals(out, pps);
    return out;
}

std::vector<uint8_t> extractAv1Extradata(const uint8_t* data, size_t size) {
    size_t offset = 0;
    while (offset < size) {
        const size_t obuStart = offset;
        const uint8_t header = data[offset];
        if ((header & 0x80) != 0) {
            return {};
        }
        const uint8_t obuType = static_cast<uint8_t>((header >> 3) & 0x0F);
        const bool hasExt = (header & 0x04) != 0;
        const bool hasSize = (header & 0x02) != 0;

        size_t pos = offset + 1;
        uint8_t extByte = 0;
        if (hasExt) {
            if (pos >= size) return {};
            extByte = data[pos++];
        }

        size_t payloadStart = pos;
        size_t obuEnd = size;
        if (hasSize) {
            uint64_t obuSize = 0;
            bool terminated = false;
            for (int i = 0; i < 8; ++i) {
                if (pos >= size) return {};
                const uint8_t b = data[pos++];
                if (i == 7 && (b & 0x80) != 0) return {};
                obuSize |= static_cast<uint64_t>(b & 0x7F) << (i * 7);
                if ((b & 0x80) == 0) {
                    terminated = true;
                    break;
                }
            }
            if (!terminated || obuSize > static_cast<uint64_t>(size - pos)) {
                return {};
            }
            payloadStart = pos;
            obuEnd = pos + static_cast<size_t>(obuSize);
        }

        if (obuType == 1) {
            if (hasSize) {
                return std::vector<uint8_t>(data + obuStart, data + obuEnd);
            }
            std::vector<uint8_t> out;
            out.push_back(static_cast<uint8_t>(header | 0x02));
            if (hasExt) {
                out.push_back(extByte);
            }
            appendLeb128(out, static_cast<uint64_t>(obuEnd - payloadStart));
            out.insert(out.end(), data + payloadStart, data + obuEnd);
            return out;
        }

        if (!hasSize) {
            break;
        }
        offset = obuEnd;
    }
    return {};
}

std::vector<uint8_t> extractVideoExtradata(int32_t codec, const uint8_t* data, size_t size) {
    switch (codec) {
    case REWIND_VIDEO_CODEC_H264: return extractH264Extradata(data, size);
    case REWIND_VIDEO_CODEC_HEVC: return extractHevcExtradata(data, size);
    case REWIND_VIDEO_CODEC_AV1: return extractAv1Extradata(data, size);
    default: return {};
    }
}

struct PendingAudioPacket {
    int32_t audioTrackIndex = 0;
    int64_t pts48k = 0;
    rewind_media::AvPacketPtr pkt;
};

struct PendingClosedSegment {
    int32_t trackIndex = 0;
    int32_t sequence = 0;
    uint64_t closeTicket = 0;
    double startSeconds = 0.0;
    double endSeconds = 0.0;
    int64_t bytes = 0;
    std::string pathUtf8;
};

struct AudioEncoderTrack {
    int32_t sourceSlot = 0;
    int32_t bitrate = kDefaultAudioBitrate;
    int32_t frameSize = 1024;
    std::string name;
    rewind_media::AvCodecContextPtr codecCtx;
    rewind_media::AvFramePtr frame;
    std::vector<float> left;
    std::vector<float> right;
    bool hasPts = false;
    int64_t accumulatorStartPts = 0;
    int64_t minNextSendPts = 0;
    bool flushed = false;
};

struct SegmentWriter {
    int32_t sequence = 0;
    int64_t startPts90k = 0;
    int64_t endPts90k = 0;
    int64_t cutoffPts90k = 0;
    int64_t lastVideoDts90k = AV_NOPTS_VALUE;
    int64_t lastFlushPts90k = AV_NOPTS_VALUE;
    std::vector<int64_t> lastAudioDts48k;
    std::vector<bool> audioCrossedCutoff;
    std::chrono::steady_clock::time_point closingSince{};
    std::string pathUtf8;
    rewind_media::AvFormatOutputPtr fmt;
    int videoStreamIndex = -1;
    std::vector<int> audioStreamIndices;
};

struct VideoTrackState {
    int32_t trackIndex = 0;
    int32_t codec = REWIND_VIDEO_CODEC_H264;
    AVCodecID codecId = AV_CODEC_ID_H264;
    int32_t width = 0;
    int32_t height = 0;
    int32_t fps = 60;
    int32_t segmentSeconds = kDefaultSegmentSeconds;
    int64_t segmentDuration90k = kDefaultSegmentSeconds * kVideoTimeBaseDen;
    int64_t nominalFrameDuration90k = 1500;
    std::string segmentDirUtf8;

    std::mutex mutex;
    bool finished = false;
    bool hasEverOpenedSegment = false;
    int32_t nextSequence = 0;
    uint64_t nextCloseTicket = 0;
    std::vector<uint8_t> extradata;
    std::unique_ptr<SegmentWriter> activeSegment;
    std::unique_ptr<SegmentWriter> closingSegment;
    std::deque<PendingAudioPacket> preKeyframeAudio;
    std::vector<bool> hasAudioPts;
    std::vector<int64_t> latestAudioPts48k;

    // Strict per-track ordering for on_segment_closed without holding track.mutex or callbackMutex.
    std::mutex callbackMutex;
    std::condition_variable callbackCv;
    uint64_t nextCallbackTicket = 0;
};

bool ensureDirectoryExists(const std::string& dirUtf8, char* errorBuf, int32_t errorBufSize) {
    const std::wstring wide = utf8ToWide(dirUtf8);
    if (wide.empty()) {
        rewind_media::writeError(errorBuf, errorBufSize, "Invalid UTF-8 segment directory path");
        return false;
    }
    std::error_code ec;
    std::filesystem::create_directories(std::filesystem::path(wide), ec);
    if (ec) {
        std::string msg = "Failed to create segment directory: " + ec.message();
        rewind_media::writeError(errorBuf, errorBufSize, msg.c_str());
        return false;
    }
    return true;
}

int32_t drainEncoderPackets(
    AudioEncoderTrack& track,
    int32_t audioTrackIndex,
    std::vector<PendingAudioPacket>& outPackets,
    std::atomic<uint64_t>& encodedAudioFrames,
    std::atomic<double>& latestMediaSeconds,
    char* errorBuf,
    int32_t errorBufSize) {
    while (true) {
        rewind_media::AvPacketPtr pkt(av_packet_alloc());
        if (!pkt) {
            rewind_media::writeError(errorBuf, errorBufSize, "Failed to allocate AVPacket for AAC encoder");
            return REWIND_MEDIA_ERR_INTERNAL;
        }
        const int recvErr = avcodec_receive_packet(track.codecCtx.get(), pkt.get());
        if (recvErr == AVERROR(EAGAIN) || recvErr == AVERROR_EOF) {
            return REWIND_MEDIA_OK;
        }
        if (recvErr < 0) {
            rewind_media::writeAvError(errorBuf, errorBufSize, "AAC avcodec_receive_packet failed", recvErr);
            return REWIND_MEDIA_ERR_CODEC;
        }
        int64_t pts = pkt->pts != AV_NOPTS_VALUE ? pkt->pts : pkt->dts;
        if (pts == AV_NOPTS_VALUE) {
            pts = track.minNextSendPts - track.frameSize;
        }
        pkt->pts = pts;
        pkt->dts = pts;
        if (pkt->duration <= 0) {
            pkt->duration = track.frameSize;
        }
        encodedAudioFrames.fetch_add(1, std::memory_order_relaxed);
        const double endSec = static_cast<double>(pts + pkt->duration) / static_cast<double>(kAudioTimeBaseDen);
        updateAtomicMaxDouble(latestMediaSeconds, endSec);
        outPackets.push_back({ audioTrackIndex, pts, std::move(pkt) });
    }
}

int32_t encodeOneAacFrame(
    AudioEncoderTrack& track,
    int32_t audioTrackIndex,
    int64_t framePts,
    const float* leftSamples,
    const float* rightSamples,
    std::vector<PendingAudioPacket>& outPackets,
    std::atomic<uint64_t>& encodedAudioFrames,
    std::atomic<double>& latestMediaSeconds,
    char* errorBuf,
    int32_t errorBufSize) {
    if (framePts < track.minNextSendPts) {
        framePts = track.minNextSendPts;
    }

    int writableErr = av_frame_make_writable(track.frame.get());
    if (writableErr < 0) {
        rewind_media::writeAvError(errorBuf, errorBufSize, "AAC av_frame_make_writable failed", writableErr);
        return REWIND_MEDIA_ERR_INTERNAL;
    }

    track.frame->nb_samples = track.frameSize;
    track.frame->pts = framePts;
    const size_t bytesPerChannel = static_cast<size_t>(track.frameSize) * sizeof(float);
    std::memcpy(track.frame->data[0], leftSamples, bytesPerChannel);
    std::memcpy(track.frame->data[1], rightSamples, bytesPerChannel);

    int sendErr = avcodec_send_frame(track.codecCtx.get(), track.frame.get());
    if (sendErr == AVERROR(EAGAIN)) {
        const int32_t drainStatus = drainEncoderPackets(
            track, audioTrackIndex, outPackets, encodedAudioFrames, latestMediaSeconds, errorBuf, errorBufSize);
        if (drainStatus != REWIND_MEDIA_OK) return drainStatus;
        sendErr = avcodec_send_frame(track.codecCtx.get(), track.frame.get());
    }
    if (sendErr < 0) {
        rewind_media::writeAvError(errorBuf, errorBufSize, "AAC avcodec_send_frame failed", sendErr);
        return REWIND_MEDIA_ERR_CODEC;
    }

    track.minNextSendPts = framePts + track.frameSize;
    return drainEncoderPackets(
        track, audioTrackIndex, outPackets, encodedAudioFrames, latestMediaSeconds, errorBuf, errorBufSize);
}

int32_t writeAudioPacketToSegment(
    SegmentWriter& seg,
    int32_t audioTrackIndex,
    int64_t pts48k,
    const AVPacket* srcPacket,
    char* errorBuf,
    int32_t errorBufSize) {
    if (audioTrackIndex < 0 || static_cast<size_t>(audioTrackIndex) >= seg.audioStreamIndices.size()) {
        rewind_media::writeError(errorBuf, errorBufSize, "Audio track index out of range for segment");
        return REWIND_MEDIA_ERR_INTERNAL;
    }
    rewind_media::AvPacketPtr cloned(av_packet_alloc());
    if (!cloned) {
        rewind_media::writeError(errorBuf, errorBufSize, "Failed to allocate AVPacket for audio muxing");
        return REWIND_MEDIA_ERR_INTERNAL;
    }
    const int refErr = av_packet_ref(cloned.get(), srcPacket);
    if (refErr < 0) {
        rewind_media::writeAvError(errorBuf, errorBufSize, "av_packet_ref failed for audio packet", refErr);
        return REWIND_MEDIA_ERR_INTERNAL;
    }

    int64_t& lastDts = seg.lastAudioDts48k[static_cast<size_t>(audioTrackIndex)];
    int64_t adjustedPts = pts48k;
    if (lastDts != AV_NOPTS_VALUE && adjustedPts <= lastDts) {
        adjustedPts = lastDts + 1;
    }
    lastDts = adjustedPts;

    cloned->pts = adjustedPts;
    cloned->dts = adjustedPts;
    cloned->stream_index = seg.audioStreamIndices[static_cast<size_t>(audioTrackIndex)];
    const int writeErr = av_interleaved_write_frame(seg.fmt.get(), cloned.get());
    if (writeErr < 0) {
        rewind_media::writeAvError(errorBuf, errorBufSize, "Failed to write audio packet to fMP4 segment", writeErr);
        return REWIND_MEDIA_ERR_IO;
    }
    return REWIND_MEDIA_OK;
}

int32_t finalizeSegmentLocked(
    VideoTrackState& track,
    std::unique_ptr<SegmentWriter>& seg,
    std::vector<PendingClosedSegment>& closedOut,
    char* errorBuf,
    int32_t errorBufSize) {
    if (!seg) return REWIND_MEDIA_OK;
    std::unique_ptr<SegmentWriter> finished = std::move(seg);
    int32_t status = REWIND_MEDIA_OK;

    if (finished->fmt) {
        const int trailerErr = av_write_trailer(finished->fmt.get());
        if (trailerErr < 0) {
            rewind_media::writeAvError(errorBuf, errorBufSize, "av_write_trailer failed for fMP4 segment", trailerErr);
            status = REWIND_MEDIA_ERR_IO;
        }
        if (finished->fmt->pb && !(finished->fmt->oformat && (finished->fmt->oformat->flags & AVFMT_NOFILE))) {
            const int closeErr = avio_closep(&finished->fmt->pb);
            if (closeErr < 0 && status == REWIND_MEDIA_OK) {
                rewind_media::writeAvError(errorBuf, errorBufSize, "avio_closep failed for fMP4 segment", closeErr);
                status = REWIND_MEDIA_ERR_IO;
            }
        }
        finished->fmt.reset();
    }

    if (status == REWIND_MEDIA_OK) {
        const int64_t endPts = finished->endPts90k >= finished->startPts90k
            ? finished->endPts90k
            : finished->startPts90k;
        PendingClosedSegment info;
        info.trackIndex = track.trackIndex;
        info.sequence = finished->sequence;
        info.closeTicket = track.nextCloseTicket;
        info.startSeconds = static_cast<double>(finished->startPts90k) / static_cast<double>(kVideoTimeBaseDen);
        info.endSeconds = static_cast<double>(endPts) / static_cast<double>(kVideoTimeBaseDen);
        info.bytes = queryFileSizeBytes(finished->pathUtf8);
        info.pathUtf8 = std::move(finished->pathUtf8);
        closedOut.push_back(std::move(info));
        ++track.nextCloseTicket;
    }
    return status;
}

std::unique_ptr<SegmentWriter> openSegmentLocked(
    const VideoTrackState& track,
    const std::vector<std::unique_ptr<AudioEncoderTrack>>& audioTracks,
    int32_t sequence,
    int64_t startPts90k,
    char* errorBuf,
    int32_t errorBufSize) {
    auto seg = std::make_unique<SegmentWriter>();
    seg->sequence = sequence;
    seg->startPts90k = startPts90k;
    seg->endPts90k = startPts90k;
    seg->pathUtf8 = buildSegmentPathUtf8(track.segmentDirUtf8, sequence);
    seg->lastAudioDts48k.assign(audioTracks.size(), AV_NOPTS_VALUE);
    seg->audioCrossedCutoff.assign(audioTracks.size(), false);
    seg->audioStreamIndices.reserve(audioTracks.size());

    AVFormatContext* rawFmt = nullptr;
    const int allocErr = avformat_alloc_output_context2(&rawFmt, nullptr, "mp4", seg->pathUtf8.c_str());
    if (allocErr < 0 || !rawFmt) {
        rewind_media::writeAvError(errorBuf, errorBufSize, "avformat_alloc_output_context2(mp4) failed", allocErr);
        return nullptr;
    }
    seg->fmt.reset(rawFmt);

    AVStream* videoStream = avformat_new_stream(seg->fmt.get(), nullptr);
    if (!videoStream) {
        rewind_media::writeError(errorBuf, errorBufSize, "Failed to create video stream for fMP4 segment");
        return nullptr;
    }
    AVCodecParameters* vpar = videoStream->codecpar;
    vpar->codec_type = AVMEDIA_TYPE_VIDEO;
    vpar->codec_id = track.codecId;
    vpar->width = track.width;
    vpar->height = track.height;
    vpar->format = AV_PIX_FMT_YUV420P;
    vpar->color_range = AVCOL_RANGE_MPEG;
    vpar->color_primaries = AVCOL_PRI_BT709;
    vpar->color_trc = AVCOL_TRC_IEC61966_2_1;
    vpar->color_space = AVCOL_SPC_SMPTE170M;
    if (!track.extradata.empty()) {
        uint8_t* extra = static_cast<uint8_t*>(av_mallocz(track.extradata.size() + AV_INPUT_BUFFER_PADDING_SIZE));
        if (!extra) {
            rewind_media::writeError(errorBuf, errorBufSize, "Failed to allocate video extradata");
            return nullptr;
        }
        std::memcpy(extra, track.extradata.data(), track.extradata.size());
        vpar->extradata = extra;
        vpar->extradata_size = static_cast<int>(track.extradata.size());
    }
    videoStream->time_base = AVRational{ 1, static_cast<int>(kVideoTimeBaseDen) };
    videoStream->avg_frame_rate = AVRational{ track.fps, 1 };
    videoStream->r_frame_rate = AVRational{ track.fps, 1 };
    seg->videoStreamIndex = videoStream->index;

    for (const auto& audioTrack : audioTracks) {
        AVStream* audioStream = avformat_new_stream(seg->fmt.get(), nullptr);
        if (!audioStream) {
            rewind_media::writeError(errorBuf, errorBufSize, "Failed to create audio stream for fMP4 segment");
            return nullptr;
        }
        const int parErr = avcodec_parameters_from_context(audioStream->codecpar, audioTrack->codecCtx.get());
        if (parErr < 0) {
            rewind_media::writeAvError(errorBuf, errorBufSize, "avcodec_parameters_from_context(aac) failed", parErr);
            return nullptr;
        }
        audioStream->time_base = AVRational{ 1, static_cast<int>(kAudioTimeBaseDen) };
        av_dict_set(&audioStream->metadata, "title", audioTrack->name.c_str(), 0);
        av_dict_set(&audioStream->metadata, "handler_name", audioTrack->name.c_str(), 0);
        seg->audioStreamIndices.push_back(audioStream->index);
    }

    if (!(seg->fmt->oformat->flags & AVFMT_NOFILE)) {
        const int openErr = avio_open(&seg->fmt->pb, seg->pathUtf8.c_str(), AVIO_FLAG_WRITE);
        if (openErr < 0) {
            rewind_media::writeAvError(errorBuf, errorBufSize, "avio_open failed for fMP4 segment", openErr);
            return nullptr;
        }
    }

    AVDictionary* rawOpts = nullptr;
    av_dict_set(&rawOpts, "movflags", "frag_keyframe+empty_moov+default_base_moof+frag_discont", 0);
    av_dict_set(&rawOpts, "frag_duration", "500000", 0);
    rewind_media::AvDictionaryPtr opts(rawOpts);
    seg->fmt->avoid_negative_ts = AVFMT_AVOID_NEG_TS_DISABLED;

    AVDictionary* optsPtr = opts.release();
    const int hdrErr = avformat_write_header(seg->fmt.get(), &optsPtr);
    av_dict_free(&optsPtr);
    if (hdrErr < 0) {
        rewind_media::writeAvError(errorBuf, errorBufSize, "avformat_write_header failed for fMP4 segment", hdrErr);
        return nullptr;
    }
    if (seg->fmt->pb) {
        avio_flush(seg->fmt->pb);
    }
    seg->lastFlushPts90k = startPts90k;
    return seg;
}

bool allAudioCrossed(const SegmentWriter& seg) noexcept {
    for (bool crossed : seg.audioCrossedCutoff) {
        if (!crossed) return false;
    }
    return true;
}

} // namespace

struct RewindSegmentMuxer {
    std::vector<std::unique_ptr<VideoTrackState>> videoTracks;
    std::vector<std::unique_ptr<AudioEncoderTrack>> audioTracks;

    RewindSegmentClosedCallback onSegmentClosed = nullptr;
    void* callbackUserData = nullptr;

    // audioMutex serializes the single-encode AAC bank and assigns batch sequence numbers.
    // deliverMutex + deliverCv orders packet fan-out without holding track locks during AAC encode
    // and without holding any mutex while invoking onSegmentClosed.
    std::mutex audioMutex;
    bool audioFinished = false;
    uint64_t nextBatchSeq = 0;

    std::mutex deliverMutex;
    std::condition_variable deliverCv;
    uint64_t nextDeliverSeq = 0;

    std::mutex finishStateMutex;
    std::condition_variable finishStateCv;
    bool finishInProgress = false;
    bool finishDone = false;
    std::vector<uint64_t> finishExpectedCallbackTickets;

    std::atomic<uint64_t> encodedVideoFrames{ 0 };
    std::atomic<uint64_t> encodedAudioFrames{ 0 };
    std::atomic<double> latestMediaSeconds{ 0.0 };

    void invokeCallbacks(const std::vector<PendingClosedSegment>& closed) const noexcept {
        if (!onSegmentClosed) return;
        for (const PendingClosedSegment& seg : closed) {
            if (seg.trackIndex < 0 || static_cast<size_t>(seg.trackIndex) >= videoTracks.size()) continue;
            VideoTrackState& track = *videoTracks[static_cast<size_t>(seg.trackIndex)];
            {
                std::unique_lock<std::mutex> lock(track.callbackMutex);
                track.callbackCv.wait(lock, [&track, ticket = seg.closeTicket]() {
                    return track.nextCallbackTicket == ticket;
                });
            }

            struct TicketAdvanceGuard {
                VideoTrackState& track;
                ~TicketAdvanceGuard() noexcept {
                    {
                        std::lock_guard<std::mutex> lock(track.callbackMutex);
                        ++track.nextCallbackTicket;
                    }
                    track.callbackCv.notify_all();
                }
            } advance{ track };

            RewindClosedSegmentInfo info{};
            info.track_index = seg.trackIndex;
            info.sequence = seg.sequence;
            info.start_seconds = seg.startSeconds;
            info.end_seconds = seg.endSeconds;
            info.bytes = seg.bytes;
            info.path_utf8 = seg.pathUtf8.c_str();
            onSegmentClosed(&info, callbackUserData);
        }
    }

    void waitForCallbacks(const std::vector<uint64_t>& expectedTickets) const noexcept {
        if (!onSegmentClosed) return;
        const size_t count = (std::min)(expectedTickets.size(), videoTracks.size());
        for (size_t i = 0; i < count; ++i) {
            VideoTrackState& track = *videoTracks[i];
            const uint64_t target = expectedTickets[i];
            std::unique_lock<std::mutex> lock(track.callbackMutex);
            track.callbackCv.wait(lock, [&track, target]() {
                return track.nextCallbackTicket >= target;
            });
        }
    }

    int32_t deliverAudioBatch(
        const std::vector<PendingAudioPacket>& packets,
        std::vector<PendingClosedSegment>& closedOut,
        char* errorBuf,
        int32_t errorBufSize) {
        if (packets.empty()) return REWIND_MEDIA_OK;

        const auto now = std::chrono::steady_clock::now();
        int32_t overallStatus = REWIND_MEDIA_OK;

        for (auto& trackPtr : videoTracks) {
            VideoTrackState& track = *trackPtr;
            std::lock_guard<std::mutex> lock(track.mutex);
            if (track.finished) continue;

            for (const PendingAudioPacket& item : packets) {
                const size_t aIdx = static_cast<size_t>(item.audioTrackIndex);
                track.hasAudioPts[aIdx] = true;
                track.latestAudioPts48k[aIdx] = item.pts48k;

                if (!track.hasEverOpenedSegment) {
                    rewind_media::AvPacketPtr cloned(av_packet_alloc());
                    if (!cloned || av_packet_ref(cloned.get(), item.pkt.get()) < 0) {
                        rewind_media::writeError(errorBuf, errorBufSize, "Failed to buffer pre-keyframe audio packet");
                        overallStatus = REWIND_MEDIA_ERR_INTERNAL;
                        continue;
                    }
                    track.preKeyframeAudio.push_back({ item.audioTrackIndex, item.pts48k, std::move(cloned) });
                    const size_t maxPackets = audioTracks.size() * 128;
                    while (track.preKeyframeAudio.size() > 1) {
                        const int64_t frontPts = track.preKeyframeAudio.front().pts48k;
                        const bool spanExceeded = item.pts48k > frontPts &&
                            (item.pts48k - frontPts) > kPreKeyframeAudioMaxSpan48k;
                        const bool countExceeded = track.preKeyframeAudio.size() > maxPackets;
                        if (!spanExceeded && !countExceeded) break;
                        track.preKeyframeAudio.pop_front();
                    }
                    continue;
                }

                if (track.closingSegment) {
                    const int cmp = av_compare_ts(
                        item.pts48k, AVRational{ 1, static_cast<int>(kAudioTimeBaseDen) },
                        track.closingSegment->cutoffPts90k, AVRational{ 1, static_cast<int>(kVideoTimeBaseDen) });
                    if (cmp < 0) {
                        const int32_t writeStatus = writeAudioPacketToSegment(
                            *track.closingSegment, item.audioTrackIndex, item.pts48k, item.pkt.get(), errorBuf, errorBufSize);
                        if (writeStatus != REWIND_MEDIA_OK) overallStatus = writeStatus;
                    } else {
                        track.closingSegment->audioCrossedCutoff[aIdx] = true;
                        if (track.activeSegment) {
                            const int32_t writeStatus = writeAudioPacketToSegment(
                                *track.activeSegment, item.audioTrackIndex, item.pts48k, item.pkt.get(), errorBuf, errorBufSize);
                            if (writeStatus != REWIND_MEDIA_OK) overallStatus = writeStatus;
                        }
                    }
                } else if (track.activeSegment) {
                    const int32_t writeStatus = writeAudioPacketToSegment(
                        *track.activeSegment, item.audioTrackIndex, item.pts48k, item.pkt.get(), errorBuf, errorBufSize);
                    if (writeStatus != REWIND_MEDIA_OK) overallStatus = writeStatus;
                }
            }

            if (track.closingSegment) {
                const bool stalled = (now - track.closingSegment->closingSince) >= kClosingSegmentAudioStallTimeout;
                if (allAudioCrossed(*track.closingSegment) || stalled) {
                    const int32_t closeStatus = finalizeSegmentLocked(
                        track, track.closingSegment, closedOut, errorBuf, errorBufSize);
                    if (closeStatus != REWIND_MEDIA_OK) overallStatus = closeStatus;
                }
            }
        }
        return overallStatus;
    }

    struct DeliveryTicket {
        RewindSegmentMuxer* self = nullptr;
        uint64_t seq = 0;
        bool active = false;
        bool waited = false;

        void wait() {
            if (!active) return;
            std::unique_lock<std::mutex> lock(self->deliverMutex);
            self->deliverCv.wait(lock, [this]() { return self->nextDeliverSeq == seq; });
            waited = true;
        }

        void finish() noexcept {
            if (!active || !waited) return;
            active = false;
            waited = false;
            {
                std::lock_guard<std::mutex> lock(self->deliverMutex);
                ++self->nextDeliverSeq;
            }
            self->deliverCv.notify_all();
        }

        ~DeliveryTicket() noexcept {
            finish();
        }
    };
};

extern "C" {

REWIND_MEDIA_API int32_t rewind_muxer_create(
    const RewindMuxerVideoTrackSpec* video_tracks,
    int32_t video_track_count,
    const RewindMuxerAudioTrackSpec* audio_tracks,
    int32_t audio_track_count,
    RewindSegmentClosedCallback on_segment_closed,
    void* callback_user_data,
    RewindSegmentMuxer** out_muxer,
    char* error_buf,
    int32_t error_buf_size) {
    if (out_muxer) *out_muxer = nullptr;
    if (!out_muxer || !video_tracks || video_track_count <= 0 || video_track_count > kMaxVideoTracks) {
        rewind_media::writeError(error_buf, error_buf_size, "Invalid video track arguments for rewind_muxer_create");
        return REWIND_MEDIA_ERR_INVALID_ARG;
    }
    if (audio_track_count < 0 || audio_track_count > REWIND_AUDIO_SLOT_COUNT ||
        (audio_track_count > 0 && !audio_tracks)) {
        rewind_media::writeError(error_buf, error_buf_size, "Invalid audio track arguments for rewind_muxer_create");
        return REWIND_MEDIA_ERR_INVALID_ARG;
    }

    try {
        auto muxer = std::make_unique<RewindSegmentMuxer>();
        muxer->onSegmentClosed = on_segment_closed;
        muxer->callbackUserData = callback_user_data;

        if (audio_track_count > 0) {
            const AVCodec* aacEncoder = avcodec_find_encoder_by_name("aac");
            if (!aacEncoder) {
                rewind_media::writeError(error_buf, error_buf_size, "Required LGPL native 'aac' encoder not found");
                return REWIND_MEDIA_ERR_CODEC;
            }

            muxer->audioTracks.reserve(static_cast<size_t>(audio_track_count));
            for (int32_t i = 0; i < audio_track_count; ++i) {
                const RewindMuxerAudioTrackSpec& spec = audio_tracks[i];
                if (spec.source_slot < 0 || spec.source_slot >= REWIND_AUDIO_SLOT_COUNT) {
                    rewind_media::writeError(error_buf, error_buf_size, "Audio source_slot must be in [0, 2]");
                    return REWIND_MEDIA_ERR_INVALID_ARG;
                }

                auto track = std::make_unique<AudioEncoderTrack>();
                track->sourceSlot = spec.source_slot;
                track->bitrate = spec.bitrate > 0 ? spec.bitrate : kDefaultAudioBitrate;
                track->name = (spec.name_utf8 && spec.name_utf8[0] != '\0')
                    ? std::string(spec.name_utf8)
                    : defaultSlotName(spec.source_slot);

                track->codecCtx.reset(avcodec_alloc_context3(aacEncoder));
                if (!track->codecCtx) {
                    rewind_media::writeError(error_buf, error_buf_size, "Failed to allocate AAC AVCodecContext");
                    return REWIND_MEDIA_ERR_INTERNAL;
                }
                track->codecCtx->sample_rate = REWIND_AUDIO_SAMPLE_RATE;
                track->codecCtx->sample_fmt = AV_SAMPLE_FMT_FLTP;
                track->codecCtx->bit_rate = track->bitrate;
                track->codecCtx->time_base = AVRational{ 1, static_cast<int>(kAudioTimeBaseDen) };
                track->codecCtx->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
                av_channel_layout_default(&track->codecCtx->ch_layout, 2);

                const int openErr = avcodec_open2(track->codecCtx.get(), aacEncoder, nullptr);
                if (openErr < 0) {
                    rewind_media::writeAvError(error_buf, error_buf_size, "avcodec_open2(aac) failed", openErr);
                    return REWIND_MEDIA_ERR_CODEC;
                }
                track->frameSize = track->codecCtx->frame_size > 0 ? track->codecCtx->frame_size : 1024;

                track->frame.reset(av_frame_alloc());
                if (!track->frame) {
                    rewind_media::writeError(error_buf, error_buf_size, "Failed to allocate AAC AVFrame");
                    return REWIND_MEDIA_ERR_INTERNAL;
                }
                track->frame->nb_samples = track->frameSize;
                track->frame->format = track->codecCtx->sample_fmt;
                track->frame->sample_rate = track->codecCtx->sample_rate;
                const int copyLayoutErr = av_channel_layout_copy(&track->frame->ch_layout, &track->codecCtx->ch_layout);
                if (copyLayoutErr < 0) {
                    rewind_media::writeAvError(error_buf, error_buf_size, "av_channel_layout_copy failed", copyLayoutErr);
                    return REWIND_MEDIA_ERR_INTERNAL;
                }
                const int bufErr = av_frame_get_buffer(track->frame.get(), 0);
                if (bufErr < 0) {
                    rewind_media::writeAvError(error_buf, error_buf_size, "av_frame_get_buffer(aac) failed", bufErr);
                    return REWIND_MEDIA_ERR_INTERNAL;
                }

                muxer->audioTracks.push_back(std::move(track));
            }
        }

        muxer->videoTracks.reserve(static_cast<size_t>(video_track_count));
        for (int32_t i = 0; i < video_track_count; ++i) {
            const RewindMuxerVideoTrackSpec& spec = video_tracks[i];
            const AVCodecID codecId = mapVideoCodecId(spec.codec);
            if (codecId == AV_CODEC_ID_NONE) {
                rewind_media::writeError(error_buf, error_buf_size, "Unsupported video codec in RewindMuxerVideoTrackSpec");
                return REWIND_MEDIA_ERR_INVALID_ARG;
            }
            if (spec.width <= 0 || spec.height <= 0 || spec.fps <= 0 || spec.fps > 1000) {
                rewind_media::writeError(error_buf, error_buf_size, "Invalid video width, height, or fps in RewindMuxerVideoTrackSpec");
                return REWIND_MEDIA_ERR_INVALID_ARG;
            }
            if (!spec.segment_dir_utf8 || spec.segment_dir_utf8[0] == '\0') {
                rewind_media::writeError(error_buf, error_buf_size, "segment_dir_utf8 must be non-empty");
                return REWIND_MEDIA_ERR_INVALID_ARG;
            }
            if (!ensureDirectoryExists(spec.segment_dir_utf8, error_buf, error_buf_size)) {
                return REWIND_MEDIA_ERR_IO;
            }

            auto track = std::make_unique<VideoTrackState>();
            track->trackIndex = i;
            track->codec = spec.codec;
            track->codecId = codecId;
            track->width = spec.width;
            track->height = spec.height;
            track->fps = spec.fps;
            track->segmentSeconds = spec.segment_seconds > 0 ? spec.segment_seconds : kDefaultSegmentSeconds;
            track->segmentDuration90k = static_cast<int64_t>(track->segmentSeconds) * kVideoTimeBaseDen;
            track->nominalFrameDuration90k = (std::max)(int64_t{ 1 }, kVideoTimeBaseDen / track->fps);
            track->segmentDirUtf8 = spec.segment_dir_utf8;
            track->hasAudioPts.assign(static_cast<size_t>(audio_track_count), false);
            track->latestAudioPts48k.assign(static_cast<size_t>(audio_track_count), AV_NOPTS_VALUE);
            muxer->videoTracks.push_back(std::move(track));
        }

        *out_muxer = muxer.release();
        return REWIND_MEDIA_OK;
    } catch (const std::bad_alloc&) {
        rewind_media::writeError(error_buf, error_buf_size, "Out of memory creating segment muxer");
        return REWIND_MEDIA_ERR_INTERNAL;
    } catch (...) {
        rewind_media::writeError(error_buf, error_buf_size, "Unexpected error creating segment muxer");
        return REWIND_MEDIA_ERR_INTERNAL;
    }
}

REWIND_MEDIA_API int32_t rewind_muxer_push_audio_pcm(
    RewindSegmentMuxer* muxer,
    const float* interleaved_6ch,
    int32_t frame_count,
    int64_t pts_48khz,
    char* error_buf,
    int32_t error_buf_size) {
    if (!muxer || frame_count < 0 || (frame_count > 0 && !interleaved_6ch)) {
        rewind_media::writeError(error_buf, error_buf_size, "Invalid arguments for rewind_muxer_push_audio_pcm");
        return REWIND_MEDIA_ERR_INVALID_ARG;
    }
    if (frame_count == 0 || muxer->audioTracks.empty()) {
        return REWIND_MEDIA_OK;
    }

    try {
        std::vector<PendingAudioPacket> encodedPackets;
        RewindSegmentMuxer::DeliveryTicket ticket;
        int32_t encodeStatus = REWIND_MEDIA_OK;

        {
            std::lock_guard<std::mutex> lock(muxer->audioMutex);
            if (muxer->audioFinished) {
                rewind_media::writeError(error_buf, error_buf_size, "Cannot push audio after rewind_muxer_finish");
                return REWIND_MEDIA_ERR_INVALID_ARG;
            }

            for (size_t i = 0; i < muxer->audioTracks.size(); ++i) {
                AudioEncoderTrack& track = *muxer->audioTracks[i];
                const int32_t chL = track.sourceSlot * 2;
                const int32_t chR = chL + 1;

                if (!track.hasPts) {
                    track.hasPts = true;
                    track.accumulatorStartPts = pts_48khz;
                    track.minNextSendPts = pts_48khz;
                } else {
                    const int64_t buffered = static_cast<int64_t>(track.left.size());
                    const int64_t expectedPts = track.accumulatorStartPts + buffered;
                    if (pts_48khz > expectedPts) {
                        const int64_t gap = pts_48khz - expectedPts;
                        if (gap >= kAudioForwardJumpThreshold48k) {
                            if (buffered > 0) {
                                track.left.resize(static_cast<size_t>(track.frameSize), 0.0f);
                                track.right.resize(static_cast<size_t>(track.frameSize), 0.0f);
                                encodeStatus = encodeOneAacFrame(
                                    track,
                                    static_cast<int32_t>(i),
                                    track.accumulatorStartPts,
                                    track.left.data(),
                                    track.right.data(),
                                    encodedPackets,
                                    muxer->encodedAudioFrames,
                                    muxer->latestMediaSeconds,
                                    error_buf,
                                    error_buf_size);
                                track.left.clear();
                                track.right.clear();
                                if (encodeStatus != REWIND_MEDIA_OK) break;
                            }
                            track.accumulatorStartPts = (std::max)(pts_48khz, track.minNextSendPts);
                        } else if (buffered == 0) {
                            track.accumulatorStartPts = (std::max)(pts_48khz, track.minNextSendPts);
                        }
                    }
                }

                const size_t prevSize = track.left.size();
                track.left.resize(prevSize + static_cast<size_t>(frame_count));
                track.right.resize(prevSize + static_cast<size_t>(frame_count));
                for (int32_t s = 0; s < frame_count; ++s) {
                    const size_t base = static_cast<size_t>(s) * REWIND_AUDIO_OUTPUT_CHANNELS;
                    track.left[prevSize + static_cast<size_t>(s)] = interleaved_6ch[base + static_cast<size_t>(chL)];
                    track.right[prevSize + static_cast<size_t>(s)] = interleaved_6ch[base + static_cast<size_t>(chR)];
                }

                size_t offset = 0;
                const size_t frameLen = static_cast<size_t>(track.frameSize);
                while (track.left.size() - offset >= frameLen) {
                    encodeStatus = encodeOneAacFrame(
                        track,
                        static_cast<int32_t>(i),
                        track.accumulatorStartPts,
                        track.left.data() + offset,
                        track.right.data() + offset,
                        encodedPackets,
                        muxer->encodedAudioFrames,
                        muxer->latestMediaSeconds,
                        error_buf,
                        error_buf_size);
                    if (encodeStatus != REWIND_MEDIA_OK) break;
                    track.accumulatorStartPts += track.frameSize;
                    offset += frameLen;
                }
                if (offset > 0) {
                    track.left.erase(track.left.begin(), track.left.begin() + static_cast<std::ptrdiff_t>(offset));
                    track.right.erase(track.right.begin(), track.right.begin() + static_cast<std::ptrdiff_t>(offset));
                }
                if (encodeStatus != REWIND_MEDIA_OK) break;
            }

            // Assign ticket only after all throwing encoding/allocation work finishes.
            if (!encodedPackets.empty()) {
                ticket.self = muxer;
                ticket.seq = muxer->nextBatchSeq++;
                ticket.active = true;
            }
        }

        std::vector<PendingClosedSegment> closedSegments;
        int32_t deliverStatus = REWIND_MEDIA_OK;
        if (ticket.active) {
            ticket.wait();
            deliverStatus = muxer->deliverAudioBatch(encodedPackets, closedSegments, error_buf, error_buf_size);
            ticket.finish();
        }

        muxer->invokeCallbacks(closedSegments);
        return encodeStatus != REWIND_MEDIA_OK ? encodeStatus : deliverStatus;
    } catch (const std::bad_alloc&) {
        rewind_media::writeError(error_buf, error_buf_size, "Out of memory in rewind_muxer_push_audio_pcm");
        return REWIND_MEDIA_ERR_INTERNAL;
    } catch (...) {
        rewind_media::writeError(error_buf, error_buf_size, "Unexpected error in rewind_muxer_push_audio_pcm");
        return REWIND_MEDIA_ERR_INTERNAL;
    }
}

REWIND_MEDIA_API int32_t rewind_muxer_push_video_packet(
    RewindSegmentMuxer* muxer,
    int32_t track_index,
    const uint8_t* data,
    int32_t size,
    int64_t pts_100ns,
    int32_t is_keyframe,
    char* error_buf,
    int32_t error_buf_size) {
    if (!muxer || track_index < 0 || static_cast<size_t>(track_index) >= muxer->videoTracks.size() ||
        !data || size <= 0) {
        rewind_media::writeError(error_buf, error_buf_size, "Invalid arguments for rewind_muxer_push_video_packet");
        return REWIND_MEDIA_ERR_INVALID_ARG;
    }

    try {
        VideoTrackState& track = *muxer->videoTracks[static_cast<size_t>(track_index)];
        const int64_t pts90k = pts100nsTo90k(pts_100ns);
        const bool keyframe = (is_keyframe != 0);
        std::vector<uint8_t> newExtradata;
        if (keyframe) {
            newExtradata = extractVideoExtradata(track.codec, data, static_cast<size_t>(size));
        }

        std::vector<PendingClosedSegment> closedSegments;
        int32_t status = REWIND_MEDIA_OK;
        bool wroteFrame = false;

        {
            std::lock_guard<std::mutex> lock(track.mutex);
            if (track.finished) {
                rewind_media::writeError(error_buf, error_buf_size, "Cannot push video after rewind_muxer_finish");
                return REWIND_MEDIA_ERR_INVALID_ARG;
            }

            if (track.closingSegment) {
                const bool stalled = (std::chrono::steady_clock::now() - track.closingSegment->closingSince) >=
                    kClosingSegmentAudioStallTimeout;
                if (stalled || allAudioCrossed(*track.closingSegment)) {
                    status = finalizeSegmentLocked(
                        track, track.closingSegment, closedSegments, error_buf, error_buf_size);
                }
            }

            bool readyToWrite = true;
            if (!track.hasEverOpenedSegment) {
                if (!keyframe || newExtradata.empty()) {
                    readyToWrite = false;
                } else {
                    track.extradata = std::move(newExtradata);
                    auto seg0 = openSegmentLocked(
                        track, muxer->audioTracks, track.nextSequence, pts90k, error_buf, error_buf_size);
                    if (!seg0) {
                        status = REWIND_MEDIA_ERR_IO;
                        readyToWrite = false;
                    } else {
                        ++track.nextSequence;
                        track.hasEverOpenedSegment = true;

                        const int64_t minAudio90k = pts90k - kPreKeyframeAudioPreroll90k;
                        for (const PendingAudioPacket& pending : track.preKeyframeAudio) {
                            if (av_compare_ts(
                                    pending.pts48k, AVRational{ 1, static_cast<int>(kAudioTimeBaseDen) },
                                    minAudio90k, AVRational{ 1, static_cast<int>(kVideoTimeBaseDen) }) >= 0) {
                                const int32_t audioStatus = writeAudioPacketToSegment(
                                    *seg0, pending.audioTrackIndex, pending.pts48k, pending.pkt.get(), error_buf, error_buf_size);
                                if (audioStatus != REWIND_MEDIA_OK && status == REWIND_MEDIA_OK) {
                                    status = audioStatus;
                                }
                            }
                        }
                        track.preKeyframeAudio.clear();
                        track.activeSegment = std::move(seg0);
                    }
                }
            } else if (!track.activeSegment) {
                // Recover from an earlier failed rotation open on the next keyframe with valid extradata.
                if (!keyframe) {
                    rewind_media::writeError(error_buf, error_buf_size, "Active segment unavailable after rotation failure; waiting for keyframe");
                    status = REWIND_MEDIA_ERR_IO;
                    readyToWrite = false;
                } else if (newExtradata.empty() && track.extradata.empty()) {
                    rewind_media::writeError(error_buf, error_buf_size, "Cannot reopen segment without valid codec extradata");
                    status = REWIND_MEDIA_ERR_FORMAT;
                    readyToWrite = false;
                } else {
                    if (!newExtradata.empty()) {
                        track.extradata = std::move(newExtradata);
                    }
                    if (track.closingSegment) {
                        const int32_t closePrev = finalizeSegmentLocked(
                            track, track.closingSegment, closedSegments, error_buf, error_buf_size);
                        if (closePrev != REWIND_MEDIA_OK && status == REWIND_MEDIA_OK) {
                            status = closePrev;
                        }
                    }
                    auto recoveredSeg = openSegmentLocked(
                        track, muxer->audioTracks, track.nextSequence, pts90k, error_buf, error_buf_size);
                    if (!recoveredSeg) {
                        status = REWIND_MEDIA_ERR_IO;
                        readyToWrite = false;
                    } else {
                        ++track.nextSequence;
                        track.activeSegment = std::move(recoveredSeg);
                    }
                }
            } else if (keyframe) {
                const bool extradataChanged = !newExtradata.empty() && newExtradata != track.extradata;
                const bool durationReached = (pts90k - track.activeSegment->startPts90k) >= track.segmentDuration90k;

                if (extradataChanged) {
                    track.extradata = std::move(newExtradata);
                }

                if (durationReached || extradataChanged) {
                    if (track.closingSegment) {
                        const int32_t closePrev = finalizeSegmentLocked(
                            track, track.closingSegment, closedSegments, error_buf, error_buf_size);
                        if (closePrev != REWIND_MEDIA_OK && status == REWIND_MEDIA_OK) {
                            status = closePrev;
                        }
                    }

                    track.activeSegment->cutoffPts90k = pts90k;
                    if (pts90k >= track.activeSegment->startPts90k) {
                        track.activeSegment->endPts90k = pts90k;
                    }
                    track.activeSegment->closingSince = std::chrono::steady_clock::now();
                    for (size_t a = 0; a < muxer->audioTracks.size(); ++a) {
                        if (track.hasAudioPts[a] &&
                            av_compare_ts(
                                track.latestAudioPts48k[a], AVRational{ 1, static_cast<int>(kAudioTimeBaseDen) },
                                pts90k, AVRational{ 1, static_cast<int>(kVideoTimeBaseDen) }) >= 0) {
                            track.activeSegment->audioCrossedCutoff[a] = true;
                        }
                    }

                    track.closingSegment = std::move(track.activeSegment);

                    auto nextSeg = openSegmentLocked(
                        track, muxer->audioTracks, track.nextSequence, pts90k, error_buf, error_buf_size);
                    if (!nextSeg) {
                        (void)finalizeSegmentLocked(
                            track, track.closingSegment, closedSegments, error_buf, error_buf_size);
                        status = REWIND_MEDIA_ERR_IO;
                        readyToWrite = false;
                    } else {
                        ++track.nextSequence;
                        track.activeSegment = std::move(nextSeg);

                        if (muxer->audioTracks.empty() || allAudioCrossed(*track.closingSegment)) {
                            const int32_t closeStatus = finalizeSegmentLocked(
                                track, track.closingSegment, closedSegments, error_buf, error_buf_size);
                            if (closeStatus != REWIND_MEDIA_OK && status == REWIND_MEDIA_OK) {
                                status = closeStatus;
                            }
                        }
                    }
                }
            }

            if (readyToWrite && track.activeSegment) {
                rewind_media::AvPacketPtr pkt(av_packet_alloc());
                if (!pkt || av_new_packet(pkt.get(), size) < 0) {
                    rewind_media::writeError(error_buf, error_buf_size, "Failed to allocate video AVPacket");
                    status = REWIND_MEDIA_ERR_INTERNAL;
                } else {
                    std::memcpy(pkt->data, data, static_cast<size_t>(size));
                    int64_t adjustedPts = pts90k;
                    if (track.activeSegment->lastVideoDts90k != AV_NOPTS_VALUE &&
                        adjustedPts <= track.activeSegment->lastVideoDts90k) {
                        adjustedPts = track.activeSegment->lastVideoDts90k + 1;
                    }
                    track.activeSegment->lastVideoDts90k = adjustedPts;

                    pkt->pts = adjustedPts;
                    pkt->dts = adjustedPts;
                    pkt->duration = track.nominalFrameDuration90k;
                    pkt->stream_index = track.activeSegment->videoStreamIndex;
                    if (keyframe) {
                        pkt->flags |= AV_PKT_FLAG_KEY;
                    }

                    const int writeErr = av_interleaved_write_frame(track.activeSegment->fmt.get(), pkt.get());
                    if (writeErr < 0) {
                        rewind_media::writeAvError(error_buf, error_buf_size, "Failed to write video packet to fMP4 segment", writeErr);
                        status = REWIND_MEDIA_ERR_IO;
                    } else {
                        wroteFrame = true;
                        const int64_t end90k = adjustedPts + track.nominalFrameDuration90k;
                        if (end90k > track.activeSegment->endPts90k) {
                            track.activeSegment->endPts90k = end90k;
                        }
                        if (track.activeSegment->fmt->pb &&
                            (keyframe ||
                             track.activeSegment->lastFlushPts90k == AV_NOPTS_VALUE ||
                             adjustedPts - track.activeSegment->lastFlushPts90k >= kFragmentFlushInterval90k)) {
                            avio_flush(track.activeSegment->fmt->pb);
                            track.activeSegment->lastFlushPts90k = adjustedPts;
                        }
                        updateAtomicMaxDouble(
                            muxer->latestMediaSeconds,
                            static_cast<double>(end90k) / static_cast<double>(kVideoTimeBaseDen));
                    }
                }
            }
        }

        if (wroteFrame) {
            muxer->encodedVideoFrames.fetch_add(1, std::memory_order_relaxed);
        }
        muxer->invokeCallbacks(closedSegments);
        return status;
    } catch (const std::bad_alloc&) {
        rewind_media::writeError(error_buf, error_buf_size, "Out of memory in rewind_muxer_push_video_packet");
        return REWIND_MEDIA_ERR_INTERNAL;
    } catch (...) {
        rewind_media::writeError(error_buf, error_buf_size, "Unexpected error in rewind_muxer_push_video_packet");
        return REWIND_MEDIA_ERR_INTERNAL;
    }
}

REWIND_MEDIA_API int32_t rewind_muxer_get_stats(
    RewindSegmentMuxer* muxer,
    RewindMuxerStats* out_stats) {
    if (out_stats) *out_stats = {};
    if (!muxer || !out_stats) {
        return REWIND_MEDIA_ERR_INVALID_ARG;
    }
    out_stats->encoded_video_frames = muxer->encodedVideoFrames.load(std::memory_order_relaxed);
    out_stats->encoded_audio_frames = muxer->encodedAudioFrames.load(std::memory_order_relaxed);
    out_stats->latest_media_seconds = muxer->latestMediaSeconds.load(std::memory_order_relaxed);
    return REWIND_MEDIA_OK;
}

REWIND_MEDIA_API int32_t rewind_muxer_finish(
    RewindSegmentMuxer* muxer,
    char* error_buf,
    int32_t error_buf_size) {
    if (!muxer) {
        rewind_media::writeError(error_buf, error_buf_size, "Null muxer in rewind_muxer_finish");
        return REWIND_MEDIA_ERR_INVALID_ARG;
    }

    try {
        std::vector<uint64_t> expectedTickets;
        {
            std::unique_lock<std::mutex> stateLock(muxer->finishStateMutex);
            muxer->finishStateCv.wait(stateLock, [muxer]() { return !muxer->finishInProgress; });
            if (muxer->finishDone) {
                expectedTickets = muxer->finishExpectedCallbackTickets;
                stateLock.unlock();
                muxer->waitForCallbacks(expectedTickets);
                return REWIND_MEDIA_OK;
            }
            muxer->finishInProgress = true;
        }

        struct FinishScopeGuard {
            RewindSegmentMuxer* self = nullptr;
            bool released = false;
            ~FinishScopeGuard() noexcept {
                if (released) return;
                {
                    std::lock_guard<std::mutex> stateLock(self->finishStateMutex);
                    self->finishInProgress = false;
                }
                self->finishStateCv.notify_all();
            }
        } finishGuard{ muxer };

        std::vector<PendingAudioPacket> flushedPackets;
        std::vector<PendingClosedSegment> audioClosed;
        RewindSegmentMuxer::DeliveryTicket ticket;
        int32_t status = REWIND_MEDIA_OK;

        if (!muxer->audioTracks.empty()) {
            {
                std::lock_guard<std::mutex> lock(muxer->audioMutex);
                if (!muxer->audioFinished) {
                    muxer->audioFinished = true;
                    for (size_t i = 0; i < muxer->audioTracks.size(); ++i) {
                        AudioEncoderTrack& track = *muxer->audioTracks[i];
                        if (!track.flushed) {
                            if (!track.left.empty()) {
                                track.left.resize(static_cast<size_t>(track.frameSize), 0.0f);
                                track.right.resize(static_cast<size_t>(track.frameSize), 0.0f);
                                const int32_t frameStatus = encodeOneAacFrame(
                                    track,
                                    static_cast<int32_t>(i),
                                    track.accumulatorStartPts,
                                    track.left.data(),
                                    track.right.data(),
                                    flushedPackets,
                                    muxer->encodedAudioFrames,
                                    muxer->latestMediaSeconds,
                                    error_buf,
                                    error_buf_size);
                                track.left.clear();
                                track.right.clear();
                                if (frameStatus != REWIND_MEDIA_OK && status == REWIND_MEDIA_OK) {
                                    status = frameStatus;
                                }
                            }
                            const int sendErr = avcodec_send_frame(track.codecCtx.get(), nullptr);
                            if (sendErr < 0 && sendErr != AVERROR_EOF) {
                                if (status == REWIND_MEDIA_OK) {
                                    rewind_media::writeAvError(error_buf, error_buf_size, "AAC flush send_frame failed", sendErr);
                                    status = REWIND_MEDIA_ERR_CODEC;
                                }
                            } else {
                                const int32_t drainStatus = drainEncoderPackets(
                                    track,
                                    static_cast<int32_t>(i),
                                    flushedPackets,
                                    muxer->encodedAudioFrames,
                                    muxer->latestMediaSeconds,
                                    error_buf,
                                    error_buf_size);
                                if (drainStatus != REWIND_MEDIA_OK && status == REWIND_MEDIA_OK) {
                                    status = drainStatus;
                                }
                            }
                            track.flushed = true;
                        }
                    }

                    if (!flushedPackets.empty()) {
                        ticket.self = muxer;
                        ticket.seq = muxer->nextBatchSeq++;
                        ticket.active = true;
                    }
                }
            }

            if (ticket.active) {
                ticket.wait();
                const int32_t deliverStatus = muxer->deliverAudioBatch(flushedPackets, audioClosed, error_buf, error_buf_size);
                if (deliverStatus != REWIND_MEDIA_OK && status == REWIND_MEDIA_OK) {
                    status = deliverStatus;
                }
                ticket.finish();
            }
        }

        std::vector<PendingClosedSegment> finalClosed;
        expectedTickets.resize(muxer->videoTracks.size(), 0);
        for (size_t i = 0; i < muxer->videoTracks.size(); ++i) {
            VideoTrackState& track = *muxer->videoTracks[i];
            std::lock_guard<std::mutex> lock(track.mutex);
            track.finished = true;
            if (track.closingSegment) {
                const int32_t closeStatus = finalizeSegmentLocked(
                    track, track.closingSegment, finalClosed, error_buf, error_buf_size);
                if (closeStatus != REWIND_MEDIA_OK && status == REWIND_MEDIA_OK) {
                    status = closeStatus;
                }
            }
            if (track.activeSegment) {
                const int32_t activeStatus = finalizeSegmentLocked(
                    track, track.activeSegment, finalClosed, error_buf, error_buf_size);
                if (activeStatus != REWIND_MEDIA_OK && status == REWIND_MEDIA_OK) {
                    status = activeStatus;
                }
            }
            track.preKeyframeAudio.clear();
            expectedTickets[i] = track.nextCloseTicket;
        }

        {
            std::lock_guard<std::mutex> stateLock(muxer->finishStateMutex);
            muxer->finishExpectedCallbackTickets = expectedTickets;
            muxer->finishDone = true;
            muxer->finishInProgress = false;
            finishGuard.released = true;
        }
        muxer->finishStateCv.notify_all();

        muxer->invokeCallbacks(audioClosed);
        muxer->invokeCallbacks(finalClosed);
        muxer->waitForCallbacks(expectedTickets);
        return status;
    } catch (const std::bad_alloc&) {
        rewind_media::writeError(error_buf, error_buf_size, "Out of memory in rewind_muxer_finish");
        return REWIND_MEDIA_ERR_INTERNAL;
    } catch (...) {
        rewind_media::writeError(error_buf, error_buf_size, "Unexpected error in rewind_muxer_finish");
        return REWIND_MEDIA_ERR_INTERNAL;
    }
}

REWIND_MEDIA_API void rewind_muxer_close(RewindSegmentMuxer* muxer) {
    delete muxer;
}

} // extern "C"
