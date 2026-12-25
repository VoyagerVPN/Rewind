#include "MediaCore.h"
#include "MediaCoreCommon.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <string>
#include <vector>

namespace {

namespace fs = std::filesystem;

constexpr double kPi = 3.14159265358979323846;

bool fail(const char* message, const char* detail = nullptr) {
    if (detail && detail[0] != '\0') {
        std::fprintf(stderr, "FAIL: %s (%s)\n", message, detail);
    } else {
        std::fprintf(stderr, "FAIL: %s\n", message);
    }
    return false;
}

std::string toUtf8(const fs::path& path) {
    const std::u8string u8 = path.u8string();
    return std::string(reinterpret_cast<const char*>(u8.data()), u8.size());
}

struct ScopedTempDir {
    fs::path dir;
    explicit ScopedTempDir(const std::string& prefix) {
        std::error_code ec;
        const fs::path base = fs::temp_directory_path(ec);
        dir = (ec ? fs::current_path() : base) / (prefix + "-" + std::to_string(GetCurrentProcessId()));
        fs::remove_all(dir, ec);
        fs::create_directories(dir, ec);
    }
    ~ScopedTempDir() {
        std::error_code ec;
        fs::remove_all(dir, ec);
    }
};

struct SegmentMuxer {
    rewind_media::AvFormatOutputPtr fmt;
    int videoStreamIndex = -1;
    std::vector<int> audioStreamIndices;
};

struct FixtureOptions {
    int width = 320;
    int height = 240;
    int fps = 30;
    int gopSize = 30;
    int segmentCount = 3;
    int segmentSeconds = 2;
    int audioTrackCount = 3;
    double baseTimestampSeconds = 0.0;
    bool includePreRollPacket = false;
    bool includeTrailingExtraSeconds = false;
    double audioOffsetSeconds = 0.0;
    bool overlapSegmentDtsJitter = false;
};

bool openSegmentMuxer(
    const fs::path& path,
    const AVCodecContext* vEnc,
    const std::vector<AVCodecContext*>& aEncs,
    SegmentMuxer& out,
    std::string& errorOut) {
    const std::string pathUtf8 = toUtf8(path);
    AVFormatContext* rawOut = nullptr;
    if (avformat_alloc_output_context2(&rawOut, nullptr, "mp4", pathUtf8.c_str()) < 0 || !rawOut) {
        errorOut = "avformat_alloc_output_context2 failed";
        return false;
    }
    out.fmt.reset(rawOut);

    AVStream* vStream = avformat_new_stream(out.fmt.get(), nullptr);
    if (!vStream || avcodec_parameters_from_context(vStream->codecpar, vEnc) < 0) {
        errorOut = "failed to initialize segment video stream";
        return false;
    }
    vStream->time_base = AVRational{1, 90000};
    vStream->avg_frame_rate = vEnc->framerate;
    vStream->r_frame_rate = vEnc->framerate;
    out.videoStreamIndex = vStream->index;

    out.audioStreamIndices.clear();
    for (AVCodecContext* aEnc : aEncs) {
        AVStream* aStream = avformat_new_stream(out.fmt.get(), nullptr);
        if (!aStream || avcodec_parameters_from_context(aStream->codecpar, aEnc) < 0) {
            errorOut = "failed to initialize segment audio stream";
            return false;
        }
        aStream->time_base = aEnc->time_base;
        out.audioStreamIndices.push_back(aStream->index);
    }

    if (!(out.fmt->oformat->flags & AVFMT_NOFILE)) {
        if (avio_open(&out.fmt->pb, pathUtf8.c_str(), AVIO_FLAG_WRITE) < 0) {
            errorOut = "avio_open failed for segment";
            return false;
        }
    }

    // Required alongside frag_discont so libavformat preserves exact 64-bit session timestamps
    // instead of shifting each standalone segment back to zero.
    out.fmt->avoid_negative_ts = AVFMT_AVOID_NEG_TS_DISABLED;

    AVDictionary* rawOpts = nullptr;
    av_dict_set(&rawOpts, "movflags", "frag_keyframe+empty_moov+default_base_moof+frag_discont", 0);
    rewind_media::AvDictionaryPtr opts(rawOpts);
    AVDictionary* optsPass = opts.release();
    const int headerErr = avformat_write_header(out.fmt.get(), &optsPass);
    opts.reset(optsPass);
    if (headerErr < 0) {
        errorOut = "avformat_write_header failed for fMP4 segment";
        return false;
    }
    return true;
}

bool closeSegmentMuxer(SegmentMuxer& seg, std::string& errorOut) {
    if (!seg.fmt) {
        return true;
    }
    if (av_write_trailer(seg.fmt.get()) < 0) {
        errorOut = "av_write_trailer failed for fMP4 segment";
        return false;
    }
    if (seg.fmt->pb && !(seg.fmt->oformat->flags & AVFMT_NOFILE)) {
        if (avio_closep(&seg.fmt->pb) < 0) {
            errorOut = "avio_closep failed for fMP4 segment";
            return false;
        }
    }
    seg.fmt.reset();
    return true;
}

void fillVideoPattern(AVFrame* frame, int frameIndex) {
    const int w = frame->width;
    const int h = frame->height;
    for (int y = 0; y < h; ++y) {
        uint8_t* row = frame->data[0] + y * frame->linesize[0];
        for (int x = 0; x < w; ++x) {
            row[x] = static_cast<uint8_t>((x + y + frameIndex * 7) & 0xFF);
        }
    }
    for (int y = 0; y < h / 2; ++y) {
        uint8_t* uRow = frame->data[1] + y * frame->linesize[1];
        uint8_t* vRow = frame->data[2] + y * frame->linesize[2];
        for (int x = 0; x < w / 2; ++x) {
            uRow[x] = static_cast<uint8_t>(128 + ((x + frameIndex) % 32) - 16);
            vRow[x] = static_cast<uint8_t>(128 + ((y + frameIndex) % 32) - 16);
        }
    }
}

bool writePacketToSegment(
    SegmentMuxer& seg,
    int targetStreamIdx,
    const AVPacket* srcPkt,
    AVRational srcTimeBase,
    int64_t ptsOffsetInSrcTb,
    bool forceKeyframe,
    std::string& errorOut) {
    rewind_media::AvPacketPtr copy(av_packet_clone(srcPkt));
    if (!copy) {
        errorOut = "av_packet_clone failed";
        return false;
    }
    if (copy->pts != AV_NOPTS_VALUE) copy->pts += ptsOffsetInSrcTb;
    if (copy->dts != AV_NOPTS_VALUE) copy->dts += ptsOffsetInSrcTb;
    if (forceKeyframe) copy->flags |= AV_PKT_FLAG_KEY;
    AVStream* dstStream = seg.fmt->streams[targetStreamIdx];
    av_packet_rescale_ts(copy.get(), srcTimeBase, dstStream->time_base);
    copy->stream_index = targetStreamIdx;
    copy->pos = -1;
    if (av_interleaved_write_frame(seg.fmt.get(), copy.get()) < 0) {
        errorOut = "av_interleaved_write_frame failed for fMP4 segment";
        return false;
    }
    return true;
}

bool generateMultiSegmentFmp4Fixture(
    const fs::path& dir,
    const std::string& prefix,
    const FixtureOptions& options,
    std::vector<fs::path>& outPaths,
    std::string& errorOut) {
    outPaths.clear();

    const AVCodec* videoCodec = avcodec_find_encoder_by_name("libopenh264");
    if (!videoCodec) {
        errorOut = "libopenh264 encoder is unavailable in LGPL FFmpeg SDK";
        return false;
    }
    const AVCodec* audioCodec = avcodec_find_encoder(AV_CODEC_ID_AAC);
    if (!audioCodec) {
        errorOut = "native AAC encoder is unavailable in LGPL FFmpeg SDK";
        return false;
    }

    rewind_media::AvCodecContextPtr vEnc(avcodec_alloc_context3(videoCodec));
    if (!vEnc) {
        errorOut = "avcodec_alloc_context3 failed for video";
        return false;
    }
    vEnc->width = options.width;
    vEnc->height = options.height;
    vEnc->pix_fmt = AV_PIX_FMT_YUV420P;
    vEnc->time_base = AVRational{1, options.fps};
    vEnc->framerate = AVRational{options.fps, 1};
    vEnc->gop_size = options.gopSize;
    vEnc->max_b_frames = 0;
    vEnc->bit_rate = 500000;
    vEnc->color_primaries = AVCOL_PRI_BT709;
    vEnc->color_trc = AVCOL_TRC_BT709;
    vEnc->colorspace = AVCOL_SPC_BT709;
    vEnc->color_range = AVCOL_RANGE_MPEG;
    vEnc->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
    if (avcodec_open2(vEnc.get(), videoCodec, nullptr) < 0) {
        errorOut = "avcodec_open2 failed for libopenh264";
        return false;
    }

    std::vector<rewind_media::AvCodecContextPtr> aEncOwners;
    std::vector<AVCodecContext*> aEncPtrs;
    for (int t = 0; t < options.audioTrackCount; ++t) {
        rewind_media::AvCodecContextPtr aEnc(avcodec_alloc_context3(audioCodec));
        if (!aEnc) {
            errorOut = "avcodec_alloc_context3 failed for audio";
            return false;
        }
        aEnc->sample_rate = REWIND_AUDIO_SAMPLE_RATE;
        av_channel_layout_default(&aEnc->ch_layout, 2);
        aEnc->sample_fmt = AV_SAMPLE_FMT_FLTP;
        aEnc->bit_rate = 128000;
        aEnc->time_base = AVRational{1, REWIND_AUDIO_SAMPLE_RATE};
        aEnc->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
        if (avcodec_open2(aEnc.get(), audioCodec, nullptr) < 0) {
            errorOut = "avcodec_open2 failed for AAC";
            return false;
        }
        aEncPtrs.push_back(aEnc.get());
        aEncOwners.push_back(std::move(aEnc));
    }

    const int extraSeconds = options.includeTrailingExtraSeconds ? 1 : 0;
    const int totalSeconds = options.segmentCount * options.segmentSeconds + extraSeconds;
    const int totalVideoFrames = totalSeconds * options.fps;
    const int64_t totalAudioSamples = static_cast<int64_t>(totalSeconds) * REWIND_AUDIO_SAMPLE_RATE;

    // Encode all video packets first so segments share one continuous GOP stream.
    struct EncodedPacket {
        int streamKind = 0; // 0 = video, 1+ = audio track index
        rewind_media::AvPacketPtr pkt;
        double startSeconds = 0.0;
    };
    std::vector<EncodedPacket> videoPackets;
    rewind_media::AvFramePtr vFrame(av_frame_alloc());
    rewind_media::AvPacketPtr pkt(av_packet_alloc());
    if (!vFrame || !pkt) {
        errorOut = "allocation failed";
        return false;
    }
    vFrame->format = vEnc->pix_fmt;
    vFrame->width = vEnc->width;
    vFrame->height = vEnc->height;
    if (av_frame_get_buffer(vFrame.get(), 0) < 0) {
        errorOut = "av_frame_get_buffer failed";
        return false;
    }

    auto drainVideo = [&]() -> bool {
        while (true) {
            const int err = avcodec_receive_packet(vEnc.get(), pkt.get());
            if (err == AVERROR(EAGAIN) || err == AVERROR_EOF) {
                return true;
            }
            if (err < 0) {
                errorOut = "video avcodec_receive_packet failed";
                return false;
            }
            EncodedPacket ep;
            ep.streamKind = 0;
            ep.pkt.reset(av_packet_clone(pkt.get()));
            ep.startSeconds = static_cast<double>(pkt->pts) * av_q2d(vEnc->time_base);
            av_packet_unref(pkt.get());
            if (!ep.pkt) {
                errorOut = "av_packet_clone failed";
                return false;
            }
            videoPackets.push_back(std::move(ep));
        }
    };

    const int preRollFrames = options.includePreRollPacket ? 1 : 0;
    for (int f = -preRollFrames; f < totalVideoFrames; ++f) {
        if (av_frame_make_writable(vFrame.get()) < 0) {
            errorOut = "av_frame_make_writable failed";
            return false;
        }
        fillVideoPattern(vFrame.get(), f + preRollFrames);
        vFrame->pts = f;
        if (f >= 0 && (f % options.gopSize == 0)) {
            vFrame->pict_type = AV_PICTURE_TYPE_I;
            vFrame->flags |= AV_FRAME_FLAG_KEY;
        } else {
            vFrame->pict_type = AV_PICTURE_TYPE_NONE;
            vFrame->flags &= ~AV_FRAME_FLAG_KEY;
        }
        if (avcodec_send_frame(vEnc.get(), vFrame.get()) < 0 || !drainVideo()) {
            return false;
        }
    }
    if (avcodec_send_frame(vEnc.get(), nullptr) < 0 || !drainVideo()) {
        return false;
    }

    // Encode continuous audio packets per track (track 0 = 440 Hz, track 1 = 880 Hz, track 2 = silence).
    std::vector<std::vector<EncodedPacket>> audioPackets(static_cast<size_t>(options.audioTrackCount));
    constexpr double kTrackFreqs[3] = {440.0, 880.0, 0.0};
    for (int t = 0; t < options.audioTrackCount; ++t) {
        AVCodecContext* aEnc = aEncPtrs[static_cast<size_t>(t)];
        const int frameSize = aEnc->frame_size > 0 ? aEnc->frame_size : 1024;
        const double freq = t < 3 ? kTrackFreqs[t] : 0.0;
        rewind_media::AvFramePtr aFrame(av_frame_alloc());
        if (!aFrame) {
            errorOut = "audio frame allocation failed";
            return false;
        }
        aFrame->format = aEnc->sample_fmt;
        aFrame->sample_rate = aEnc->sample_rate;
        av_channel_layout_copy(&aFrame->ch_layout, &aEnc->ch_layout);
        aFrame->nb_samples = frameSize;
        if (av_frame_get_buffer(aFrame.get(), 0) < 0) {
            errorOut = "audio av_frame_get_buffer failed";
            return false;
        }

        auto drainAudio = [&]() -> bool {
            while (true) {
                const int err = avcodec_receive_packet(aEnc, pkt.get());
                if (err == AVERROR(EAGAIN) || err == AVERROR_EOF) {
                    return true;
                }
                if (err < 0) {
                    errorOut = "audio avcodec_receive_packet failed";
                    return false;
                }
                EncodedPacket ep;
                ep.streamKind = 1 + t;
                ep.pkt.reset(av_packet_clone(pkt.get()));
                ep.startSeconds = static_cast<double>(pkt->pts) * av_q2d(aEnc->time_base) + options.audioOffsetSeconds;
                av_packet_unref(pkt.get());
                if (!ep.pkt) {
                    errorOut = "av_packet_clone failed";
                    return false;
                }
                audioPackets[static_cast<size_t>(t)].push_back(std::move(ep));
            }
        };

        int64_t sampleCursor = 0;
        while (sampleCursor < totalAudioSamples) {
            if (av_frame_make_writable(aFrame.get()) < 0) {
                errorOut = "audio av_frame_make_writable failed";
                return false;
            }
            const int count = static_cast<int>((std::min)(static_cast<int64_t>(frameSize), totalAudioSamples - sampleCursor));
            aFrame->nb_samples = count;
            aFrame->pts = sampleCursor;
            auto* left = reinterpret_cast<float*>(aFrame->data[0]);
            auto* right = reinterpret_cast<float*>(aFrame->data[1]);
            for (int i = 0; i < count; ++i) {
                const double tSec = static_cast<double>(sampleCursor + i) / static_cast<double>(REWIND_AUDIO_SAMPLE_RATE);
                const float sample = freq > 0.0 ? static_cast<float>(0.35 * std::sin(2.0 * kPi * freq * tSec)) : 0.0f;
                left[i] = sample;
                right[i] = sample;
            }
            if (avcodec_send_frame(aEnc, aFrame.get()) < 0 || !drainAudio()) {
                return false;
            }
            sampleCursor += count;
        }
        if (avcodec_send_frame(aEnc, nullptr) < 0 || !drainAudio()) {
            return false;
        }
    }

    const int64_t baseVideoOffset = static_cast<int64_t>(std::llround(options.baseTimestampSeconds * options.fps));
    const int64_t baseAudioOffset = static_cast<int64_t>(std::llround(
        (options.baseTimestampSeconds + options.audioOffsetSeconds) * REWIND_AUDIO_SAMPLE_RATE));

    for (int s = 0; s < options.segmentCount; ++s) {
        const fs::path segPath = dir / (prefix + "-part" + std::to_string(s) + ".mp4");
        SegmentMuxer seg;
        if (!openSegmentMuxer(segPath, vEnc.get(), aEncPtrs, seg, errorOut)) {
            return false;
        }

        const double segStart = static_cast<double>(s * options.segmentSeconds);
        const double segEnd = (s == options.segmentCount - 1)
            ? static_cast<double>(totalSeconds) + 10.0
            : static_cast<double>((s + 1) * options.segmentSeconds);

        bool firstVideoInSeg = true;
        for (const EncodedPacket& ep : videoPackets) {
            const bool inSeg = (s == 0 && ep.startSeconds < 0.0) ||
                               (ep.startSeconds >= segStart - 1e-6 && ep.startSeconds < segEnd - 1e-6);
            if (!inSeg) continue;
            // On segment 1+, optionally introduce a negative DTS jitter on the first packet
            // to verify monotonic DTS enforcement across segment boundaries.
            int64_t jitter = 0;
            if (options.overlapSegmentDtsJitter && s > 0 && firstVideoInSeg) {
                jitter = -2;
            }
            if (!writePacketToSegment(seg, seg.videoStreamIndex, ep.pkt.get(), vEnc->time_base, baseVideoOffset + jitter, firstVideoInSeg && ep.startSeconds >= 0.0, errorOut)) {
                return false;
            }
            firstVideoInSeg = false;
        }

        // On >27h timestamp test with pre-roll enabled, also inject one pre-roll audio packet
        // before the session origin so we verify normalized PTS < 0 packets are dropped.
        if (options.includePreRollPacket && s == 0 && options.audioTrackCount > 0 && !audioPackets[0].empty()) {
            const int64_t preRollAudioOffset = static_cast<int64_t>(std::llround(
                (options.baseTimestampSeconds - 0.1) * REWIND_AUDIO_SAMPLE_RATE));
            if (!writePacketToSegment(seg, seg.audioStreamIndices[0], audioPackets[0][0].pkt.get(), aEncPtrs[0]->time_base, preRollAudioOffset, false, errorOut)) {
                return false;
            }
        }

        for (int t = 0; t < options.audioTrackCount; ++t) {
            for (const EncodedPacket& ep : audioPackets[static_cast<size_t>(t)]) {
                const bool inSeg = (s == 0 && ep.startSeconds < 0.0) ||
                                   (ep.startSeconds >= segStart - 1e-6 && ep.startSeconds < segEnd - 1e-6);
                if (!inSeg) continue;
                if (!writePacketToSegment(seg, seg.audioStreamIndices[static_cast<size_t>(t)], ep.pkt.get(), aEncPtrs[static_cast<size_t>(t)]->time_base, baseAudioOffset, false, errorOut)) {
                    return false;
                }
            }
        }

        if (!closeSegmentMuxer(seg, errorOut)) {
            return false;
        }
        outPaths.push_back(segPath);
    }

    return true;
}

std::vector<uint8_t> readWholeFile(const fs::path& path) {
    std::ifstream in(path, std::ios::binary | std::ios::ate);
    if (!in) return {};
    const std::streamoff size = in.tellg();
    if (size <= 0) return {};
    std::vector<uint8_t> data(static_cast<size_t>(size));
    in.seekg(0, std::ios::beg);
    in.read(reinterpret_cast<char*>(data.data()), size);
    if (!in) return {};
    return data;
}

uint32_t readBe32(const uint8_t* p) noexcept {
    return (static_cast<uint32_t>(p[0]) << 24) |
           (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8) |
           static_cast<uint32_t>(p[3]);
}

uint64_t readBe64(const uint8_t* p) noexcept {
    return (static_cast<uint64_t>(readBe32(p)) << 32) | static_cast<uint64_t>(readBe32(p + 4));
}

constexpr uint32_t fourcc(char a, char b, char c, char d) noexcept {
    return (static_cast<uint32_t>(static_cast<uint8_t>(a)) << 24) |
           (static_cast<uint32_t>(static_cast<uint8_t>(b)) << 16) |
           (static_cast<uint32_t>(static_cast<uint8_t>(c)) << 8) |
           static_cast<uint32_t>(static_cast<uint8_t>(d));
}

bool findMp4Box(
    const std::vector<uint8_t>& buf,
    size_t start,
    size_t end,
    uint32_t wanted,
    size_t& outContent,
    size_t& outEnd,
    size_t* outOffset = nullptr) noexcept {
    size_t pos = start;
    while (end - pos >= 8) {
        uint64_t size = readBe32(buf.data() + pos);
        const uint32_t type = readBe32(buf.data() + pos + 4);
        size_t headerLen = 8;
        if (size == 1) {
            if (end - pos < 16) return false;
            size = readBe64(buf.data() + pos + 8);
            headerLen = 16;
        } else if (size == 0) {
            size = end - pos;
        }
        if (size < headerLen || size > end - pos) return false;
        const size_t next = pos + static_cast<size_t>(size);
        if (type == wanted) {
            if (outOffset) *outOffset = pos;
            outContent = pos + headerLen;
            outEnd = next;
            return true;
        }
        pos = next;
    }
    return false;
}

bool readMp4CommentBox(const fs::path& path, std::string& outComment) {
    outComment.clear();
    const std::vector<uint8_t> buf = readWholeFile(path);
    if (buf.empty()) return false;

    struct Step {
        uint32_t type;
        size_t skip;
    };
    const Step steps[] = {
        {fourcc('m', 'o', 'o', 'v'), 0},
        {fourcc('u', 'd', 't', 'a'), 0},
        {fourcc('m', 'e', 't', 'a'), 0},
        {fourcc('i', 'l', 's', 't'), 4},
        {0xa9636d74u, 0}, // ©cmt
        {fourcc('d', 'a', 't', 'a'), 0},
    };
    size_t content = 0;
    size_t end = buf.size();
    for (const Step& step : steps) {
        if (content + step.skip > end) return false;
        if (!findMp4Box(buf, content + step.skip, end, step.type, content, end)) return false;
    }
    if (end - content < 8) return false;
    if (readBe32(buf.data() + content) != 1) return false;
    outComment.assign(reinterpret_cast<const char*>(buf.data() + content + 8), end - content - 8);
    return true;
}

bool verifyMoovBeforeMdat(const fs::path& path) {
    const std::vector<uint8_t> buf = readWholeFile(path);
    if (buf.empty()) return false;
    size_t moovOff = 0, moovContent = 0, moovEnd = 0;
    size_t mdatOff = 0, mdatContent = 0, mdatEnd = 0;
    if (!findMp4Box(buf, 0, buf.size(), fourcc('m', 'o', 'o', 'v'), moovContent, moovEnd, &moovOff)) return false;
    if (!findMp4Box(buf, 0, buf.size(), fourcc('m', 'd', 'a', 't'), mdatContent, mdatEnd, &mdatOff)) return false;
    return moovOff < mdatOff;
}

bool verifyAudioTrackContinuity(
    const fs::path& mp4Path,
    int audioStreamOrdinal,
    double expectedFreqHz,
    bool expectSilent,
    double expectedDurationSeconds,
    std::string& errorOut) {
    const std::string pathUtf8 = toUtf8(mp4Path);
    AVFormatContext* rawFmt = nullptr;
    if (avformat_open_input(&rawFmt, pathUtf8.c_str(), nullptr, nullptr) < 0 || !rawFmt) {
        errorOut = "failed to open output MP4 for audio verification";
        return false;
    }
    rewind_media::AvFormatInputPtr fmt(rawFmt);
    if (avformat_find_stream_info(fmt.get(), nullptr) < 0) {
        errorOut = "avformat_find_stream_info failed during audio verification";
        return false;
    }

    int targetStreamIdx = -1;
    int seenAudio = 0;
    for (unsigned int i = 0; i < fmt->nb_streams; ++i) {
        if (fmt->streams[i]->codecpar->codec_type == AVMEDIA_TYPE_AUDIO) {
            if (seenAudio == audioStreamOrdinal) {
                targetStreamIdx = static_cast<int>(i);
                break;
            }
            ++seenAudio;
        }
    }
    if (targetStreamIdx < 0) {
        errorOut = "missing expected audio stream";
        return false;
    }

    const AVStream* stream = fmt->streams[targetStreamIdx];
    const AVCodec* decoder = avcodec_find_decoder(stream->codecpar->codec_id);
    if (!decoder) {
        errorOut = "missing AAC decoder";
        return false;
    }
    rewind_media::AvCodecContextPtr dec(avcodec_alloc_context3(decoder));
    if (!dec || avcodec_parameters_to_context(dec.get(), stream->codecpar) < 0 || avcodec_open2(dec.get(), decoder, nullptr) < 0) {
        errorOut = "failed to open audio decoder";
        return false;
    }

    rewind_media::AvPacketPtr pkt(av_packet_alloc());
    rewind_media::AvFramePtr frame(av_frame_alloc());
    if (!pkt || !frame) {
        errorOut = "alloc failed";
        return false;
    }

    std::vector<float> samples;
    samples.reserve(static_cast<size_t>(expectedDurationSeconds * REWIND_AUDIO_SAMPLE_RATE + 8192));

    auto drain = [&]() {
        while (avcodec_receive_frame(dec.get(), frame.get()) == 0) {
            const auto* ch0 = reinterpret_cast<const float*>(frame->data[0]);
            for (int i = 0; i < frame->nb_samples; ++i) {
                samples.push_back(ch0[i]);
            }
            av_frame_unref(frame.get());
        }
    };

    while (av_read_frame(fmt.get(), pkt.get()) >= 0) {
        if (pkt->stream_index == targetStreamIdx) {
            if (avcodec_send_packet(dec.get(), pkt.get()) >= 0) {
                drain();
            }
        }
        av_packet_unref(pkt.get());
    }
    avcodec_send_packet(dec.get(), nullptr);
    drain();

    const double decodedSeconds = static_cast<double>(samples.size()) / static_cast<double>(REWIND_AUDIO_SAMPLE_RATE);
    if (std::fabs(decodedSeconds - expectedDurationSeconds) > 0.25) {
        errorOut = "decoded audio duration drifted from expected: " + std::to_string(decodedSeconds);
        return false;
    }

    if (expectSilent) {
        float maxAbs = 0.0f;
        for (float s : samples) {
            maxAbs = (std::max)(maxAbs, std::fabs(s));
        }
        if (maxAbs > 1e-3f) {
            errorOut = "silent audio track contained unexpected signal: " + std::to_string(maxAbs);
            return false;
        }
        return true;
    }

    // Ignore first/last 200ms (AAC encoder priming/tail fade), then verify zero clicks/gaps across
    // the entire interior including both 2.0s and 4.0s segment boundaries.
    const size_t skip = static_cast<size_t>(0.2 * REWIND_AUDIO_SAMPLE_RATE);
    if (samples.size() <= skip * 2 + 1024) {
        errorOut = "too few decoded samples";
        return false;
    }
    const double maxExpectedStep = 0.35 * (2.0 * kPi * expectedFreqHz / static_cast<double>(REWIND_AUDIO_SAMPLE_RATE));
    // Allow modest headroom for AAC lossy quantization while still rejecting clicks/phase jumps/dropouts.
    const double clickThreshold = maxExpectedStep * 2.5 + 0.03;
    double maxObservedStep = 0.0;
    double rmsSum = 0.0;
    size_t count = 0;
    for (size_t i = skip + 1; i < samples.size() - skip; ++i) {
        const double diff = std::fabs(static_cast<double>(samples[i]) - static_cast<double>(samples[i - 1]));
        if (diff > maxObservedStep) {
            maxObservedStep = diff;
        }
        rmsSum += static_cast<double>(samples[i]) * static_cast<double>(samples[i]);
        ++count;
    }
    const double rms = std::sqrt(rmsSum / static_cast<double>(count));
    if (rms < 0.15) {
        errorOut = "tone track RMS too low (possible gap): " + std::to_string(rms);
        return false;
    }
    if (maxObservedStep > clickThreshold) {
        errorOut = "detected discontinuity/click in audio track: maxStep=" + std::to_string(maxObservedStep) +
                   " threshold=" + std::to_string(clickThreshold);
        return false;
    }
    return true;
}

bool testInputValidation(const fs::path& dir) {
    char err[512] = {};
    RewindRemuxResult res{};
    const fs::path validOut = dir / "invalid-out.mp4";
    const std::string outUtf8 = toUtf8(validOut);
    const fs::path missingSeg = dir / "does-not-exist.mp4";
    const std::string missingUtf8 = toUtf8(missingSeg);
    const char* missingArr[] = {missingUtf8.c_str()};
    const char* emptyArr[] = {""};

    if (rewind_remux_segments(missingArr, 1, outUtf8.c_str(), 2.0, nullptr, nullptr, 0, 0, nullptr, err, sizeof(err)) != REWIND_MEDIA_ERR_INVALID_ARG) {
        return fail("expected INVALID_ARG for null out_result");
    }
    if (rewind_remux_segments(nullptr, 0, outUtf8.c_str(), 2.0, nullptr, nullptr, 0, 0, &res, err, sizeof(err)) != REWIND_MEDIA_ERR_INVALID_ARG) {
        return fail("expected INVALID_ARG for zero segment_count");
    }
    if (rewind_remux_segments(emptyArr, 1, outUtf8.c_str(), 2.0, nullptr, nullptr, 0, 0, &res, err, sizeof(err)) != REWIND_MEDIA_ERR_INVALID_ARG) {
        return fail("expected INVALID_ARG for empty segment path");
    }
    if (rewind_remux_segments(missingArr, 1, "", 2.0, nullptr, nullptr, 0, 0, &res, err, sizeof(err)) != REWIND_MEDIA_ERR_INVALID_ARG) {
        return fail("expected INVALID_ARG for empty destination path");
    }
    if (rewind_remux_segments(missingArr, 1, outUtf8.c_str(), 0.0, nullptr, nullptr, 0, 0, &res, err, sizeof(err)) != REWIND_MEDIA_ERR_INVALID_ARG) {
        return fail("expected INVALID_ARG for zero duration");
    }
    if (rewind_remux_segments(missingArr, 1, outUtf8.c_str(), std::numeric_limits<double>::quiet_NaN(), nullptr, nullptr, 0, 0, &res, err, sizeof(err)) != REWIND_MEDIA_ERR_INVALID_ARG) {
        return fail("expected INVALID_ARG for NaN duration");
    }
    if (rewind_remux_segments(missingArr, 1, outUtf8.c_str(), std::numeric_limits<double>::infinity(), nullptr, nullptr, 0, 0, &res, err, sizeof(err)) != REWIND_MEDIA_ERR_INVALID_ARG) {
        return fail("expected INVALID_ARG for Inf duration");
    }
    if (rewind_remux_segments(missingArr, 1, outUtf8.c_str(), 2.0, nullptr, nullptr, 1, 0, &res, err, sizeof(err)) != REWIND_MEDIA_ERR_INVALID_ARG) {
        return fail("expected INVALID_ARG for null audio_track_names with audio_track_count > 0");
    }
    if (rewind_remux_segments(missingArr, 1, outUtf8.c_str(), 2.0, nullptr, nullptr, 0, -1, &res, err, sizeof(err)) != REWIND_MEDIA_ERR_INVALID_ARG) {
        return fail("expected INVALID_ARG for negative reserve_moov_bytes");
    }
    if (rewind_remux_segments(missingArr, 1, outUtf8.c_str(), 2.0, nullptr, nullptr, 0, 0, &res, err, sizeof(err)) != REWIND_MEDIA_ERR_IO) {
        return fail("expected IO error for missing segment file");
    }
    return true;
}

bool testThreeSegmentsMetadataAndAudioContinuity(const fs::path& dir, const std::vector<fs::path>& segments) {
    std::vector<std::string> segUtf8s;
    std::vector<const char*> segPtrs;
    int64_t expectedInputBytes = 0;
    for (const fs::path& p : segments) {
        segUtf8s.push_back(toUtf8(p));
        expectedInputBytes += static_cast<int64_t>(fs::file_size(p));
    }
    for (const std::string& s : segUtf8s) segPtrs.push_back(s.c_str());

    const fs::path dest = dir / L"реплей-3seg.mp4";
    const std::string destUtf8 = toUtf8(dest);
    const char* comment = "Rewind/1:{\"Width\":320,\"Height\":240,\"Fps\":30,\"HasSystemAudio\":true,\"AudioSources\":[\"system\",\"discord\",\"microphone\"],\"EventId\":\"test-evt-1\"}";
    const char* trackNames[] = {"system", "discord", "microphone"};

    char err[512] = {};
    RewindRemuxResult res{};
    const int32_t status = rewind_remux_segments(
        segPtrs.data(),
        static_cast<int32_t>(segPtrs.size()),
        destUtf8.c_str(),
        6.0,
        comment,
        trackNames,
        3,
        256 * 1024,
        &res,
        err,
        sizeof(err));
    if (status != REWIND_MEDIA_OK) {
        return fail("3-segment remux failed", err);
    }

    if (res.width != 320 || res.height != 240) {
        return fail("unexpected video dimensions");
    }
    if (res.audio_stream_count != 3) {
        return fail("unexpected audio stream count");
    }
    if (std::fabs(res.duration_seconds - 6.0) > 0.25) {
        char detail[128] = {};
        std::snprintf(detail, sizeof(detail), "got=%.6f expected=6.0", res.duration_seconds);
        return fail("unexpected output duration", detail);
    }
    if (std::fabs(res.avg_fps - 30.0) > 0.5) {
        char detail[128] = {};
        std::snprintf(detail, sizeof(detail), "got=%.6f expected=30.0", res.avg_fps);
        return fail("unexpected avg_fps", detail);
    }
    if (res.input_bytes != expectedInputBytes) {
        return fail("input_bytes mismatch");
    }
    if (res.output_bytes != static_cast<int64_t>(fs::file_size(dest)) || res.output_bytes <= 0) {
        return fail("output_bytes mismatch");
    }
    if (res.header_reserved != 1) {
        return fail("expected header_reserved == 1 when reserve_moov_bytes is sufficient");
    }
    if (!verifyMoovBeforeMdat(dest)) {
        return fail("expected moov atom before mdat atom when header is reserved");
    }

    // Verify comment box directly at moov/udta/meta/ilst/©cmt/data (same path ReplayMetadata.cs reads).
    std::string rawComment;
    if (!readMp4CommentBox(dest, rawComment) || rawComment != comment) {
        return fail("MP4 ©cmt box mismatch", rawComment.c_str());
    }

    // Verify libavformat metadata, track names, extradata, and color metadata preservation.
    AVFormatContext* rawVerify = nullptr;
    if (avformat_open_input(&rawVerify, destUtf8.c_str(), nullptr, nullptr) < 0 || !rawVerify) {
        return fail("failed to reopen output MP4 for metadata check");
    }
    rewind_media::AvFormatInputPtr verify(rawVerify);
    if (avformat_find_stream_info(verify.get(), nullptr) < 0) {
        return fail("avformat_find_stream_info failed on metadata check");
    }
    const AVDictionaryEntry* commentEntry = av_dict_get(verify->metadata, "comment", nullptr, 0);
    if (!commentEntry || !commentEntry->value || std::strcmp(commentEntry->value, comment) != 0) {
        return fail("libavformat comment metadata mismatch");
    }

    int audioSeen = 0;
    bool videoChecked = false;
    for (unsigned int i = 0; i < verify->nb_streams; ++i) {
        const AVStream* st = verify->streams[i];
        if (st->codecpar->codec_type == AVMEDIA_TYPE_VIDEO) {
            videoChecked = true;
            if (!st->codecpar->extradata || st->codecpar->extradata_size <= 0) {
                return fail("output video stream lost avcC extradata");
            }
            if (st->codecpar->color_primaries != AVCOL_PRI_BT709 ||
                st->codecpar->color_trc != AVCOL_TRC_BT709 ||
                st->codecpar->color_space != AVCOL_SPC_BT709) {
                return fail("output video stream lost color metadata");
            }
        } else if (st->codecpar->codec_type == AVMEDIA_TYPE_AUDIO) {
            const AVDictionaryEntry* handler = av_dict_get(st->metadata, "handler_name", nullptr, 0);
            if (!handler || !handler->value || std::strcmp(handler->value, trackNames[audioSeen]) != 0) {
                return fail("audio stream handler_name mismatch", handler ? handler->value : "(null)");
            }
            ++audioSeen;
        }
    }
    if (!videoChecked || audioSeen != 3) {
        return fail("expected 1 video stream and 3 audio streams in metadata check");
    }
    verify.reset();

    std::string audioErr;
    if (!verifyAudioTrackContinuity(dest, 0, 440.0, false, 6.0, audioErr)) {
        return fail("audio track 0 continuity check failed", audioErr.c_str());
    }
    if (!verifyAudioTrackContinuity(dest, 1, 880.0, false, 6.0, audioErr)) {
        return fail("audio track 1 continuity check failed", audioErr.c_str());
    }
    if (!verifyAudioTrackContinuity(dest, 2, 0.0, true, 6.0, audioErr)) {
        return fail("audio track 2 silence check failed", audioErr.c_str());
    }

    return true;
}

bool testMoovFallbackAndZeroReserve(const fs::path& dir, const std::vector<fs::path>& segments) {
    std::vector<std::string> segUtf8s;
    std::vector<const char*> segPtrs;
    for (const fs::path& p : segments) segUtf8s.push_back(toUtf8(p));
    for (const std::string& s : segUtf8s) segPtrs.push_back(s.c_str());

    const fs::path destFallback = dir / "fallback-moov.mp4";
    const std::string destFallbackUtf8 = toUtf8(destFallback);
    const char* trackNames[] = {"system", "discord", "microphone"};
    char err[512] = {};
    RewindRemuxResult res{};
    const int32_t status = rewind_remux_segments(
        segPtrs.data(),
        static_cast<int32_t>(segPtrs.size()),
        destFallbackUtf8.c_str(),
        6.0,
        "Rewind/1:{\"Width\":320,\"Height\":240}",
        trackNames,
        3,
        256,
        &res,
        err,
        sizeof(err));
    if (status != REWIND_MEDIA_OK) {
        return fail("reserve_moov_bytes=256 fallback remux failed", err);
    }
    if (res.header_reserved != 0) {
        return fail("expected header_reserved == 0 after fallback to +faststart");
    }
    if (res.audio_stream_count != 3 || std::fabs(res.duration_seconds - 6.0) > 0.25) {
        char detail[128] = {};
        std::snprintf(detail, sizeof(detail), "audio=%d dur=%.6f", res.audio_stream_count, res.duration_seconds);
        return fail("unexpected metadata after moov fallback", detail);
    }
    if (!verifyMoovBeforeMdat(destFallback)) {
        return fail("expected moov before mdat after +faststart fallback");
    }

    const fs::path destZero = dir / "zero-reserve.mp4";
    const std::string destZeroUtf8 = toUtf8(destZero);
    RewindRemuxResult resZero{};
    if (rewind_remux_segments(
            segPtrs.data(),
            static_cast<int32_t>(segPtrs.size()),
            destZeroUtf8.c_str(),
            6.0,
            nullptr,
            trackNames,
            3,
            0,
            &resZero,
            err,
            sizeof(err)) != REWIND_MEDIA_OK) {
        return fail("reserve_moov_bytes=0 remux failed", err);
    }
    if (resZero.header_reserved != 0 || !verifyMoovBeforeMdat(destZero)) {
        return fail("expected header_reserved == 0 and faststart layout for reserve=0");
    }
    return true;
}

bool testLargeTimestampNormalizationAndDtsJitter(const fs::path& dir) {
    FixtureOptions opts;
    opts.segmentCount = 3;
    opts.segmentSeconds = 2;
    opts.audioTrackCount = 2;
    opts.baseTimestampSeconds = 100000.0; // > 27 hours
    opts.includePreRollPacket = true;
    opts.includeTrailingExtraSeconds = true;
    opts.audioOffsetSeconds = 0.05; // 50 ms A/V offset to confirm preservation
    opts.overlapSegmentDtsJitter = true;

    std::vector<fs::path> segs;
    std::string genErr;
    if (!generateMultiSegmentFmp4Fixture(dir, "longts", opts, segs, genErr)) {
        return fail("failed to generate >27h fixture", genErr.c_str());
    }

    std::vector<std::string> segUtf8s;
    std::vector<const char*> segPtrs;
    for (const fs::path& p : segs) segUtf8s.push_back(toUtf8(p));
    for (const std::string& s : segUtf8s) segPtrs.push_back(s.c_str());

    const fs::path dest = dir / "longts-out.mp4";
    const std::string destUtf8 = toUtf8(dest);
    const char* trackNames[] = {"system", "discord"};
    char err[512] = {};
    RewindRemuxResult res{};
    if (rewind_remux_segments(
            segPtrs.data(),
            static_cast<int32_t>(segPtrs.size()),
            destUtf8.c_str(),
            4.0,
            nullptr,
            trackNames,
            2,
            0,
            &res,
            err,
            sizeof(err)) != REWIND_MEDIA_OK) {
        return fail(">27h timestamp normalization remux failed", err);
    }

    if (std::fabs(res.duration_seconds - 4.0) > 0.25) {
        char detail[128] = {};
        std::snprintf(detail, sizeof(detail), "got=%.6f expected=4.0", res.duration_seconds);
        return fail("expected output duration trimmed to ~4.0s for >27h fixture", detail);
    }

    AVFormatContext* rawVerify = nullptr;
    if (avformat_open_input(&rawVerify, destUtf8.c_str(), nullptr, nullptr) < 0 || !rawVerify) {
        return fail("failed to open >27h remuxed output");
    }
    rewind_media::AvFormatInputPtr fmt(rawVerify);
    if (avformat_find_stream_info(fmt.get(), nullptr) < 0) {
        return fail("avformat_find_stream_info failed on >27h output");
    }

    rewind_media::AvPacketPtr pkt(av_packet_alloc());
    bool gotFirstVideo = false;
    bool gotFirstAudio = false;
    double firstVideoPts = 0.0;
    double firstAudioPts = 0.0;
    double maxVideoPts = 0.0;
    std::vector<int64_t> prevDts(fmt->nb_streams, (std::numeric_limits<int64_t>::min)());
    while (av_read_frame(fmt.get(), pkt.get()) >= 0) {
        const AVStream* st = fmt->streams[pkt->stream_index];
        const double ptsSec = pkt->pts != AV_NOPTS_VALUE ? static_cast<double>(pkt->pts) * av_q2d(st->time_base) : 0.0;
        if (pkt->pts != AV_NOPTS_VALUE && ptsSec < -1e-6) {
            av_packet_unref(pkt.get());
            return fail("output contains negative PTS pre-roll packet");
        }
        if (pkt->dts != AV_NOPTS_VALUE) {
            if (pkt->dts <= prevDts[pkt->stream_index]) {
                av_packet_unref(pkt.get());
                return fail("output DTS is not strictly monotonic");
            }
            prevDts[pkt->stream_index] = pkt->dts;
        }
        if (st->codecpar->codec_type == AVMEDIA_TYPE_VIDEO) {
            if (!gotFirstVideo) {
                gotFirstVideo = true;
                firstVideoPts = ptsSec;
            }
            maxVideoPts = (std::max)(maxVideoPts, ptsSec);
        } else if (st->codecpar->codec_type == AVMEDIA_TYPE_AUDIO && !gotFirstAudio) {
            gotFirstAudio = true;
            firstAudioPts = ptsSec;
        }
        av_packet_unref(pkt.get());
    }

    if (!gotFirstVideo || std::fabs(firstVideoPts) > 0.002) {
        char detail[128] = {};
        std::snprintf(detail, sizeof(detail), "gotVideo=%d firstVideoPts=%.6f", gotFirstVideo ? 1 : 0, firstVideoPts);
        return fail("first video packet was not normalized to 0.0s", detail);
    }
    if (!gotFirstAudio || std::fabs(firstAudioPts - opts.audioOffsetSeconds) > 0.05) {
        char detail[128] = {};
        std::snprintf(detail, sizeof(detail), "gotAudio=%d firstAudioPts=%.6f expected=%.6f", gotFirstAudio ? 1 : 0, firstAudioPts, opts.audioOffsetSeconds);
        return fail("A/V sync offset was not preserved during >27h normalization", detail);
    }
    if (maxVideoPts >= 4.0) {
        return fail("video packets were not stopped at target_duration_seconds");
    }
    return true;
}

bool testCrashTruncatedFinalSegment(const fs::path& dir, const std::vector<fs::path>& segments) {
    // Case A: Truncate the 3rd segment mid-way (after its first fragment moof+mdat) so earlier
    // segments plus the intact prefix of segment 3 are recovered.
    const fs::path partialSeg = dir / "trunc-partial.mp4";
    std::vector<uint8_t> seg2Bytes = readWholeFile(segments[2]);
    if (seg2Bytes.size() < 512) {
        return fail("fixture segment 2 unexpectedly small");
    }
    // Cut off the trailing ~30% of the file so we slice through the trailing box/mdat.
    const size_t cutSize = (seg2Bytes.size() * 7) / 10;
    {
        std::ofstream out(partialSeg, std::ios::binary | std::ios::trunc);
        out.write(reinterpret_cast<const char*>(seg2Bytes.data()), static_cast<std::streamsize>(cutSize));
    }

    const std::string s0 = toUtf8(segments[0]);
    const std::string s1 = toUtf8(segments[1]);
    const std::string s2Partial = toUtf8(partialSeg);
    const char* partialArr[] = {s0.c_str(), s1.c_str(), s2Partial.c_str()};
    const fs::path outPartial = dir / "recovered-partial.mp4";
    const std::string outPartialUtf8 = toUtf8(outPartial);
    char err[512] = {};
    RewindRemuxResult resPartial{};
    if (rewind_remux_segments(partialArr, 3, outPartialUtf8.c_str(), 6.0, nullptr, nullptr, 0, 0, &resPartial, err, sizeof(err)) != REWIND_MEDIA_OK) {
        return fail("failed to recover crash-truncated final segment (mid-box)", err);
    }
    if (resPartial.duration_seconds <= 4.5 || resPartial.width != 320 || resPartial.height != 240) {
        char detail[128] = {};
        std::snprintf(detail, sizeof(detail), "dur=%.6f %dx%d", resPartial.duration_seconds, resPartial.width, resPartial.height);
        return fail("expected partial recovery of segment 3 intact fragment (>4.5s)", detail);
    }

    // Case B: Severely truncated final segment (only 40 bytes, incomplete header).
    const fs::path stubSeg = dir / "trunc-stub.mp4";
    {
        std::ofstream out(stubSeg, std::ios::binary | std::ios::trunc);
        out.write(reinterpret_cast<const char*>(seg2Bytes.data()), 40);
    }
    const std::string s2Stub = toUtf8(stubSeg);
    const char* stubArr[] = {s0.c_str(), s1.c_str(), s2Stub.c_str()};
    const fs::path outStub = dir / "recovered-stub.mp4";
    const std::string outStubUtf8 = toUtf8(outStub);
    RewindRemuxResult resStub{};
    if (rewind_remux_segments(stubArr, 3, outStubUtf8.c_str(), 6.0, nullptr, nullptr, 0, 0, &resStub, err, sizeof(err)) != REWIND_MEDIA_OK) {
        return fail("failed to recover from severely truncated final segment", err);
    }
    if (std::fabs(resStub.duration_seconds - 4.0) > 0.3) {
        char detail[128] = {};
        std::snprintf(detail, sizeof(detail), "got=%.6f expected=4.0", resStub.duration_seconds);
        return fail("expected ~4.0s recovered from first two intact segments", detail);
    }

    // Case C: Single corrupt segment with 0 valid video frames must fail cleanly and leave no output file.
    const char* corruptOnly[] = {s2Stub.c_str()};
    const fs::path outFail = dir / "should-not-exist.mp4";
    const std::string outFailUtf8 = toUtf8(outFail);
    RewindRemuxResult resFail{};
    if (rewind_remux_segments(corruptOnly, 1, outFailUtf8.c_str(), 2.0, nullptr, nullptr, 0, 0, &resFail, err, sizeof(err)) == REWIND_MEDIA_OK) {
        return fail("expected failure when only segment is corrupt with 0 video frames");
    }
    if (fs::exists(outFail)) {
        return fail("corrupt remux left partial output file behind");
    }
    return true;
}

} // namespace

int main() {
    (void)rewind_media_version();
    ScopedTempDir temp("rewind-remuxer-tests");

    if (!testInputValidation(temp.dir)) {
        return 1;
    }

    FixtureOptions mainOpts;
    mainOpts.segmentCount = 3;
    mainOpts.segmentSeconds = 2;
    mainOpts.audioTrackCount = 3;
    std::vector<fs::path> mainSegments;
    std::string genErr;
    if (!generateMultiSegmentFmp4Fixture(temp.dir, "main", mainOpts, mainSegments, genErr)) {
        fail("failed to generate main 3-segment fMP4 fixture", genErr.c_str());
        return 1;
    }

    if (!testThreeSegmentsMetadataAndAudioContinuity(temp.dir, mainSegments)) {
        return 1;
    }
    if (!testMoovFallbackAndZeroReserve(temp.dir, mainSegments)) {
        return 1;
    }
    if (!testLargeTimestampNormalizationAndDtsJitter(temp.dir)) {
        return 1;
    }
    if (!testCrashTruncatedFinalSegment(temp.dir, mainSegments)) {
        return 1;
    }

    return 0;
}
