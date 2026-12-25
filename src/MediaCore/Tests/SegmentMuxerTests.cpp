#include "MediaCore.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/channel_layout.h>
#include <libavutil/dict.h>
#include <libavutil/imgutils.h>
#include <libavutil/opt.h>
}

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

namespace {

constexpr double kPi = 3.14159265358979323846;
constexpr int32_t kSampleRate = REWIND_AUDIO_SAMPLE_RATE;
constexpr int32_t kAudioChannels = REWIND_AUDIO_OUTPUT_CHANNELS;
constexpr int64_t kTicksPerSecond100ns = 10'000'000LL;

std::wstring utf8ToWide(const std::string& utf8) {
    if (utf8.empty()) return {};
    const int len = MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
    if (len <= 0) return {};
    std::wstring wide(static_cast<size_t>(len), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), wide.data(), len);
    return wide;
}

std::string wideToUtf8(const std::wstring& wide) {
    if (wide.empty()) return {};
    const int len = WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), nullptr, 0, nullptr, nullptr);
    if (len <= 0) return {};
    std::string utf8(static_cast<size_t>(len), '\0');
    WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), utf8.data(), len, nullptr, nullptr);
    return utf8;
}

struct TempDirGuard {
    std::filesystem::path path;
    explicit TempDirGuard(const std::string& tag) {
        wchar_t tempBuf[MAX_PATH] = {};
        const DWORD len = GetTempPathW(MAX_PATH, tempBuf);
        std::filesystem::path base(len > 0 ? tempBuf : L".\\");
        std::wstring name = L"rewind-muxer-test-" + std::to_wstring(GetCurrentProcessId()) + L"-" + utf8ToWide(tag);
        path = base / name;
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
        std::filesystem::create_directories(path, ec);
    }
    ~TempDirGuard() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
    std::string utf8() const {
        return wideToUtf8(path.wstring());
    }
    std::string childUtf8(const std::string& name) const {
        return wideToUtf8((path / utf8ToWide(name)).wstring());
    }
};

struct MuxerGuard {
    RewindSegmentMuxer* ptr = nullptr;
    ~MuxerGuard() {
        if (ptr) rewind_muxer_close(ptr);
    }
};

struct ClosedRecord {
    int32_t trackIndex = 0;
    int32_t sequence = 0;
    double startSeconds = 0.0;
    double endSeconds = 0.0;
    int64_t bytes = 0;
    std::string pathUtf8;
};

struct CallbackContext {
    std::mutex mutex;
    std::vector<ClosedRecord> records;
    std::atomic<RewindSegmentMuxer*> muxer{ nullptr };
    std::atomic<bool> sizeMismatch{ false };
    std::atomic<bool> statsFailed{ false };
};

int64_t fileSizeUtf8(const std::string& pathUtf8) {
    WIN32_FILE_ATTRIBUTE_DATA data{};
    const std::wstring wide = utf8ToWide(pathUtf8);
    if (wide.empty() || !GetFileAttributesExW(wide.c_str(), GetFileExInfoStandard, &data)) {
        return -1;
    }
    LARGE_INTEGER size{};
    size.LowPart = data.nFileSizeLow;
    size.HighPart = static_cast<LONG>(data.nFileSizeHigh);
    return size.QuadPart;
}

void onSegmentClosed(const RewindClosedSegmentInfo* segment, void* userData) {
    auto* ctx = static_cast<CallbackContext*>(userData);
    if (!segment || !ctx) return;

    // Verify file is already closed and finalized on disk with exact size.
    const int64_t diskBytes = fileSizeUtf8(segment->path_utf8 ? segment->path_utf8 : "");
    if (diskBytes != segment->bytes || diskBytes <= 0) {
        ctx->sizeMismatch.store(true, std::memory_order_relaxed);
    }

    // Verify callback is invoked without holding internal locks that would block stats.
    RewindSegmentMuxer* muxer = ctx->muxer.load(std::memory_order_acquire);
    if (muxer) {
        RewindMuxerStats stats{};
        if (rewind_muxer_get_stats(muxer, &stats) != REWIND_MEDIA_OK) {
            ctx->statsFailed.store(true, std::memory_order_relaxed);
        }
    }

    ClosedRecord rec;
    rec.trackIndex = segment->track_index;
    rec.sequence = segment->sequence;
    rec.startSeconds = segment->start_seconds;
    rec.endSeconds = segment->end_seconds;
    rec.bytes = segment->bytes;
    rec.pathUtf8 = segment->path_utf8 ? segment->path_utf8 : "";
    std::lock_guard<std::mutex> lock(ctx->mutex);
    ctx->records.push_back(std::move(rec));
}

bool fail(const char* testName, const std::string& reason) {
    std::fprintf(stderr, "[%s] FAIL: %s\n", testName, reason.c_str());
    return false;
}

struct EncodedVideoFrame {
    std::vector<uint8_t> annexB;
    bool isKeyframe = false;
    int64_t pts100ns = 0;
};

bool generateH264Frames(
    int width,
    int height,
    int fps,
    int frameCount,
    int gopSize,
    int64_t startPts100ns,
    std::vector<EncodedVideoFrame>& outFrames,
    std::string& error) {
    const AVCodec* encoder = avcodec_find_encoder_by_name("libopenh264");
    if (!encoder) {
        error = "libopenh264 encoder is missing from LGPL FFmpeg SDK";
        return false;
    }

    AVCodecContext* ctx = avcodec_alloc_context3(encoder);
    if (!ctx) {
        error = "avcodec_alloc_context3(libopenh264) failed";
        return false;
    }
    ctx->width = width;
    ctx->height = height;
    ctx->pix_fmt = AV_PIX_FMT_YUV420P;
    ctx->time_base = AVRational{ 1, fps };
    ctx->framerate = AVRational{ fps, 1 };
    ctx->bit_rate = 300000;
    ctx->gop_size = gopSize;
    ctx->max_b_frames = 0;
    av_opt_set(ctx->priv_data, "allow_skip_frames", "0", 0);

    if (avcodec_open2(ctx, encoder, nullptr) < 0) {
        avcodec_free_context(&ctx);
        error = "avcodec_open2(libopenh264) failed";
        return false;
    }

    AVFrame* frame = av_frame_alloc();
    AVPacket* pkt = av_packet_alloc();
    if (!frame || !pkt) {
        av_frame_free(&frame);
        av_packet_free(&pkt);
        avcodec_free_context(&ctx);
        error = "Failed to allocate AVFrame/AVPacket";
        return false;
    }
    frame->format = ctx->pix_fmt;
    frame->width = width;
    frame->height = height;
    if (av_frame_get_buffer(frame, 32) < 0) {
        av_frame_free(&frame);
        av_packet_free(&pkt);
        avcodec_free_context(&ctx);
        error = "av_frame_get_buffer failed";
        return false;
    }

    outFrames.clear();
    outFrames.reserve(static_cast<size_t>(frameCount));
    bool ok = true;
    for (int i = 0; i < frameCount; ++i) {
        if (av_frame_make_writable(frame) < 0) {
            error = "av_frame_make_writable failed";
            ok = false;
            break;
        }
        const uint8_t lumaBase = static_cast<uint8_t>(32 + ((i * 7) % 180));
        for (int y = 0; y < height; ++y) {
            std::memset(frame->data[0] + y * frame->linesize[0], static_cast<uint8_t>(lumaBase + (y % 20)), static_cast<size_t>(width));
        }
        for (int y = 0; y < height / 2; ++y) {
            std::memset(frame->data[1] + y * frame->linesize[1], static_cast<uint8_t>(100 + ((i * 3) % 80)), static_cast<size_t>(width / 2));
            std::memset(frame->data[2] + y * frame->linesize[2], static_cast<uint8_t>(140 - ((i * 2) % 60)), static_cast<size_t>(width / 2));
        }
        frame->pts = i;
        frame->pict_type = (i % gopSize == 0) ? AV_PICTURE_TYPE_I : AV_PICTURE_TYPE_NONE;

        if (avcodec_send_frame(ctx, frame) < 0) {
            error = "avcodec_send_frame(libopenh264) failed";
            ok = false;
            break;
        }
        while (true) {
            const int r = avcodec_receive_packet(ctx, pkt);
            if (r == AVERROR(EAGAIN) || r == AVERROR_EOF) break;
            if (r < 0) {
                error = "avcodec_receive_packet(libopenh264) failed";
                ok = false;
                break;
            }
            const int64_t pts100ns = startPts100ns + (static_cast<int64_t>(pkt->pts) * kTicksPerSecond100ns) / fps;
            EncodedVideoFrame ev;
            ev.annexB.assign(pkt->data, pkt->data + pkt->size);
            ev.isKeyframe = (pkt->flags & AV_PKT_FLAG_KEY) != 0;
            ev.pts100ns = pts100ns;
            outFrames.push_back(std::move(ev));
            av_packet_unref(pkt);
        }
        if (!ok) break;
    }

    if (ok) {
        avcodec_send_frame(ctx, nullptr);
        while (avcodec_receive_packet(ctx, pkt) == 0) {
            const int64_t pts100ns = startPts100ns + (static_cast<int64_t>(pkt->pts) * kTicksPerSecond100ns) / fps;
            EncodedVideoFrame ev;
            ev.annexB.assign(pkt->data, pkt->data + pkt->size);
            ev.isKeyframe = (pkt->flags & AV_PKT_FLAG_KEY) != 0;
            ev.pts100ns = pts100ns;
            outFrames.push_back(std::move(ev));
            av_packet_unref(pkt);
        }
    }

    av_frame_free(&frame);
    av_packet_free(&pkt);
    avcodec_free_context(&ctx);
    return ok && static_cast<int>(outFrames.size()) >= frameCount;
}

void fillInterleaved6Ch(
    std::vector<float>& buffer,
    int32_t frameCount,
    int64_t startSample,
    double freqSlot0,
    double freqSlot1,
    double freqSlot2) {
    buffer.resize(static_cast<size_t>(frameCount) * kAudioChannels);
    const double freqs[3] = { freqSlot0, freqSlot1, freqSlot2 };
    for (int32_t i = 0; i < frameCount; ++i) {
        const double t = static_cast<double>(startSample + i) / static_cast<double>(kSampleRate);
        const size_t base = static_cast<size_t>(i) * kAudioChannels;
        for (int slot = 0; slot < 3; ++slot) {
            const float sample = freqs[slot] > 0.0
                ? static_cast<float>(0.4 * std::sin(2.0 * kPi * freqs[slot] * t))
                : 0.0f;
            buffer[base + static_cast<size_t>(slot * 2)] = sample;
            buffer[base + static_cast<size_t>(slot * 2 + 1)] = sample;
        }
    }
}

double goertzelMagnitude(const std::vector<float>& samples, double targetHz) {
    if (samples.empty()) return 0.0;
    const double k = std::round((static_cast<double>(samples.size()) * targetHz) / static_cast<double>(kSampleRate));
    const double w = (2.0 * kPi * k) / static_cast<double>(samples.size());
    const double coeff = 2.0 * std::cos(w);
    double s0 = 0.0, s1 = 0.0, s2 = 0.0;
    for (float x : samples) {
        s0 = x + coeff * s1 - s2;
        s2 = s1;
        s1 = s0;
    }
    const double power = s1 * s1 + s2 * s2 - coeff * s1 * s2;
    return std::sqrt((std::max)(0.0, power)) / static_cast<double>(samples.size());
}

double computeRms(const std::vector<float>& samples) {
    if (samples.empty()) return 0.0;
    double sumSq = 0.0;
    for (float x : samples) sumSq += static_cast<double>(x) * static_cast<double>(x);
    return std::sqrt(sumSq / static_cast<double>(samples.size()));
}

bool decodeAudioStreamSamples(
    const std::string& mp4PathUtf8,
    int audioOrdinal,
    std::vector<float>& outMono,
    double& outFirstPtsSec,
    std::string& error) {
    AVFormatContext* fmt = nullptr;
    if (avformat_open_input(&fmt, mp4PathUtf8.c_str(), nullptr, nullptr) < 0) {
        error = "avformat_open_input failed for " + mp4PathUtf8;
        return false;
    }
    if (avformat_find_stream_info(fmt, nullptr) < 0) {
        avformat_close_input(&fmt);
        error = "avformat_find_stream_info failed";
        return false;
    }

    int targetStream = -1;
    int seen = 0;
    for (unsigned i = 0; i < fmt->nb_streams; ++i) {
        if (fmt->streams[i]->codecpar->codec_type == AVMEDIA_TYPE_AUDIO) {
            if (seen == audioOrdinal) {
                targetStream = static_cast<int>(i);
                break;
            }
            ++seen;
        }
    }
    if (targetStream < 0) {
        avformat_close_input(&fmt);
        error = "Audio stream ordinal not found";
        return false;
    }

    AVStream* st = fmt->streams[targetStream];
    const AVCodec* dec = avcodec_find_decoder(st->codecpar->codec_id);
    AVCodecContext* ctx = dec ? avcodec_alloc_context3(dec) : nullptr;
    if (!ctx || avcodec_parameters_to_context(ctx, st->codecpar) < 0 || avcodec_open2(ctx, dec, nullptr) < 0) {
        avcodec_free_context(&ctx);
        avformat_close_input(&fmt);
        error = "Failed to open AAC decoder";
        return false;
    }

    AVPacket* pkt = av_packet_alloc();
    AVFrame* frame = av_frame_alloc();
    outMono.clear();
    bool gotPts = false;
    outFirstPtsSec = 0.0;

    while (av_read_frame(fmt, pkt) >= 0) {
        if (pkt->stream_index == targetStream) {
            if (!gotPts && pkt->pts != AV_NOPTS_VALUE) {
                outFirstPtsSec = static_cast<double>(pkt->pts) * av_q2d(st->time_base);
                gotPts = true;
            }
            if (avcodec_send_packet(ctx, pkt) >= 0) {
                while (avcodec_receive_frame(ctx, frame) == 0) {
                    if (ctx->sample_fmt == AV_SAMPLE_FMT_FLTP) {
                        const float* ch0 = reinterpret_cast<const float*>(frame->data[0]);
                        for (int s = 0; s < frame->nb_samples; ++s) {
                            outMono.push_back(ch0[s]);
                        }
                    }
                }
            }
        }
        av_packet_unref(pkt);
    }

    av_frame_free(&frame);
    av_packet_free(&pkt);
    avcodec_free_context(&ctx);
    avformat_close_input(&fmt);
    if (!gotPts || outMono.empty()) {
        error = "Decoded 0 audio samples";
        return false;
    }
    return true;
}

bool decodeVideoFramesAndCheckTimestamps(
    const std::string& mp4PathUtf8,
    int& outDecodedFrames,
    double& outFirstPtsSec,
    double& outLastPtsSec,
    std::string& error) {
    AVFormatContext* fmt = nullptr;
    if (avformat_open_input(&fmt, mp4PathUtf8.c_str(), nullptr, nullptr) < 0) {
        error = "avformat_open_input failed for " + mp4PathUtf8;
        return false;
    }
    if (avformat_find_stream_info(fmt, nullptr) < 0) {
        avformat_close_input(&fmt);
        error = "avformat_find_stream_info failed";
        return false;
    }

    int videoIdx = -1;
    for (unsigned i = 0; i < fmt->nb_streams; ++i) {
        if (fmt->streams[i]->codecpar->codec_type == AVMEDIA_TYPE_VIDEO) {
            videoIdx = static_cast<int>(i);
            break;
        }
    }
    if (videoIdx < 0) {
        avformat_close_input(&fmt);
        error = "Video stream missing";
        return false;
    }

    AVStream* st = fmt->streams[videoIdx];
    const AVCodec* dec = avcodec_find_decoder(st->codecpar->codec_id);
    AVCodecContext* ctx = dec ? avcodec_alloc_context3(dec) : nullptr;
    if (!ctx || avcodec_parameters_to_context(ctx, st->codecpar) < 0 || avcodec_open2(ctx, dec, nullptr) < 0) {
        avcodec_free_context(&ctx);
        avformat_close_input(&fmt);
        error = "Failed to open video decoder";
        return false;
    }

    AVPacket* pkt = av_packet_alloc();
    AVFrame* frame = av_frame_alloc();
    outDecodedFrames = 0;
    bool gotFirst = false;
    outFirstPtsSec = 0.0;
    outLastPtsSec = 0.0;

    while (av_read_frame(fmt, pkt) >= 0) {
        if (pkt->stream_index == videoIdx) {
            const int64_t ts = pkt->pts != AV_NOPTS_VALUE ? pkt->pts : pkt->dts;
            if (ts != AV_NOPTS_VALUE) {
                const double sec = static_cast<double>(ts) * av_q2d(st->time_base);
                if (!gotFirst) {
                    outFirstPtsSec = sec;
                    gotFirst = true;
                }
                outLastPtsSec = sec;
            }
            if (avcodec_send_packet(ctx, pkt) >= 0) {
                while (avcodec_receive_frame(ctx, frame) == 0) {
                    ++outDecodedFrames;
                }
            }
        }
        av_packet_unref(pkt);
    }
    avcodec_send_packet(ctx, nullptr);
    while (avcodec_receive_frame(ctx, frame) == 0) {
        ++outDecodedFrames;
    }

    av_frame_free(&frame);
    av_packet_free(&pkt);
    avcodec_free_context(&ctx);
    avformat_close_input(&fmt);
    return outDecodedFrames > 0;
}

bool testInvalidArgs() {
    const char* name = "InvalidArgs";
    TempDirGuard dir("invalid");
    const std::string dirUtf8 = dir.utf8();
    char err[256] = {};

    RewindMuxerVideoTrackSpec validVideo{ REWIND_VIDEO_CODEC_H264, 160, 120, 30, 2, dirUtf8.c_str() };
    RewindSegmentMuxer* raw = nullptr;

    if (rewind_muxer_create(nullptr, 1, nullptr, 0, nullptr, nullptr, &raw, err, sizeof(err)) != REWIND_MEDIA_ERR_INVALID_ARG)
        return fail(name, "Expected INVALID_ARG for null video_tracks");
    if (rewind_muxer_create(&validVideo, 0, nullptr, 0, nullptr, nullptr, &raw, err, sizeof(err)) != REWIND_MEDIA_ERR_INVALID_ARG)
        return fail(name, "Expected INVALID_ARG for video_track_count=0");
    if (rewind_muxer_create(&validVideo, 1, nullptr, 4, nullptr, nullptr, &raw, err, sizeof(err)) != REWIND_MEDIA_ERR_INVALID_ARG)
        return fail(name, "Expected INVALID_ARG for audio_track_count=4");

    RewindMuxerAudioTrackSpec badSlot{ 3, "bad", 192000 };
    if (rewind_muxer_create(&validVideo, 1, &badSlot, 1, nullptr, nullptr, &raw, err, sizeof(err)) != REWIND_MEDIA_ERR_INVALID_ARG)
        return fail(name, "Expected INVALID_ARG for audio slot 3");

    RewindMuxerVideoTrackSpec badCodec{ 99, 160, 120, 30, 2, dirUtf8.c_str() };
    if (rewind_muxer_create(&badCodec, 1, nullptr, 0, nullptr, nullptr, &raw, err, sizeof(err)) != REWIND_MEDIA_ERR_INVALID_ARG)
        return fail(name, "Expected INVALID_ARG for invalid codec");

    RewindMuxerVideoTrackSpec badDir{ REWIND_VIDEO_CODEC_H264, 160, 120, 30, 2, "" };
    if (rewind_muxer_create(&badDir, 1, nullptr, 0, nullptr, nullptr, &raw, err, sizeof(err)) != REWIND_MEDIA_ERR_INVALID_ARG)
        return fail(name, "Expected INVALID_ARG for empty segment_dir_utf8");

    if (rewind_muxer_create(&validVideo, 1, nullptr, 0, nullptr, nullptr, &raw, err, sizeof(err)) != REWIND_MEDIA_OK || !raw)
        return fail(name, std::string("Valid create failed: ") + err);
    MuxerGuard guard{ raw };

    uint8_t dummy[4] = { 0, 0, 0, 1 };
    if (rewind_muxer_push_video_packet(raw, 1, dummy, 4, 0, 1, err, sizeof(err)) != REWIND_MEDIA_ERR_INVALID_ARG)
        return fail(name, "Expected INVALID_ARG for out-of-range track_index");
    if (rewind_muxer_push_video_packet(raw, 0, nullptr, 4, 0, 1, err, sizeof(err)) != REWIND_MEDIA_ERR_INVALID_ARG)
        return fail(name, "Expected INVALID_ARG for null video payload");
    if (rewind_muxer_push_audio_pcm(raw, nullptr, 1024, 0, err, sizeof(err)) != REWIND_MEDIA_ERR_INVALID_ARG)
        return fail(name, "Expected INVALID_ARG for null audio payload");

    if (rewind_muxer_finish(raw, err, sizeof(err)) != REWIND_MEDIA_OK)
        return fail(name, std::string("First finish failed: ") + err);
    if (rewind_muxer_finish(raw, err, sizeof(err)) != REWIND_MEDIA_OK)
        return fail(name, std::string("Second finish should be idempotent: ") + err);
    if (rewind_muxer_push_video_packet(raw, 0, dummy, 4, 0, 1, err, sizeof(err)) != REWIND_MEDIA_ERR_INVALID_ARG)
        return fail(name, "Expected INVALID_ARG pushing video after finish");

    return true;
}

bool testTwoMonitorsThreeAacFiveSeconds() {
    const char* name = "TwoMonitorsThreeAac";
    TempDirGuard dir("2mon-3aac");
    const std::string mon0Dir = dir.childUtf8("mon0");
    const std::string mon1Dir = dir.childUtf8("mon1");

    std::vector<EncodedVideoFrame> frames;
    std::string genErr;
    // 6.0 seconds at 30 fps with GOP 15 (keyframe every 0.5 s) -> rotations at 2.0 s and 4.0 s.
    if (!generateH264Frames(160, 120, 30, 180, 15, 0, frames, genErr))
        return fail(name, genErr);

    RewindMuxerVideoTrackSpec videos[2] = {
        { REWIND_VIDEO_CODEC_H264, 160, 120, 30, 2, mon0Dir.c_str() },
        { REWIND_VIDEO_CODEC_H264, 160, 120, 30, 2, mon1Dir.c_str() },
    };
    RewindMuxerAudioTrackSpec audios[3] = {
        { 0, "system", 192000 },
        { 1, "discord", 192000 },
        { 2, "microphone", 192000 },
    };

    CallbackContext cb;
    RewindSegmentMuxer* raw = nullptr;
    char err[512] = {};
    if (rewind_muxer_create(videos, 2, audios, 3, onSegmentClosed, &cb, &raw, err, sizeof(err)) != REWIND_MEDIA_OK)
        return fail(name, std::string("create failed: ") + err);
    MuxerGuard guard{ raw };
    cb.muxer.store(raw, std::memory_order_release);

    std::vector<float> pcm;
    int64_t nextAudioSample = 0;
    constexpr int32_t kAudioChunk = 1600; // 1 frame at 30 fps
    for (size_t i = 0; i < frames.size(); ++i) {
        fillInterleaved6Ch(pcm, kAudioChunk, nextAudioSample, 440.0, 0.0, 880.0);
        if (rewind_muxer_push_audio_pcm(raw, pcm.data(), kAudioChunk, nextAudioSample, err, sizeof(err)) != REWIND_MEDIA_OK)
            return fail(name, std::string("push_audio_pcm failed: ") + err);
        nextAudioSample += kAudioChunk;

        for (int t = 0; t < 2; ++t) {
            if (rewind_muxer_push_video_packet(
                    raw, t, frames[i].annexB.data(), static_cast<int32_t>(frames[i].annexB.size()),
                    frames[i].pts100ns, frames[i].isKeyframe ? 1 : 0, err, sizeof(err)) != REWIND_MEDIA_OK)
                return fail(name, std::string("push_video_packet failed: ") + err);
        }
    }

    if (rewind_muxer_finish(raw, err, sizeof(err)) != REWIND_MEDIA_OK)
        return fail(name, std::string("finish failed: ") + err);

    if (cb.sizeMismatch.load()) return fail(name, "Callback byte count did not match finalized file size on disk");
    if (cb.statsFailed.load()) return fail(name, "rewind_muxer_get_stats failed inside on_segment_closed");

    RewindMuxerStats stats{};
    if (rewind_muxer_get_stats(raw, &stats) != REWIND_MEDIA_OK)
        return fail(name, "get_stats failed");
    if (stats.encoded_video_frames != frames.size() * 2)
        return fail(name, "Unexpected encoded_video_frames: " + std::to_string(stats.encoded_video_frames));

    // Single-encode invariant: ~281 frames per track across 6.0 s (180*1600 / 1024 = 281.25),
    // times 3 audio tracks = ~846 packets ONCE regardless of 2 monitors.
    const uint64_t expectedPerTrack = static_cast<uint64_t>((nextAudioSample + 1023) / 1024);
    if (stats.encoded_audio_frames < expectedPerTrack * 3 || stats.encoded_audio_frames > expectedPerTrack * 3 + 12)
        return fail(name, "Single-encode audio frame count out of range: " + std::to_string(stats.encoded_audio_frames) +
            " expected ~" + std::to_string(expectedPerTrack * 3));
    if (stats.latest_media_seconds < 5.9 || stats.latest_media_seconds > 6.5)
        return fail(name, "Unexpected latest_media_seconds: " + std::to_string(stats.latest_media_seconds));

    std::vector<ClosedRecord> monRecords[2];
    {
        std::lock_guard<std::mutex> lock(cb.mutex);
        for (const ClosedRecord& rec : cb.records) {
            if (rec.trackIndex < 0 || rec.trackIndex > 1)
                return fail(name, "Unexpected track index in callback");
            monRecords[rec.trackIndex].push_back(rec);
        }
    }

    for (int t = 0; t < 2; ++t) {
        if (monRecords[t].size() != 3)
            return fail(name, "Expected 3 segments for monitor " + std::to_string(t) + ", got " + std::to_string(monRecords[t].size()));
        for (int seq = 0; seq < 3; ++seq) {
            const ClosedRecord& rec = monRecords[t][seq];
            char expectedSuffix[32] = {};
            std::snprintf(expectedSuffix, sizeof(expectedSuffix), "part%08d.mp4", seq);
            if (rec.sequence != seq || rec.pathUtf8.find(expectedSuffix) == std::string::npos)
                return fail(name, "Unexpected segment sequence/path: " + rec.pathUtf8);
            if (std::fabs(rec.startSeconds - seq * 2.0) > 0.05 || std::fabs(rec.endSeconds - (seq + 1) * 2.0) > 0.1)
                return fail(name, "Unexpected segment time range: " + std::to_string(rec.startSeconds) + ".." + std::to_string(rec.endSeconds));

            AVFormatContext* fmt = nullptr;
            if (avformat_open_input(&fmt, rec.pathUtf8.c_str(), nullptr, nullptr) < 0 ||
                avformat_find_stream_info(fmt, nullptr) < 0) {
                if (fmt) avformat_close_input(&fmt);
                return fail(name, "Failed to open closed segment: " + rec.pathUtf8);
            }
            int videoCount = 0;
            int audioCount = 0;
            const char* expectedNames[3] = { "system", "discord", "microphone" };
            for (unsigned s = 0; s < fmt->nb_streams; ++s) {
                AVStream* st = fmt->streams[s];
                if (st->codecpar->codec_type == AVMEDIA_TYPE_VIDEO) {
                    ++videoCount;
                    if (st->codecpar->codec_id != AV_CODEC_ID_H264 || st->codecpar->extradata_size <= 0 ||
                        st->codecpar->width != 160 || st->codecpar->height != 120 ||
                        st->codecpar->color_range != AVCOL_RANGE_MPEG ||
                        st->codecpar->color_primaries != AVCOL_PRI_BT709 ||
                        st->codecpar->color_trc != AVCOL_TRC_IEC61966_2_1 ||
                        st->codecpar->color_space != AVCOL_SPC_SMPTE170M) {
                        avformat_close_input(&fmt);
                        return fail(name, "Unexpected video stream codecpar in " + rec.pathUtf8);
                    }
                } else if (st->codecpar->codec_type == AVMEDIA_TYPE_AUDIO) {
                    if (audioCount < 3) {
                        AVDictionaryEntry* handler = av_dict_get(st->metadata, "handler_name", nullptr, 0);
                        AVDictionaryEntry* title = av_dict_get(st->metadata, "title", nullptr, 0);
                        const std::string hVal = handler && handler->value ? handler->value : "";
                        const std::string tVal = title && title->value ? title->value : "";
                        if (hVal != expectedNames[audioCount] && tVal != expectedNames[audioCount]) {
                            avformat_close_input(&fmt);
                            return fail(name, "Audio stream metadata missing expected name '" + std::string(expectedNames[audioCount]) +
                                "' (handler='" + hVal + "', title='" + tVal + "')");
                        }
                    }
                    ++audioCount;
                }
            }
            avformat_close_input(&fmt);
            if (videoCount != 1 || audioCount != 3)
                return fail(name, "Expected 1 video + 3 audio streams in " + rec.pathUtf8);

            int decodedVideo = 0;
            double vStart = 0.0, vEnd = 0.0;
            std::string decErr;
            if (!decodeVideoFramesAndCheckTimestamps(rec.pathUtf8, decodedVideo, vStart, vEnd, decErr))
                return fail(name, "Video decode failed in " + rec.pathUtf8 + ": " + decErr);
            if (decodedVideo < 50)
                return fail(name, "Too few decoded video frames in " + rec.pathUtf8 + ": " + std::to_string(decodedVideo));
        }

        // Verify audio content on segment 1 (system=440Hz, discord=silent, microphone=880Hz)
        // and verify segment 0 audio PTS near 0.0 s (no uint64 wrap of AAC priming -1024).
        {
            std::vector<float> seg0Sys;
            double seg0SysPts = 0.0;
            std::string seg0Err;
            if (!decodeAudioStreamSamples(monRecords[t][0].pathUtf8, 0, seg0Sys, seg0SysPts, seg0Err))
                return fail(name, "Audio decode failed in seg0: " + seg0Err);
            if (seg0SysPts < -0.1 || seg0SysPts > 0.1)
                return fail(name, "Expected seg0 audio start PTS near 0.0 s, got " + std::to_string(seg0SysPts));
        }
        const std::string seg1 = monRecords[t][1].pathUtf8;
        std::vector<float> sysSamples, discSamples, micSamples;
        double sysPts = 0, discPts = 0, micPts = 0;
        std::string aErr;
        if (!decodeAudioStreamSamples(seg1, 0, sysSamples, sysPts, aErr) ||
            !decodeAudioStreamSamples(seg1, 1, discSamples, discPts, aErr) ||
            !decodeAudioStreamSamples(seg1, 2, micSamples, micPts, aErr))
            return fail(name, "Audio decode failed in seg1: " + aErr);

        const double sys440 = goertzelMagnitude(sysSamples, 440.0);
        const double sys880 = goertzelMagnitude(sysSamples, 880.0);
        const double discRms = computeRms(discSamples);
        const double mic440 = goertzelMagnitude(micSamples, 440.0);
        const double mic880 = goertzelMagnitude(micSamples, 880.0);
        if (sys440 < 0.08 || sys440 < sys880 * 5.0)
            return fail(name, "System track tone mismatch: 440=" + std::to_string(sys440) + " 880=" + std::to_string(sys880));
        if (discRms > 0.005)
            return fail(name, "Discord track expected silent, got RMS=" + std::to_string(discRms));
        if (mic880 < 0.08 || mic880 < mic440 * 5.0)
            return fail(name, "Microphone track tone mismatch: 440=" + std::to_string(mic440) + " 880=" + std::to_string(mic880));
    }

    return true;
}

bool testTimestampsPast100000Seconds() {
    const char* name = "TimestampsPast100kSec";
    TempDirGuard dir("past100k");
    const std::string monDir = dir.utf8();
    constexpr int64_t kBaseSeconds = 100500LL;
    const int64_t base100ns = kBaseSeconds * kTicksPerSecond100ns;
    const int64_t base48k = kBaseSeconds * kSampleRate;

    std::vector<EncodedVideoFrame> frames;
    std::string genErr;
    if (!generateH264Frames(160, 120, 30, 135, 15, base100ns, frames, genErr))
        return fail(name, genErr);

    RewindMuxerVideoTrackSpec video{ REWIND_VIDEO_CODEC_H264, 160, 120, 30, 2, monDir.c_str() };
    RewindMuxerAudioTrackSpec audio{ 0, "system", 192000 };
    CallbackContext cb;
    RewindSegmentMuxer* raw = nullptr;
    char err[512] = {};
    if (rewind_muxer_create(&video, 1, &audio, 1, onSegmentClosed, &cb, &raw, err, sizeof(err)) != REWIND_MEDIA_OK)
        return fail(name, std::string("create failed: ") + err);
    MuxerGuard guard{ raw };

    std::vector<float> pcm;
    int64_t nextAudio = base48k;
    for (size_t i = 0; i < frames.size(); ++i) {
        fillInterleaved6Ch(pcm, 1600, nextAudio, 523.25, 0.0, 0.0);
        if (rewind_muxer_push_audio_pcm(raw, pcm.data(), 1600, nextAudio, err, sizeof(err)) != REWIND_MEDIA_OK)
            return fail(name, std::string("push_audio_pcm failed: ") + err);
        nextAudio += 1600;
        if (rewind_muxer_push_video_packet(
                raw, 0, frames[i].annexB.data(), static_cast<int32_t>(frames[i].annexB.size()),
                frames[i].pts100ns, frames[i].isKeyframe ? 1 : 0, err, sizeof(err)) != REWIND_MEDIA_OK)
            return fail(name, std::string("push_video_packet failed: ") + err);
    }
    if (rewind_muxer_finish(raw, err, sizeof(err)) != REWIND_MEDIA_OK)
        return fail(name, std::string("finish failed: ") + err);

    std::vector<ClosedRecord> records;
    {
        std::lock_guard<std::mutex> lock(cb.mutex);
        records = cb.records;
    }
    if (records.size() != 3)
        return fail(name, "Expected 3 segments, got " + std::to_string(records.size()));

    for (size_t i = 0; i < records.size(); ++i) {
        const double expectedStart = static_cast<double>(kBaseSeconds) + static_cast<double>(i * 2);
        if (std::fabs(records[i].startSeconds - expectedStart) > 0.05)
            return fail(name, "Callback startSeconds mismatch: " + std::to_string(records[i].startSeconds));

        int decoded = 0;
        double vFirst = 0.0, vLast = 0.0;
        std::string decErr;
        if (!decodeVideoFramesAndCheckTimestamps(records[i].pathUtf8, decoded, vFirst, vLast, decErr)) {
            return fail(name, decErr);
        }
        if (vFirst < expectedStart - 0.1 || vFirst > expectedStart + 0.1)
            return fail(name, "64-bit video tfdt start mismatch: " + std::to_string(vFirst) + " expected ~" + std::to_string(expectedStart));
        if (vLast < vFirst)
            return fail(name, "Non-monotonic video timestamps past 100,000 s");

        std::vector<float> audioSamples;
        double aFirst = 0.0;
        if (!decodeAudioStreamSamples(records[i].pathUtf8, 0, audioSamples, aFirst, decErr))
            return fail(name, "Audio decode failed past 100,000 s: " + decErr);
        if (aFirst < expectedStart - 0.1 || aFirst > expectedStart + 0.1)
            return fail(name, "64-bit audio tfdt start mismatch: " + std::to_string(aFirst) + " expected ~" + std::to_string(expectedStart));
    }
    return true;
}

bool testPreKeyframeBufferAndStandbyJump() {
    const char* name = "PreKeyframeAndStandbyJump";
    TempDirGuard dir("prekey-jump");
    const std::string monDir = dir.utf8();

    std::vector<EncodedVideoFrame> earlyFrames;
    std::vector<EncodedVideoFrame> postJumpFrames;
    std::string genErr;
    const int64_t videoStart100ns = 15LL * (kTicksPerSecond100ns / 10); // 1.5 s
    const int64_t jumpDeltaSec = 3600LL;
    if (!generateH264Frames(160, 120, 30, 30, 15, videoStart100ns, earlyFrames, genErr))
        return fail(name, genErr);
    if (!generateH264Frames(160, 120, 30, 30, 15, videoStart100ns + (1 + jumpDeltaSec) * kTicksPerSecond100ns, postJumpFrames, genErr))
        return fail(name, genErr);

    RewindMuxerVideoTrackSpec video{ REWIND_VIDEO_CODEC_H264, 160, 120, 30, 2, monDir.c_str() };
    RewindMuxerAudioTrackSpec audio{ 0, "system", 192000 };
    CallbackContext cb;
    RewindSegmentMuxer* raw = nullptr;
    char err[512] = {};
    if (rewind_muxer_create(&video, 1, &audio, 1, onSegmentClosed, &cb, &raw, err, sizeof(err)) != REWIND_MEDIA_OK)
        return fail(name, std::string("create failed: ") + err);
    MuxerGuard guard{ raw };

    // Push 1.8 s of audio before the first video keyframe at 1.5 s.
    std::vector<float> pcm;
    int64_t aPts = 0;
    for (int i = 0; i < 54; ++i) {
        fillInterleaved6Ch(pcm, 1600, aPts, 440.0, 0.0, 0.0);
        if (rewind_muxer_push_audio_pcm(raw, pcm.data(), 1600, aPts, err, sizeof(err)) != REWIND_MEDIA_OK)
            return fail(name, std::string("pre-keyframe audio failed: ") + err);
        aPts += 1600;
    }

    // Non-keyframe before first keyframe must be ignored cleanly.
    if (rewind_muxer_push_video_packet(
            raw, 0, earlyFrames[1].annexB.data(), static_cast<int32_t>(earlyFrames[1].annexB.size()),
            videoStart100ns - 333333, 0, err, sizeof(err)) != REWIND_MEDIA_OK)
        return fail(name, std::string("pre-keyframe non-IDR failed: ") + err);

    for (const auto& f : earlyFrames) {
        if (rewind_muxer_push_video_packet(
                raw, 0, f.annexB.data(), static_cast<int32_t>(f.annexB.size()),
                f.pts100ns, f.isKeyframe ? 1 : 0, err, sizeof(err)) != REWIND_MEDIA_OK)
            return fail(name, std::string("early video failed: ") + err);
    }

    // Simulate Modern Standby forward jump (+3600 s) with a partial accumulator sample leftover.
    aPts = (15LL * kSampleRate / 10) + (1 + jumpDeltaSec) * kSampleRate;
    for (int i = 0; i < 30; ++i) {
        fillInterleaved6Ch(pcm, 1600, aPts, 440.0, 0.0, 0.0);
        if (rewind_muxer_push_audio_pcm(raw, pcm.data(), 1600, aPts, err, sizeof(err)) != REWIND_MEDIA_OK)
            return fail(name, std::string("post-jump audio failed: ") + err);
        aPts += 1600;
        const auto& f = postJumpFrames[static_cast<size_t>(i)];
        if (rewind_muxer_push_video_packet(
                raw, 0, f.annexB.data(), static_cast<int32_t>(f.annexB.size()),
                f.pts100ns, f.isKeyframe ? 1 : 0, err, sizeof(err)) != REWIND_MEDIA_OK)
            return fail(name, std::string("post-jump video failed: ") + err);
    }

    if (rewind_muxer_finish(raw, err, sizeof(err)) != REWIND_MEDIA_OK)
        return fail(name, std::string("finish failed: ") + err);

    std::vector<ClosedRecord> records;
    {
        std::lock_guard<std::mutex> lock(cb.mutex);
        records = cb.records;
    }
    if (records.size() < 2)
        return fail(name, "Expected rotation after +3600 s jump, got " + std::to_string(records.size()) + " segment(s)");

    // Segment 0 audio must have pruned pre-keyframe audio earlier than 1.5 - 0.05 = 1.45 s.
    std::vector<float> seg0Audio;
    double firstAudioSec = 0.0;
    std::string decErr;
    if (!decodeAudioStreamSamples(records[0].pathUtf8, 0, seg0Audio, firstAudioSec, decErr))
        return fail(name, "seg0 audio decode failed: " + decErr);
    if (firstAudioSec < 1.38 || firstAudioSec > 1.65)
        return fail(name, "Expected seg0 audio preroll near 1.45 s, got " + std::to_string(firstAudioSec));

    int postJumpVideoFrames = 0;
    double vFirst = 0.0, vLast = 0.0;
    if (!decodeVideoFramesAndCheckTimestamps(records.back().pathUtf8, postJumpVideoFrames, vFirst, vLast, decErr))
        return fail(name, "post-jump segment decode failed: " + decErr);
    if (vFirst < 3602.0 || vFirst > 3603.0)
        return fail(name, "Expected post-jump segment video PTS near 3602.5 s, got " + std::to_string(vFirst));

    std::vector<float> postJumpAudio;
    double postJumpAudioPts = 0.0;
    if (!decodeAudioStreamSamples(records.back().pathUtf8, 0, postJumpAudio, postJumpAudioPts, decErr))
        return fail(name, "post-jump audio decode failed: " + decErr);
    if (postJumpAudioPts < 3602.0 || postJumpAudioPts > 3603.0)
        return fail(name, "Expected post-jump segment audio PTS near 3602.5 s, got " + std::to_string(postJumpAudioPts));
    return true;
}

bool testAudioStallClosesPendingSegment() {
    const char* name = "AudioStallTimeout";
    TempDirGuard dir("audio-stall");
    const std::string monDir = dir.utf8();

    std::vector<EncodedVideoFrame> frames;
    std::string genErr;
    if (!generateH264Frames(160, 120, 30, 90, 15, 0, frames, genErr))
        return fail(name, genErr);

    RewindMuxerVideoTrackSpec video{ REWIND_VIDEO_CODEC_H264, 160, 120, 30, 2, monDir.c_str() };
    RewindMuxerAudioTrackSpec audio{ 0, "system", 192000 };
    CallbackContext cb;
    RewindSegmentMuxer* raw = nullptr;
    char err[512] = {};
    if (rewind_muxer_create(&video, 1, &audio, 1, onSegmentClosed, &cb, &raw, err, sizeof(err)) != REWIND_MEDIA_OK)
        return fail(name, std::string("create failed: ") + err);
    MuxerGuard guard{ raw };

    // Push audio only up to 1.0 s, then push video past 2.0 s rotation boundary.
    std::vector<float> pcm;
    int64_t nextAudio = 0;
    for (int i = 0; i < 30; ++i) {
        fillInterleaved6Ch(pcm, 1600, nextAudio, 440.0, 0.0, 0.0);
        if (rewind_muxer_push_audio_pcm(raw, pcm.data(), 1600, nextAudio, err, sizeof(err)) != REWIND_MEDIA_OK)
            return fail(name, std::string("push_audio_pcm failed: ") + err);
        nextAudio += 1600;
    }

    for (size_t i = 0; i < 61; ++i) {
        if (rewind_muxer_push_video_packet(
                raw, 0, frames[i].annexB.data(), static_cast<int32_t>(frames[i].annexB.size()),
                frames[i].pts100ns, frames[i].isKeyframe ? 1 : 0, err, sizeof(err)) != REWIND_MEDIA_OK)
            return fail(name, std::string("push_video_packet failed: ") + err);
    }
    // Wait past the 500 ms audio stall timeout, then push one more frame; segment 0 must close before finish().
    std::this_thread::sleep_for(std::chrono::milliseconds(550));
    if (rewind_muxer_push_video_packet(
            raw, 0, frames[61].annexB.data(), static_cast<int32_t>(frames[61].annexB.size()),
            frames[61].pts100ns, frames[61].isKeyframe ? 1 : 0, err, sizeof(err)) != REWIND_MEDIA_OK)
        return fail(name, std::string("post-stall video failed: ") + err);

    {
        std::lock_guard<std::mutex> lock(cb.mutex);
        if (cb.records.size() != 1 || cb.records[0].sequence != 0)
            return fail(name, "Expected closing segment 0 to finalize after 500 ms audio stall");
    }

    if (rewind_muxer_finish(raw, err, sizeof(err)) != REWIND_MEDIA_OK)
        return fail(name, std::string("finish failed: ") + err);
    return true;
}

bool testConcurrentMultiMonitorStress() {
    const char* name = "ConcurrentStress";
    TempDirGuard dir("concurrent");
    const std::string mon0Dir = dir.childUtf8("mon0");
    const std::string mon1Dir = dir.childUtf8("mon1");

    std::vector<EncodedVideoFrame> frames;
    std::string genErr;
    if (!generateH264Frames(160, 120, 30, 120, 15, 0, frames, genErr))
        return fail(name, genErr);

    RewindMuxerVideoTrackSpec videos[2] = {
        { REWIND_VIDEO_CODEC_H264, 160, 120, 30, 2, mon0Dir.c_str() },
        { REWIND_VIDEO_CODEC_H264, 160, 120, 30, 2, mon1Dir.c_str() },
    };
    RewindMuxerAudioTrackSpec audios[3] = {
        { 0, "system", 192000 },
        { 1, "discord", 192000 },
        { 2, "microphone", 192000 },
    };

    CallbackContext cb;
    RewindSegmentMuxer* raw = nullptr;
    char err[512] = {};
    if (rewind_muxer_create(videos, 2, audios, 3, onSegmentClosed, &cb, &raw, err, sizeof(err)) != REWIND_MEDIA_OK)
        return fail(name, std::string("create failed: ") + err);
    MuxerGuard guard{ raw };
    cb.muxer.store(raw, std::memory_order_release);

    std::atomic<bool> failed{ false };
    std::atomic<bool> done{ false };

    std::thread audioThread([&]() {
        std::vector<float> pcm;
        char localErr[256] = {};
        int64_t pts = 0;
        for (int i = 0; i < 120; ++i) {
            fillInterleaved6Ch(pcm, 1600, pts, 440.0, 0.0, 880.0);
            if (rewind_muxer_push_audio_pcm(raw, pcm.data(), 1600, pts, localErr, sizeof(localErr)) != REWIND_MEDIA_OK) {
                failed.store(true);
                return;
            }
            pts += 1600;
        }
    });

    auto videoWorker = [&](int trackIdx) {
        char localErr[256] = {};
        for (const auto& f : frames) {
            if (rewind_muxer_push_video_packet(
                    raw, trackIdx, f.annexB.data(), static_cast<int32_t>(f.annexB.size()),
                    f.pts100ns, f.isKeyframe ? 1 : 0, localErr, sizeof(localErr)) != REWIND_MEDIA_OK) {
                failed.store(true);
                return;
            }
        }
    };

    std::thread statsThread([&]() {
        while (!done.load(std::memory_order_relaxed)) {
            RewindMuxerStats s{};
            if (rewind_muxer_get_stats(raw, &s) != REWIND_MEDIA_OK) {
                failed.store(true);
                return;
            }
            std::this_thread::yield();
        }
    });

    std::thread v0(videoWorker, 0);
    std::thread v1(videoWorker, 1);
    audioThread.join();
    v0.join();
    v1.join();
    done.store(true, std::memory_order_relaxed);
    statsThread.join();

    if (failed.load()) return fail(name, "Worker thread encountered muxer error");
    if (rewind_muxer_finish(raw, err, sizeof(err)) != REWIND_MEDIA_OK)
        return fail(name, std::string("finish failed: ") + err);
    if (cb.sizeMismatch.load() || cb.statsFailed.load())
        return fail(name, "Callback check failed under concurrency");

    std::vector<int32_t> seqs[2];
    {
        std::lock_guard<std::mutex> lock(cb.mutex);
        for (const auto& r : cb.records) {
            if (r.trackIndex == 0 || r.trackIndex == 1) {
                seqs[r.trackIndex].push_back(r.sequence);
            }
        }
    }
    for (int t = 0; t < 2; ++t) {
        if (seqs[t].size() != 2 || seqs[t][0] != 0 || seqs[t][1] != 1)
            return fail(name, "Expected strictly monotonic sequences [0, 1] for monitor " + std::to_string(t));
    }
    return true;
}

bool testDelayedCallbackOrderingAndConcurrentFinish() {
    const char* name = "DelayedCallbackOrder";
    TempDirGuard dir("delayed-order");
    const std::string mon0Dir = dir.childUtf8("mon0");
    const std::string mon1Dir = dir.childUtf8("mon1");

    std::vector<EncodedVideoFrame> frames;
    std::string genErr;
    // 4.0 s at 30 fps, GOP 15, segment_seconds = 1 -> sequences 0, 1, 2, 3 per monitor.
    if (!generateH264Frames(160, 120, 30, 120, 15, 0, frames, genErr))
        return fail(name, genErr);

    struct DelayedCtx {
        std::mutex mutex;
        std::vector<int32_t> seqs[2];
        std::atomic<bool> inFlight[2]{ false, false };
        std::atomic<bool> overlapDetected{ false };
        std::atomic<bool> sizeMismatch{ false };
    } dctx;

    auto delayedCb = [](const RewindClosedSegmentInfo* segment, void* userData) {
        if (!segment || !userData) return;
        auto* ctx = static_cast<DelayedCtx*>(userData);
        const int t = segment->track_index;
        if (t < 0 || t > 1) return;

        if (ctx->inFlight[t].exchange(true, std::memory_order_acq_rel)) {
            ctx->overlapDetected.store(true, std::memory_order_relaxed);
        }
        // Delay earlier segments so concurrent threads race to finalize later segments.
        if ((t == 0 && segment->sequence == 0) || (t == 1 && segment->sequence == 1)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(80));
        } else if (segment->sequence == 2) {
            std::this_thread::sleep_for(std::chrono::milliseconds(30));
        }
        const int64_t diskBytes = fileSizeUtf8(segment->path_utf8 ? segment->path_utf8 : "");
        if (diskBytes != segment->bytes || diskBytes <= 0) {
            ctx->sizeMismatch.store(true, std::memory_order_relaxed);
        }
        {
            std::lock_guard<std::mutex> lock(ctx->mutex);
            ctx->seqs[t].push_back(segment->sequence);
        }
        ctx->inFlight[t].store(false, std::memory_order_release);
    };

    RewindMuxerVideoTrackSpec videos[2] = {
        { REWIND_VIDEO_CODEC_H264, 160, 120, 30, 1, mon0Dir.c_str() },
        { REWIND_VIDEO_CODEC_H264, 160, 120, 30, 1, mon1Dir.c_str() },
    };
    RewindMuxerAudioTrackSpec audios[3] = {
        { 0, "system", 192000 },
        { 1, "discord", 192000 },
        { 2, "microphone", 192000 },
    };

    RewindSegmentMuxer* raw = nullptr;
    char err[512] = {};
    if (rewind_muxer_create(videos, 2, audios, 3, delayedCb, &dctx, &raw, err, sizeof(err)) != REWIND_MEDIA_OK)
        return fail(name, std::string("create failed: ") + err);
    MuxerGuard guard{ raw };

    std::atomic<bool> failed{ false };
    std::thread audioThread([&]() {
        std::vector<float> pcm;
        char localErr[256] = {};
        int64_t pts = 0;
        for (int i = 0; i < 120; ++i) {
            fillInterleaved6Ch(pcm, 1600, pts, 440.0, 0.0, 880.0);
            if (rewind_muxer_push_audio_pcm(raw, pcm.data(), 1600, pts, localErr, sizeof(localErr)) != REWIND_MEDIA_OK) {
                failed.store(true);
                return;
            }
            pts += 1600;
        }
    });

    auto videoWorker = [&](int trackIdx) {
        char localErr[256] = {};
        for (const auto& f : frames) {
            if (rewind_muxer_push_video_packet(
                    raw, trackIdx, f.annexB.data(), static_cast<int32_t>(f.annexB.size()),
                    f.pts100ns, f.isKeyframe ? 1 : 0, localErr, sizeof(localErr)) != REWIND_MEDIA_OK) {
                failed.store(true);
                return;
            }
        }
    };

    std::thread v0(videoWorker, 0);
    std::thread v1(videoWorker, 1);
    audioThread.join();
    v0.join();
    v1.join();
    if (failed.load()) return fail(name, "Worker thread encountered muxer error");

    // Two concurrent finish() callers must both wait for flushed audio delivery and all callbacks.
    std::atomic<bool> finishSawIncomplete{ false };
    std::atomic<bool> finishFailed{ false };
    auto finishWorker = [&]() {
        char localErr[256] = {};
        if (rewind_muxer_finish(raw, localErr, sizeof(localErr)) != REWIND_MEDIA_OK) {
            finishFailed.store(true);
            return;
        }
        std::lock_guard<std::mutex> lock(dctx.mutex);
        if (dctx.seqs[0].size() != 4 || dctx.seqs[1].size() != 4) {
            finishSawIncomplete.store(true);
        }
    };
    std::thread f1(finishWorker);
    std::thread f2(finishWorker);
    f1.join();
    f2.join();

    if (finishFailed.load()) return fail(name, "Concurrent rewind_muxer_finish failed");
    if (finishSawIncomplete.load()) return fail(name, "rewind_muxer_finish returned before all segment callbacks completed");
    if (dctx.overlapDetected.load()) return fail(name, "Overlapping callbacks detected for the same track");
    if (dctx.sizeMismatch.load()) return fail(name, "Segment file size mismatch inside delayed callback");

    std::lock_guard<std::mutex> lock(dctx.mutex);
    for (int t = 0; t < 2; ++t) {
        if (dctx.seqs[t].size() != 4)
            return fail(name, "Expected 4 segments for monitor " + std::to_string(t));
        for (int32_t seq = 0; seq < 4; ++seq) {
            if (dctx.seqs[t][static_cast<size_t>(seq)] != seq) {
                return fail(name, "Out-of-order callback sequence on monitor " + std::to_string(t) +
                    ": index " + std::to_string(seq) + " got " + std::to_string(dctx.seqs[t][static_cast<size_t>(seq)]));
            }
        }
    }
    return true;
}

bool testRotationOpenFailureLockFreeAndRecovery() {
    const char* name = "RotationFailureRecovery";
    TempDirGuard dir("rot-fail");
    const std::string monDir = dir.utf8();

    std::vector<EncodedVideoFrame> frames;
    std::string genErr;
    // 4.0 s at 30 fps, GOP 15, segment_seconds = 2 -> rotation at frame 60 (2.0 s), recovery at frame 75 (2.5 s).
    if (!generateH264Frames(160, 120, 30, 120, 15, 0, frames, genErr))
        return fail(name, genErr);

    struct FailureCtx {
        std::atomic<RewindSegmentMuxer*> muxer{ nullptr };
        const EncodedVideoFrame* nonKeyframe = nullptr;
        std::atomic<bool> reenteredOk{ false };
        std::mutex mutex;
        std::vector<ClosedRecord> records;
    } fctx;
    fctx.nonKeyframe = &frames[1];

    auto failureCb = [](const RewindClosedSegmentInfo* segment, void* userData) {
        if (!segment || !userData) return;
        auto* ctx = static_cast<FailureCtx*>(userData);
        if (segment->sequence == 0) {
            // Proves track.mutex is NOT held when on_segment_closed fires on the rotation open-failure path:
            // re-entering push_video_packet on the same track would deadlock immediately if track.mutex were held.
            RewindSegmentMuxer* muxer = ctx->muxer.load(std::memory_order_acquire);
            if (muxer && ctx->nonKeyframe) {
                char localErr[256] = {};
                const int32_t rc = rewind_muxer_push_video_packet(
                    muxer,
                    segment->track_index,
                    ctx->nonKeyframe->annexB.data(),
                    static_cast<int32_t>(ctx->nonKeyframe->annexB.size()),
                    2'033'333 * 10,
                    0,
                    localErr,
                    sizeof(localErr));
                if (rc == REWIND_MEDIA_ERR_IO) {
                    ctx->reenteredOk.store(true, std::memory_order_relaxed);
                }
            }
        }
        ClosedRecord rec;
        rec.trackIndex = segment->track_index;
        rec.sequence = segment->sequence;
        rec.startSeconds = segment->start_seconds;
        rec.endSeconds = segment->end_seconds;
        rec.bytes = segment->bytes;
        rec.pathUtf8 = segment->path_utf8 ? segment->path_utf8 : "";
        std::lock_guard<std::mutex> lock(ctx->mutex);
        ctx->records.push_back(std::move(rec));
    };

    RewindMuxerVideoTrackSpec video{ REWIND_VIDEO_CODEC_H264, 160, 120, 30, 2, monDir.c_str() };
    RewindMuxerAudioTrackSpec audio{ 0, "system", 192000 };
    RewindSegmentMuxer* raw = nullptr;
    char err[512] = {};
    if (rewind_muxer_create(&video, 1, &audio, 1, failureCb, &fctx, &raw, err, sizeof(err)) != REWIND_MEDIA_OK)
        return fail(name, std::string("create failed: ") + err);
    MuxerGuard guard{ raw };
    fctx.muxer.store(raw, std::memory_order_release);

    std::vector<float> pcm;
    int64_t nextAudio = 0;
    for (size_t i = 0; i < 60; ++i) {
        fillInterleaved6Ch(pcm, 1600, nextAudio, 440.0, 0.0, 0.0);
        if (rewind_muxer_push_audio_pcm(raw, pcm.data(), 1600, nextAudio, err, sizeof(err)) != REWIND_MEDIA_OK)
            return fail(name, std::string("push_audio_pcm failed: ") + err);
        nextAudio += 1600;
        if (rewind_muxer_push_video_packet(
                raw, 0, frames[i].annexB.data(), static_cast<int32_t>(frames[i].annexB.size()),
                frames[i].pts100ns, frames[i].isKeyframe ? 1 : 0, err, sizeof(err)) != REWIND_MEDIA_OK)
            return fail(name, std::string("initial video failed: ") + err);
    }

    // Create a directory named part00000001.mp4 so avio_open fails deterministically on rotation.
    const std::filesystem::path blockerPath = dir.path / L"part00000001.mp4";
    std::error_code ec;
    std::filesystem::create_directories(blockerPath, ec);
    if (ec) return fail(name, "Failed to create rotation blocker directory");

    const int32_t rotRc = rewind_muxer_push_video_packet(
        raw, 0, frames[60].annexB.data(), static_cast<int32_t>(frames[60].annexB.size()),
        frames[60].pts100ns, 1, err, sizeof(err));
    if (rotRc != REWIND_MEDIA_ERR_IO)
        return fail(name, "Expected REWIND_MEDIA_ERR_IO on failed rotation open, got " + std::to_string(rotRc));
    if (!fctx.reenteredOk.load())
        return fail(name, "Expected non-deadlocking track re-entry returning ERR_IO inside rotation failure callback");

    // Non-keyframe while waiting for recovery must report ERR_IO rather than silently returning OK.
    const int32_t nonKeyRc = rewind_muxer_push_video_packet(
        raw, 0, frames[61].annexB.data(), static_cast<int32_t>(frames[61].annexB.size()),
        frames[61].pts100ns, 0, err, sizeof(err));
    if (nonKeyRc != REWIND_MEDIA_ERR_IO)
        return fail(name, "Expected REWIND_MEDIA_ERR_IO for non-keyframe after failed rotation, got " + std::to_string(nonKeyRc));

    // Remove blocker and verify next keyframe recovers cleanly without permanently wedging the track.
    std::filesystem::remove_all(blockerPath, ec);
    if (ec) return fail(name, "Failed to remove rotation blocker directory");

    for (size_t i = 75; i < frames.size(); ++i) {
        fillInterleaved6Ch(pcm, 1600, nextAudio, 440.0, 0.0, 0.0);
        if (rewind_muxer_push_audio_pcm(raw, pcm.data(), 1600, nextAudio, err, sizeof(err)) != REWIND_MEDIA_OK)
            return fail(name, std::string("recovery audio failed: ") + err);
        nextAudio += 1600;
        if (rewind_muxer_push_video_packet(
                raw, 0, frames[i].annexB.data(), static_cast<int32_t>(frames[i].annexB.size()),
                frames[i].pts100ns, frames[i].isKeyframe ? 1 : 0, err, sizeof(err)) != REWIND_MEDIA_OK)
            return fail(name, std::string("recovery video failed at frame " + std::to_string(i) + ": ") + err);
    }

    if (rewind_muxer_finish(raw, err, sizeof(err)) != REWIND_MEDIA_OK)
        return fail(name, std::string("finish failed: ") + err);

    std::vector<ClosedRecord> records;
    {
        std::lock_guard<std::mutex> lock(fctx.mutex);
        records = fctx.records;
    }
    if (records.size() != 2 || records[0].sequence != 0 || records[1].sequence != 1)
        return fail(name, "Expected recovered sequence [0, 1], got " + std::to_string(records.size()) + " record(s)");

    for (const auto& rec : records) {
        int decoded = 0;
        double vFirst = 0.0, vLast = 0.0;
        std::string decErr;
        if (!decodeVideoFramesAndCheckTimestamps(rec.pathUtf8, decoded, vFirst, vLast, decErr))
            return fail(name, "Decode failed after recovery for " + rec.pathUtf8 + ": " + decErr);
    }
    return true;
}

bool testCrashTruncatedActiveSegment() {
    const char* name = "CrashTruncatedActiveSegment";
    TempDirGuard dir("crash-trunc");
    const std::string monDir = dir.utf8();

    std::vector<EncodedVideoFrame> frames;
    std::string genErr;
    if (!generateH264Frames(160, 120, 30, 75, 15, 0, frames, genErr))
        return fail(name, genErr);

    RewindMuxerVideoTrackSpec video{ REWIND_VIDEO_CODEC_H264, 160, 120, 30, 4, monDir.c_str() };
    RewindMuxerAudioTrackSpec audio{ 0, "system", 192000 };
    RewindSegmentMuxer* raw = nullptr;
    char err[512] = {};
    if (rewind_muxer_create(&video, 1, &audio, 1, nullptr, nullptr, &raw, err, sizeof(err)) != REWIND_MEDIA_OK)
        return fail(name, std::string("create failed: ") + err);
    MuxerGuard guard{ raw };

    std::vector<float> pcm;
    int64_t nextAudio = 0;
    for (size_t i = 0; i < frames.size(); ++i) {
        fillInterleaved6Ch(pcm, 1600, nextAudio, 440.0, 0.0, 0.0);
        if (rewind_muxer_push_audio_pcm(raw, pcm.data(), 1600, nextAudio, err, sizeof(err)) != REWIND_MEDIA_OK)
            return fail(name, std::string("push_audio_pcm failed: ") + err);
        nextAudio += 1600;
        if (rewind_muxer_push_video_packet(
                raw, 0, frames[i].annexB.data(), static_cast<int32_t>(frames[i].annexB.size()),
                frames[i].pts100ns, frames[i].isKeyframe ? 1 : 0, err, sizeof(err)) != REWIND_MEDIA_OK)
            return fail(name, std::string("push_video_packet failed: ") + err);
    }

    // Read active segment BEFORE finish (simulating abrupt process death).
    const std::string livePath = dir.childUtf8("part00000000.mp4");
    const std::string truncPath = dir.childUtf8("truncated.mp4");
    std::ifstream in(utf8ToWide(livePath).c_str(), std::ios::binary);
    std::vector<char> bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    in.close();
    if (bytes.size() < 512)
        return fail(name, "Active fMP4 segment has too few flushed bytes: " + std::to_string(bytes.size()));

    bytes.resize(bytes.size() - 128);
    std::ofstream out(utf8ToWide(truncPath).c_str(), std::ios::binary);
    out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    out.close();

    int decodedVideo = 0;
    double vFirst = 0.0, vLast = 0.0;
    std::string decErr;
    if (!decodeVideoFramesAndCheckTimestamps(truncPath, decodedVideo, vFirst, vLast, decErr))
        return fail(name, "Crash-truncated fMP4 failed to decode: " + decErr);
    if (decodedVideo < 15)
        return fail(name, "Expected >=15 recoverable frames from truncated active fMP4, got " + std::to_string(decodedVideo));

    if (rewind_muxer_finish(raw, err, sizeof(err)) != REWIND_MEDIA_OK)
        return fail(name, std::string("finish failed: ") + err);
    return true;
}

bool testHevcAv1AndExtradataRefresh() {
    const char* name = "HevcAv1AndExtradata";
    TempDirGuard dir("hevc-av1");
    char err[512] = {};

    // Real minimal Annex-B HEVC NALs (128x128 30fps, generated from libx265).
    static const uint8_t kHevcVps[] = {
        0x00, 0x00, 0x00, 0x01, 0x40, 0x01, 0x0c, 0x01, 0xff, 0xff, 0x01, 0x60, 0x00, 0x00, 0x03,
        0x00, 0x90, 0x00, 0x00, 0x03, 0x00, 0x00, 0x03, 0x00, 0x1e, 0x92, 0x80, 0x90
    };
    static const uint8_t kHevcSps[] = {
        0x00, 0x00, 0x00, 0x01, 0x42, 0x01, 0x01, 0x01, 0x60, 0x00, 0x00, 0x03, 0x00, 0x90, 0x00,
        0x00, 0x03, 0x00, 0x00, 0x03, 0x00, 0x1e, 0xa0, 0x10, 0x20, 0x20, 0x59, 0x64, 0xa9, 0x24,
        0xca, 0xf0, 0x16, 0x80, 0x80, 0x00, 0x00, 0x03, 0x00, 0x80, 0x00, 0x00, 0x0f, 0x04
    };
    static const uint8_t kHevcPps[] = {
        0x00, 0x00, 0x00, 0x01, 0x44, 0x01, 0xc1, 0x72, 0xb4, 0x22, 0x40
    };
    static const uint8_t kHevcIdr[] = {
        0x00, 0x00, 0x01, 0x28, 0x01, 0xaf, 0x08, 0x60, 0xf9, 0xee, 0x97, 0x7f, 0xfb, 0x27, 0xdf,
        0xbc, 0xdc, 0x67, 0xc2, 0x13, 0x74, 0x66, 0xbc, 0xba, 0x04, 0xeb, 0x49, 0x28, 0x4c, 0xc0
    };

    std::vector<uint8_t> hevcMissingVps;
    hevcMissingVps.insert(hevcMissingVps.end(), std::begin(kHevcSps), std::end(kHevcSps));
    hevcMissingVps.insert(hevcMissingVps.end(), std::begin(kHevcPps), std::end(kHevcPps));
    hevcMissingVps.insert(hevcMissingVps.end(), std::begin(kHevcIdr), std::end(kHevcIdr));

    std::vector<uint8_t> hevcFull;
    hevcFull.insert(hevcFull.end(), std::begin(kHevcVps), std::end(kHevcVps));
    hevcFull.insert(hevcFull.end(), std::begin(kHevcSps), std::end(kHevcSps));
    hevcFull.insert(hevcFull.end(), std::begin(kHevcPps), std::end(kHevcPps));
    hevcFull.insert(hevcFull.end(), std::begin(kHevcIdr), std::end(kHevcIdr));

    {
        const std::string hevcDir = dir.childUtf8("hevc");
        RewindMuxerVideoTrackSpec v{ REWIND_VIDEO_CODEC_HEVC, 128, 128, 30, 2, hevcDir.c_str() };
        RewindSegmentMuxer* raw = nullptr;
        if (rewind_muxer_create(&v, 1, nullptr, 0, nullptr, nullptr, &raw, err, sizeof(err)) != REWIND_MEDIA_OK)
            return fail(name, std::string("HEVC create failed: ") + err);
        MuxerGuard guard{ raw };

        // Missing VPS must not open segment 0 yet.
        if (rewind_muxer_push_video_packet(raw, 0, hevcMissingVps.data(), static_cast<int32_t>(hevcMissingVps.size()), 0, 1, err, sizeof(err)) != REWIND_MEDIA_OK)
            return fail(name, std::string("HEVC missing-VPS push failed: ") + err);
        if (fileSizeUtf8(dir.childUtf8("hevc/part00000000.mp4")) >= 0)
            return fail(name, "HEVC segment 0 opened without VPS");

        if (rewind_muxer_push_video_packet(raw, 0, hevcFull.data(), static_cast<int32_t>(hevcFull.size()), 333333, 1, err, sizeof(err)) != REWIND_MEDIA_OK)
            return fail(name, std::string("HEVC full push failed: ") + err);
        if (rewind_muxer_finish(raw, err, sizeof(err)) != REWIND_MEDIA_OK)
            return fail(name, std::string("HEVC finish failed: ") + err);

        AVFormatContext* fmt = nullptr;
        const std::string segPath = dir.childUtf8("hevc/part00000000.mp4");
        if (avformat_open_input(&fmt, segPath.c_str(), nullptr, nullptr) < 0 || avformat_find_stream_info(fmt, nullptr) < 0) {
            if (fmt) avformat_close_input(&fmt);
            return fail(name, "Failed to open HEVC segment");
        }
        const bool ok = fmt->nb_streams == 1 && fmt->streams[0]->codecpar->codec_id == AV_CODEC_ID_HEVC &&
            fmt->streams[0]->codecpar->extradata_size > 0;
        avformat_close_input(&fmt);
        if (!ok) return fail(name, "HEVC segment missing valid hvcC extradata");
    }

    // Real minimal AV1 low-overhead bitstream (TD + SeqHdr OBU type 1 + Frame OBU, 128x128 from libaom-av1).
    static const uint8_t kAv1WithSize[] = {
        0x12, 0x00,
        0x0a, 0x0a, 0x00, 0x00, 0x00, 0x03, 0x37, 0xff, 0xe6, 0xd7, 0xc8, 0x02,
        0x32, 0x17, 0x10, 0x00, 0x90, 0x00, 0x00, 0x00, 0xa0, 0x00, 0x20, 0x01,
        0xc5, 0x78, 0xa6, 0xff, 0x6d, 0x77, 0xa9, 0xdd, 0xc8, 0x11, 0x1a, 0xf0, 0x4a
    };
    // Variant containing a single Sequence Header OBU with has_size_field = 0.
    static const uint8_t kAv1SeqHdrNoSize[] = {
        0x08, 0x00, 0x00, 0x00, 0x03, 0x37, 0xff, 0xe6, 0xd7, 0xc8, 0x02
    };

    for (int mode = 0; mode < 2; ++mode) {
        const std::string sub = mode == 0 ? "av1-sized" : "av1-nosize";
        const std::string av1Dir = dir.childUtf8(sub);
        RewindMuxerVideoTrackSpec v{ REWIND_VIDEO_CODEC_AV1, 128, 128, 30, 2, av1Dir.c_str() };
        RewindSegmentMuxer* raw = nullptr;
        if (rewind_muxer_create(&v, 1, nullptr, 0, nullptr, nullptr, &raw, err, sizeof(err)) != REWIND_MEDIA_OK)
            return fail(name, std::string("AV1 create failed: ") + err);
        MuxerGuard guard{ raw };

        const uint8_t* payload = mode == 0 ? kAv1WithSize : kAv1SeqHdrNoSize;
        const int32_t payloadSize = static_cast<int32_t>(mode == 0 ? sizeof(kAv1WithSize) : sizeof(kAv1SeqHdrNoSize));
        if (rewind_muxer_push_video_packet(raw, 0, payload, payloadSize, 0, 1, err, sizeof(err)) != REWIND_MEDIA_OK)
            return fail(name, std::string("AV1 push failed: ") + err);
        if (rewind_muxer_finish(raw, err, sizeof(err)) != REWIND_MEDIA_OK)
            return fail(name, std::string("AV1 finish failed: ") + err);

        AVFormatContext* fmt = nullptr;
        const std::string segPath = dir.childUtf8(sub + "/part00000000.mp4");
        if (avformat_open_input(&fmt, segPath.c_str(), nullptr, nullptr) < 0 || avformat_find_stream_info(fmt, nullptr) < 0) {
            if (fmt) avformat_close_input(&fmt);
            return fail(name, "Failed to open AV1 segment " + sub);
        }
        const bool ok = fmt->nb_streams == 1 && fmt->streams[0]->codecpar->codec_id == AV_CODEC_ID_AV1 &&
            fmt->streams[0]->codecpar->extradata_size > 0;
        avformat_close_input(&fmt);
        if (!ok) return fail(name, "AV1 segment missing valid av1C extradata in " + sub);
    }

    // Verify H.264 extradata refresh on later keyframe triggers a fresh segment with updated avcC.
    {
        std::vector<EncodedVideoFrame> framesA, framesB;
        std::string genErr;
        if (!generateH264Frames(160, 120, 30, 15, 15, 0, framesA, genErr) ||
            !generateH264Frames(192, 144, 30, 15, 15, 5LL * (kTicksPerSecond100ns / 10), framesB, genErr))
            return fail(name, genErr);

        const std::string refreshDir = dir.childUtf8("refresh");
        RewindMuxerVideoTrackSpec v{ REWIND_VIDEO_CODEC_H264, 160, 120, 30, 4, refreshDir.c_str() };
        CallbackContext cb;
        RewindSegmentMuxer* raw = nullptr;
        if (rewind_muxer_create(&v, 1, nullptr, 0, onSegmentClosed, &cb, &raw, err, sizeof(err)) != REWIND_MEDIA_OK)
            return fail(name, std::string("refresh create failed: ") + err);
        MuxerGuard guard{ raw };

        for (const auto& f : framesA) {
            if (rewind_muxer_push_video_packet(raw, 0, f.annexB.data(), static_cast<int32_t>(f.annexB.size()), f.pts100ns, f.isKeyframe ? 1 : 0, err, sizeof(err)) != REWIND_MEDIA_OK)
                return fail(name, std::string("refresh A push failed: ") + err);
        }
        // Video-only rotation on changed parameter sets must close segment 0 immediately.
        if (rewind_muxer_push_video_packet(raw, 0, framesB[0].annexB.data(), static_cast<int32_t>(framesB[0].annexB.size()), framesB[0].pts100ns, 1, err, sizeof(err)) != REWIND_MEDIA_OK)
            return fail(name, std::string("refresh B push failed: ") + err);
        {
            std::lock_guard<std::mutex> lock(cb.mutex);
            if (cb.records.size() != 1)
                return fail(name, "Expected immediate segment 0 close on extradata change with 0 audio tracks");
        }
        if (rewind_muxer_finish(raw, err, sizeof(err)) != REWIND_MEDIA_OK)
            return fail(name, std::string("refresh finish failed: ") + err);

        auto readExtradata = [](const std::string& p) -> std::vector<uint8_t> {
            AVFormatContext* fmt = nullptr;
            if (avformat_open_input(&fmt, p.c_str(), nullptr, nullptr) < 0) return {};
            avformat_find_stream_info(fmt, nullptr);
            std::vector<uint8_t> data;
            if (fmt->nb_streams > 0 && fmt->streams[0]->codecpar->extradata_size > 0) {
                data.assign(
                    fmt->streams[0]->codecpar->extradata,
                    fmt->streams[0]->codecpar->extradata + fmt->streams[0]->codecpar->extradata_size);
            }
            avformat_close_input(&fmt);
            return data;
        };
        const auto ext0 = readExtradata(dir.childUtf8("refresh/part00000000.mp4"));
        const auto ext1 = readExtradata(dir.childUtf8("refresh/part00000001.mp4"));
        if (ext0.empty() || ext1.empty() || ext0 == ext1)
            return fail(name, "Expected refreshed avcC extradata in part00000001.mp4 to differ from part00000000.mp4");
    }

    return true;
}

bool testUtf8DirAndZeroAudioImmediateClose() {
    const char* name = "Utf8DirZeroAudio";
    // Cyrillic folder name verifies UTF-8 path handling across FFmpeg avio_open and Win32 file size query.
    TempDirGuard dir("запись-тест");
    const std::string monDir = dir.utf8();

    std::vector<EncodedVideoFrame> frames;
    std::string genErr;
    if (!generateH264Frames(160, 120, 30, 75, 15, 0, frames, genErr))
        return fail(name, genErr);

    RewindMuxerVideoTrackSpec video{ REWIND_VIDEO_CODEC_H264, 160, 120, 30, 2, monDir.c_str() };
    CallbackContext cb;
    RewindSegmentMuxer* raw = nullptr;
    char err[512] = {};
    if (rewind_muxer_create(&video, 1, nullptr, 0, onSegmentClosed, &cb, &raw, err, sizeof(err)) != REWIND_MEDIA_OK)
        return fail(name, std::string("create failed: ") + err);
    MuxerGuard guard{ raw };

    bool closedBeforeFinish = false;
    for (const auto& f : frames) {
        if (rewind_muxer_push_video_packet(raw, 0, f.annexB.data(), static_cast<int32_t>(f.annexB.size()), f.pts100ns, f.isKeyframe ? 1 : 0, err, sizeof(err)) != REWIND_MEDIA_OK)
            return fail(name, std::string("push failed: ") + err);
        std::lock_guard<std::mutex> lock(cb.mutex);
        if (!cb.records.empty()) closedBeforeFinish = true;
    }
    if (!closedBeforeFinish)
        return fail(name, "With audio_track_count==0, segment 0 must close immediately on rotation");

    if (rewind_muxer_finish(raw, err, sizeof(err)) != REWIND_MEDIA_OK)
        return fail(name, std::string("finish failed: ") + err);
    if (cb.sizeMismatch.load())
        return fail(name, "Size mismatch on UTF-8 segment path");

    int decoded = 0;
    double v0 = 0.0, v1 = 0.0;
    std::string decErr;
    if (!decodeVideoFramesAndCheckTimestamps(dir.childUtf8("part00000000.mp4"), decoded, v0, v1, decErr))
        return fail(name, "Failed to decode segment from UTF-8 directory: " + decErr);
    return true;
}

} // namespace

int main() {
    av_log_set_level(AV_LOG_QUIET);

    if (!testInvalidArgs()) return 1;
    if (!testTwoMonitorsThreeAacFiveSeconds()) return 1;
    if (!testTimestampsPast100000Seconds()) return 1;
    if (!testPreKeyframeBufferAndStandbyJump()) return 1;
    if (!testAudioStallClosesPendingSegment()) return 1;
    if (!testConcurrentMultiMonitorStress()) return 1;
    if (!testDelayedCallbackOrderingAndConcurrentFinish()) return 1;
    if (!testRotationOpenFailureLockFreeAndRecovery()) return 1;
    if (!testCrashTruncatedActiveSegment()) return 1;
    if (!testHevcAv1AndExtradataRefresh()) return 1;
    if (!testUtf8DirAndZeroAudioImmediateClose()) return 1;
    return 0;
}
