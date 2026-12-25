#include "MediaCore.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/channel_layout.h>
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
constexpr int kSampleRate = REWIND_AUDIO_SAMPLE_RATE;
constexpr int kOutChannels = REWIND_AUDIO_OUTPUT_CHANNELS;

struct TrackSpec {
    double freqHz;
    double durationSec;
};

struct TempFileGuard {
    std::vector<std::string> paths;
    ~TempFileGuard() {
        for (const std::string& p : paths) {
            DeleteFileA(p.c_str());
        }
    }
};

struct DecoderGuard {
    RewindAudioDecoder* ptr = nullptr;
    ~DecoderGuard() { rewind_audio_decoder_close(ptr); }
};

std::string makeTempPath(const char* name) {
    char dir[MAX_PATH] = {};
    const DWORD len = GetTempPathA(MAX_PATH, dir);
    std::string result(len > 0 ? dir : ".\\");
    if (!result.empty() && result.back() != '\\' && result.back() != '/') result.push_back('\\');
    result += "rewind-audio-test-" + std::to_string(GetCurrentProcessId()) + "-" + name;
    return result;
}

bool createMultiTrackAacMp4(const std::string& path, const std::vector<TrackSpec>& tracks, std::string& error) {
    AVFormatContext* fmt = nullptr;
    int err = avformat_alloc_output_context2(&fmt, nullptr, "mp4", path.c_str());
    if (err < 0 || !fmt) {
        error = "avformat_alloc_output_context2 failed";
        return false;
    }

    const AVCodec* aac = avcodec_find_encoder_by_name("aac");
    if (!aac) {
        avformat_free_context(fmt);
        error = "LGPL native aac encoder not found";
        return false;
    }

    struct EncTrack {
        AVStream* stream = nullptr;
        AVCodecContext* ctx = nullptr;
        double freqHz = 0.0;
        int64_t totalSamples = 0;
        int64_t nextPts = 0;
        bool flushed = false;
    };

    std::vector<EncTrack> encs(tracks.size());
    bool ok = true;
    for (size_t i = 0; i < tracks.size(); ++i) {
        EncTrack& t = encs[i];
        t.freqHz = tracks[i].freqHz;
        t.totalSamples = static_cast<int64_t>(std::llround(tracks[i].durationSec * kSampleRate));
        t.stream = avformat_new_stream(fmt, nullptr);
        t.ctx = avcodec_alloc_context3(aac);
        if (!t.stream || !t.ctx) {
            error = "Failed to allocate stream or encoder context";
            ok = false;
            break;
        }
        t.ctx->sample_fmt = AV_SAMPLE_FMT_FLTP;
        t.ctx->sample_rate = kSampleRate;
        t.ctx->bit_rate = 192000;
        av_channel_layout_default(&t.ctx->ch_layout, 2);
        t.ctx->time_base = AVRational{ 1, kSampleRate };
        if (fmt->oformat->flags & AVFMT_GLOBALHEADER) {
            t.ctx->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
        }
        if (avcodec_open2(t.ctx, aac, nullptr) < 0) {
            error = "avcodec_open2(aac) failed";
            ok = false;
            break;
        }
        if (avcodec_parameters_from_context(t.stream->codecpar, t.ctx) < 0) {
            error = "avcodec_parameters_from_context failed";
            ok = false;
            break;
        }
        t.stream->time_base = t.ctx->time_base;
    }

    if (ok && !(fmt->oformat->flags & AVFMT_NOFILE)) {
        if (avio_open(&fmt->pb, path.c_str(), AVIO_FLAG_WRITE) < 0) {
            error = "avio_open failed";
            ok = false;
        }
    }
    if (ok && avformat_write_header(fmt, nullptr) < 0) {
        error = "avformat_write_header failed";
        ok = false;
    }

    AVFrame* frame = av_frame_alloc();
    AVPacket* pkt = av_packet_alloc();
    if (!frame || !pkt) {
        error = "Failed to allocate frame/packet";
        ok = false;
    }

    auto drainEncoder = [&](EncTrack& t) -> bool {
        while (true) {
            int recErr = avcodec_receive_packet(t.ctx, pkt);
            if (recErr == AVERROR(EAGAIN) || recErr == AVERROR_EOF) return true;
            if (recErr < 0) {
                error = "avcodec_receive_packet failed";
                return false;
            }
            av_packet_rescale_ts(pkt, t.ctx->time_base, t.stream->time_base);
            pkt->stream_index = t.stream->index;
            if (av_interleaved_write_frame(fmt, pkt) < 0) {
                av_packet_unref(pkt);
                error = "av_interleaved_write_frame failed";
                return false;
            }
            av_packet_unref(pkt);
        }
    };

    while (ok) {
        bool anyActive = false;
        for (EncTrack& t : encs) {
            if (t.flushed) continue;
            anyActive = true;
            if (t.nextPts >= t.totalSamples) {
                if (avcodec_send_frame(t.ctx, nullptr) < 0 || !drainEncoder(t)) {
                    ok = false;
                    break;
                }
                t.flushed = true;
                continue;
            }

            const int frameSize = t.ctx->frame_size > 0 ? t.ctx->frame_size : 1024;
            const int nb = static_cast<int>((std::min)(static_cast<int64_t>(frameSize), t.totalSamples - t.nextPts));
            av_frame_unref(frame);
            frame->format = t.ctx->sample_fmt;
            frame->sample_rate = t.ctx->sample_rate;
            frame->nb_samples = nb;
            av_channel_layout_copy(&frame->ch_layout, &t.ctx->ch_layout);
            if (av_frame_get_buffer(frame, 0) < 0) {
                error = "av_frame_get_buffer failed";
                ok = false;
                break;
            }

            float* left = reinterpret_cast<float*>(frame->data[0]);
            float* right = reinterpret_cast<float*>(frame->data[1]);
            for (int n = 0; n < nb; ++n) {
                const double sec = static_cast<double>(t.nextPts + n) / static_cast<double>(kSampleRate);
                const float value = static_cast<float>(0.5 * std::sin(2.0 * kPi * t.freqHz * sec));
                left[n] = value;
                right[n] = value;
            }
            frame->pts = t.nextPts;
            t.nextPts += nb;

            if (avcodec_send_frame(t.ctx, frame) < 0 || !drainEncoder(t)) {
                ok = false;
                break;
            }
        }
        if (!anyActive) break;
    }

    if (ok && av_write_trailer(fmt) < 0) {
        error = "av_write_trailer failed";
        ok = false;
    }

    av_frame_free(&frame);
    av_packet_free(&pkt);
    for (EncTrack& t : encs) {
        avcodec_free_context(&t.ctx);
    }
    if (!(fmt->oformat->flags & AVFMT_NOFILE) && fmt->pb) {
        avio_closep(&fmt->pb);
    }
    avformat_free_context(fmt);
    return ok;
}

struct ToneFit {
    double amplitude = 0.0;
    double phaseRad = 0.0;
};

ToneFit measureTone(const float* interleaved6ch, int frames, int channel, double freqHz) {
    double sumCos = 0.0;
    double sumSin = 0.0;
    const double omega = 2.0 * kPi * freqHz / static_cast<double>(kSampleRate);
    for (int i = 0; i < frames; ++i) {
        const double x = static_cast<double>(interleaved6ch[i * kOutChannels + channel]);
        const double angle = omega * static_cast<double>(i);
        sumCos += x * std::cos(angle);
        sumSin += x * std::sin(angle);
    }
    const double scale = 2.0 / static_cast<double>(frames);
    const double re = sumCos * scale;
    const double im = sumSin * scale;
    // For x[n] = A * sin(omega * n + phi) = A * (sin(phi) cos + cos(phi) sin):
    return ToneFit{ std::hypot(re, im), std::atan2(re, im) };
}

double wrapRad(double rad) {
    while (rad > kPi) rad -= 2.0 * kPi;
    while (rad < -kPi) rad += 2.0 * kPi;
    return rad;
}

double maxAbsChannel(const float* interleaved6ch, int frames, int channel) {
    double peak = 0.0;
    for (int i = 0; i < frames; ++i) {
        peak = (std::max)(peak, static_cast<double>(std::fabs(interleaved6ch[i * kOutChannels + channel])));
    }
    return peak;
}

int readExactFrames(RewindAudioDecoder* decoder, std::vector<float>& out, int targetFrames) {
    out.assign(static_cast<size_t>(targetFrames) * kOutChannels, 0.0f);
    int total = 0;
    char err[512] = {};
    while (total < targetFrames) {
        int got = 0;
        const int32_t st = rewind_audio_decoder_read_frames(
            decoder,
            out.data() + static_cast<size_t>(total) * kOutChannels,
            targetFrames - total,
            &got,
            err,
            static_cast<int32_t>(sizeof(err)));
        if (st == REWIND_MEDIA_EOF) {
            total += got;
            break;
        }
        if (st != REWIND_MEDIA_OK) {
            std::fprintf(stderr, "read_frames failed (%d): %s\n", st, err);
            return -1;
        }
        total += got;
    }
    return total;
}

bool checkErrorCases(const std::string& fixturePath) {
    char err[512] = {};
    RewindAudioDecoder* raw = nullptr;
    if (rewind_audio_decoder_open(nullptr, &raw, err, sizeof(err)) != REWIND_MEDIA_ERR_INVALID_ARG) {
        std::fprintf(stderr, "Expected INVALID_ARG for null sources\n");
        return false;
    }

    rewind_audio_decoder_close(nullptr);

    RewindAudioSourceSpec badOrdinal[3] = { { fixturePath.c_str(), -1 }, { nullptr, 0 }, { nullptr, 0 } };
    if (rewind_audio_decoder_open(badOrdinal, &raw, err, sizeof(err)) != REWIND_MEDIA_ERR_INVALID_ARG) {
        std::fprintf(stderr, "Expected INVALID_ARG for negative ordinal\n");
        return false;
    }

    RewindAudioSourceSpec outOfRange[3] = { { fixturePath.c_str(), 5 }, { nullptr, 0 }, { nullptr, 0 } };
    if (rewind_audio_decoder_open(outOfRange, &raw, err, sizeof(err)) != REWIND_MEDIA_ERR_FORMAT) {
        std::fprintf(stderr, "Expected FORMAT error for missing stream ordinal\n");
        return false;
    }

    RewindAudioSourceSpec missingFile[3] = { { "C:\\__rewind_nonexistent_audio_fixture__.mp4", 0 }, { nullptr, 0 }, { nullptr, 0 } };
    if (rewind_audio_decoder_open(missingFile, &raw, err, sizeof(err)) != REWIND_MEDIA_ERR_IO) {
        std::fprintf(stderr, "Expected IO error for missing file\n");
        return false;
    }

    RewindAudioSourceSpec allSilent[3] = { { nullptr, 0 }, { "", 0 }, { nullptr, 0 } };
    DecoderGuard silentDecoder;
    if (rewind_audio_decoder_open(allSilent, &silentDecoder.ptr, err, sizeof(err)) != REWIND_MEDIA_OK) {
        std::fprintf(stderr, "Expected OK for all-silent decoder: %s\n", err);
        return false;
    }
    float buf[6 * 64] = {};
    int32_t got = -1;
    if (rewind_audio_decoder_read_frames(silentDecoder.ptr, buf, 64, &got, err, sizeof(err)) != REWIND_MEDIA_EOF || got != 0) {
        std::fprintf(stderr, "Expected immediate EOF with 0 frames for all-silent decoder\n");
        return false;
    }
    return true;
}

bool checkThreeTrackSeeks(const std::string& path) {
    // Use mixed slash separator on slot 1 to exercise path deduplication normalization.
    std::string altPath = path;
    std::replace(altPath.begin(), altPath.end(), '\\', '/');

    RewindAudioSourceSpec sources[3] = {
        { path.c_str(), 0 },
        { altPath.c_str(), 1 },
        { path.c_str(), 2 },
    };

    char err[512] = {};
    DecoderGuard decoder;
    if (rewind_audio_decoder_open(sources, &decoder.ptr, err, sizeof(err)) != REWIND_MEDIA_OK) {
        std::fprintf(stderr, "open 3-track fixture failed: %s\n", err);
        return false;
    }

    constexpr std::array<double, 3> freqs = { 440.0, 660.0, 880.0 };
    constexpr std::array<double, 20> seekPositions = {
        0.00, 2.37, 0.51, 3.12, 1.25,
        0.03, 2.89, 1.77, 0.88, 3.45,
        1.00, 2.00, 0.15, 2.61, 1.43,
        3.01, 0.72, 2.19, 1.64, 0.33,
    };

    std::vector<float> pcm;
    std::vector<double> seekMs;
    seekMs.reserve(seekPositions.size());

    constexpr int readWindow = 2048;
    for (double target : seekPositions) {
        const auto t0 = std::chrono::steady_clock::now();
        if (rewind_audio_decoder_seek(decoder.ptr, target, err, sizeof(err)) != REWIND_MEDIA_OK) {
            std::fprintf(stderr, "seek(%.3f) failed: %s\n", target, err);
            return false;
        }
        const int got = readExactFrames(decoder.ptr, pcm, readWindow);
        const auto t1 = std::chrono::steady_clock::now();
        seekMs.push_back(std::chrono::duration<double, std::milli>(t1 - t0).count());

        if (got != readWindow) {
            std::fprintf(stderr, "seek(%.3f) read %d frames, expected %d\n", target, got, readWindow);
            return false;
        }

        std::array<double, 3> sampleOffsets = {};
        for (int slot = 0; slot < 3; ++slot) {
            for (int side = 0; side < 2; ++side) {
                const int ch = slot * 2 + side;
                const ToneFit own = measureTone(pcm.data(), readWindow, ch, freqs[static_cast<size_t>(slot)]);
                if (own.amplitude < 0.35) {
                    std::fprintf(stderr, "seek(%.3f) slot %d ch %d weak target tone %.3f\n", target, slot, ch, own.amplitude);
                    return false;
                }
                for (int other = 0; other < 3; ++other) {
                    if (other == slot) continue;
                    const ToneFit cross = measureTone(pcm.data(), readWindow, ch, freqs[static_cast<size_t>(other)]);
                    if (cross.amplitude > 0.04) {
                        std::fprintf(stderr, "seek(%.3f) slot %d ch %d crosstalk %.3f from %.0f Hz\n",
                            target, slot, ch, cross.amplitude, freqs[static_cast<size_t>(other)]);
                        return false;
                    }
                }
                if (side == 0) {
                    const double expectedPhase = wrapRad(2.0 * kPi * freqs[static_cast<size_t>(slot)] * target);
                    const double phaseError = wrapRad(own.phaseRad - expectedPhase);
                    sampleOffsets[static_cast<size_t>(slot)] = (phaseError / (2.0 * kPi * freqs[static_cast<size_t>(slot)])) * kSampleRate;
                }
            }
        }

        for (int slot = 0; slot < 3; ++slot) {
            if (std::fabs(sampleOffsets[static_cast<size_t>(slot)]) > 4.0) {
                std::fprintf(stderr, "seek(%.3f) slot %d sample offset %.2f exceeds tolerance\n",
                    target, slot, sampleOffsets[static_cast<size_t>(slot)]);
                return false;
            }
        }
        const double maxPairSkew = (std::max)({
            std::fabs(sampleOffsets[0] - sampleOffsets[1]),
            std::fabs(sampleOffsets[1] - sampleOffsets[2]),
            std::fabs(sampleOffsets[0] - sampleOffsets[2]),
        });
        if (maxPairSkew > 2.0) {
            std::fprintf(stderr, "seek(%.3f) inter-track skew %.2f samples exceeds tolerance\n", target, maxPairSkew);
            return false;
        }
    }

    std::sort(seekMs.begin(), seekMs.end());
    const double medianMs = seekMs[seekMs.size() / 2];
    const double maxMs = seekMs.back();
    if (medianMs > 50.0) {
        std::fprintf(stderr, "Median seek+prime latency %.2f ms exceeded 50 ms budget\n", medianMs);
        return false;
    }
    std::printf("  20x seek+read(2048f): median=%.2f ms max=%.2f ms\n", medianMs, maxMs);

    // Seek past EOF must cleanly return EOF with 0 frames.
    if (rewind_audio_decoder_seek(decoder.ptr, 10.0, err, sizeof(err)) != REWIND_MEDIA_OK) {
        std::fprintf(stderr, "seek past EOF failed: %s\n", err);
        return false;
    }
    int32_t gotPastEnd = -1;
    pcm.assign(static_cast<size_t>(512) * kOutChannels, 1.0f);
    if (rewind_audio_decoder_read_frames(decoder.ptr, pcm.data(), 512, &gotPastEnd, err, sizeof(err)) != REWIND_MEDIA_EOF || gotPastEnd != 0) {
        std::fprintf(stderr, "Expected EOF(0) past file end, got %d frames\n", gotPastEnd);
        return false;
    }
    return true;
}

bool checkInactiveSlotSilence(const std::string& path) {
    RewindAudioSourceSpec sources[3] = {
        { path.c_str(), 0 },
        { nullptr, 0 },
        { "", 0 },
    };
    char err[512] = {};
    DecoderGuard decoder;
    if (rewind_audio_decoder_open(sources, &decoder.ptr, err, sizeof(err)) != REWIND_MEDIA_OK) {
        std::fprintf(stderr, "open inactive-slot test failed: %s\n", err);
        return false;
    }

    std::vector<float> pcm;
    const int got = readExactFrames(decoder.ptr, pcm, 4096);
    if (got != 4096) {
        std::fprintf(stderr, "inactive-slot read got %d frames\n", got);
        return false;
    }
    if (measureTone(pcm.data(), 4096, 0, 440.0).amplitude < 0.35 ||
        measureTone(pcm.data(), 4096, 1, 440.0).amplitude < 0.35) {
        std::fprintf(stderr, "inactive-slot test lost active slot 0 tone\n");
        return false;
    }
    for (int ch = 2; ch < 6; ++ch) {
        if (maxAbsChannel(pcm.data(), 4096, ch) != 0.0) {
            std::fprintf(stderr, "inactive channel %d was not exact silence\n", ch);
            return false;
        }
    }
    return true;
}

bool checkUnequalTracksAndExternalFiles(const std::string& unequalPath, const std::string& extSysPath, const std::string& extMicPath) {
    char err[512] = {};

    // Case 1: Unequal tracks in a shared MP4 (slot 0 = 2.0s @ 440 Hz, slot 1 = 0.8s @ 660 Hz, slot 2 inactive).
    {
        RewindAudioSourceSpec shared[3] = {
            { unequalPath.c_str(), 0 },
            { unequalPath.c_str(), 1 },
            { nullptr, 0 },
        };
        DecoderGuard decoder;
        if (rewind_audio_decoder_open(shared, &decoder.ptr, err, sizeof(err)) != REWIND_MEDIA_OK) {
            std::fprintf(stderr, "open unequal shared fixture failed: %s\n", err);
            return false;
        }

        std::vector<float> all;
        std::vector<float> chunk(static_cast<size_t>(1024) * kOutChannels);
        bool hitEof = false;
        for (int iter = 0; iter < 300; ++iter) {
            int32_t got = 0;
            const int32_t st = rewind_audio_decoder_read_frames(decoder.ptr, chunk.data(), 1024, &got, err, sizeof(err));
            if (st == REWIND_MEDIA_EOF) {
                hitEof = (got == 0);
                break;
            }
            if (st != REWIND_MEDIA_OK) {
                std::fprintf(stderr, "unequal shared read failed (%d): %s\n", st, err);
                return false;
            }
            all.insert(all.end(), chunk.begin(), chunk.begin() + static_cast<size_t>(got) * kOutChannels);
        }
        const int totalFrames = static_cast<int>(all.size() / kOutChannels);
        if (!hitEof || totalFrames < static_cast<int>(1.9 * kSampleRate)) {
            std::fprintf(stderr, "unequal shared EOF check failed (eof=%d totalFrames=%d)\n", hitEof, totalFrames);
            return false;
        }

        const float* early = all.data() + static_cast<size_t>(0.2 * kSampleRate) * kOutChannels;
        const float* late = all.data() + static_cast<size_t>(1.2 * kSampleRate) * kOutChannels;
        if (measureTone(early, 2048, 0, 440.0).amplitude < 0.35 || measureTone(early, 2048, 2, 660.0).amplitude < 0.35) {
            std::fprintf(stderr, "unequal shared early window missing tones\n");
            return false;
        }
        if (measureTone(late, 2048, 0, 440.0).amplitude < 0.35 || maxAbsChannel(late, 2048, 2) != 0.0 || maxAbsChannel(late, 2048, 3) != 0.0) {
            std::fprintf(stderr, "unequal shared late window did not silence ended slot 1 while playing slot 0\n");
            return false;
        }
        if (maxAbsChannel(all.data(), totalFrames, 4) != 0.0 || maxAbsChannel(all.data(), totalFrames, 5) != 0.0) {
            std::fprintf(stderr, "unequal shared inactive slot 2 was not silent\n");
            return false;
        }

        if (rewind_audio_decoder_seek(decoder.ptr, 1.2, err, sizeof(err)) != REWIND_MEDIA_OK) {
            std::fprintf(stderr, "unequal shared seek(1.2) failed: %s\n", err);
            return false;
        }
        std::vector<float> tail;
        if (readExactFrames(decoder.ptr, tail, 2048) != 2048 ||
            measureTone(tail.data(), 2048, 0, 440.0).amplitude < 0.35 ||
            maxAbsChannel(tail.data(), 2048, 2) != 0.0) {
            std::fprintf(stderr, "unequal shared seek(1.2) check failed\n");
            return false;
        }
    }

    // Case 2: Separate legacy external audio files per slot (slot 0 = 1.5s @ 440 Hz, slot 1 inactive, slot 2 = 0.7s @ 880 Hz).
    {
        RewindAudioSourceSpec external[3] = {
            { extSysPath.c_str(), 0 },
            { nullptr, 0 },
            { extMicPath.c_str(), 0 },
        };
        DecoderGuard decoder;
        if (rewind_audio_decoder_open(external, &decoder.ptr, err, sizeof(err)) != REWIND_MEDIA_OK) {
            std::fprintf(stderr, "open legacy external files failed: %s\n", err);
            return false;
        }

        std::vector<float> all;
        std::vector<float> chunk(static_cast<size_t>(1024) * kOutChannels);
        bool hitEof = false;
        for (int iter = 0; iter < 300; ++iter) {
            int32_t got = 0;
            const int32_t st = rewind_audio_decoder_read_frames(decoder.ptr, chunk.data(), 1024, &got, err, sizeof(err));
            if (st == REWIND_MEDIA_EOF) {
                hitEof = (got == 0);
                break;
            }
            if (st != REWIND_MEDIA_OK) {
                std::fprintf(stderr, "external read failed (%d): %s\n", st, err);
                return false;
            }
            all.insert(all.end(), chunk.begin(), chunk.begin() + static_cast<size_t>(got) * kOutChannels);
        }
        const int totalFrames = static_cast<int>(all.size() / kOutChannels);
        if (!hitEof || totalFrames < static_cast<int>(1.4 * kSampleRate)) {
            std::fprintf(stderr, "external EOF check failed (eof=%d totalFrames=%d)\n", hitEof, totalFrames);
            return false;
        }
        const float* early = all.data() + static_cast<size_t>(0.2 * kSampleRate) * kOutChannels;
        const float* late = all.data() + static_cast<size_t>(1.0 * kSampleRate) * kOutChannels;
        if (measureTone(early, 2048, 0, 440.0).amplitude < 0.35 || measureTone(early, 2048, 4, 880.0).amplitude < 0.35) {
            std::fprintf(stderr, "external early window missing tones\n");
            return false;
        }
        if (measureTone(late, 2048, 0, 440.0).amplitude < 0.35 || maxAbsChannel(late, 2048, 4) != 0.0 || maxAbsChannel(late, 2048, 5) != 0.0) {
            std::fprintf(stderr, "external late window did not silence ended slot 2\n");
            return false;
        }
        if (maxAbsChannel(all.data(), totalFrames, 2) != 0.0 || maxAbsChannel(all.data(), totalFrames, 3) != 0.0) {
            std::fprintf(stderr, "external inactive slot 1 was not silent\n");
            return false;
        }
    }

    return true;
}

bool createVideoAndThreeTrackAacMp4(const std::string& path, double durationSec, std::string& error) {
    AVFormatContext* fmt = nullptr;
    if (avformat_alloc_output_context2(&fmt, nullptr, "mp4", path.c_str()) < 0 || !fmt) {
        error = "avformat_alloc_output_context2 failed for video+audio fixture";
        return false;
    }

    const AVCodec* videoCodec = avcodec_find_encoder(AV_CODEC_ID_MPEG4);
    const AVCodec* aac = avcodec_find_encoder_by_name("aac");
    if (!videoCodec || !aac) {
        avformat_free_context(fmt);
        error = "Required LGPL mpeg4/aac encoders not found";
        return false;
    }

    constexpr int kWidth = 640;
    constexpr int kHeight = 360;
    constexpr int kFps = 30;
    const int totalVideoFrames = static_cast<int>(std::llround(durationSec * kFps));
    const int64_t totalAudioSamples = static_cast<int64_t>(std::llround(durationSec * kSampleRate));

    AVStream* videoStream = avformat_new_stream(fmt, nullptr);
    AVCodecContext* videoCtx = avcodec_alloc_context3(videoCodec);
    if (!videoStream || !videoCtx) {
        avcodec_free_context(&videoCtx);
        avformat_free_context(fmt);
        error = "Failed to allocate video stream/context";
        return false;
    }
    videoCtx->codec_id = AV_CODEC_ID_MPEG4;
    videoCtx->width = kWidth;
    videoCtx->height = kHeight;
    videoCtx->time_base = AVRational{ 1, kFps };
    videoCtx->framerate = AVRational{ kFps, 1 };
    videoCtx->pix_fmt = AV_PIX_FMT_YUV420P;
    videoCtx->gop_size = kFps * 2;
    videoCtx->bit_rate = 2000000;
    if (fmt->oformat->flags & AVFMT_GLOBALHEADER) {
        videoCtx->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
    }

    bool ok = true;
    if (avcodec_open2(videoCtx, videoCodec, nullptr) < 0 ||
        avcodec_parameters_from_context(videoStream->codecpar, videoCtx) < 0) {
        error = "Failed to initialize mpeg4 video encoder";
        ok = false;
    }
    videoStream->time_base = videoCtx->time_base;

    struct EncTrack {
        AVStream* stream = nullptr;
        AVCodecContext* ctx = nullptr;
        double freqHz = 0.0;
        int64_t nextPts = 0;
        bool flushed = false;
    };
    const std::array<double, 3> freqs = { 440.0, 660.0, 880.0 };
    std::array<EncTrack, 3> encs;
    for (size_t i = 0; ok && i < 3; ++i) {
        EncTrack& t = encs[i];
        t.freqHz = freqs[i];
        t.stream = avformat_new_stream(fmt, nullptr);
        t.ctx = avcodec_alloc_context3(aac);
        if (!t.stream || !t.ctx) {
            error = "Failed to allocate audio stream/context";
            ok = false;
            break;
        }
        t.ctx->sample_fmt = AV_SAMPLE_FMT_FLTP;
        t.ctx->sample_rate = kSampleRate;
        t.ctx->bit_rate = 192000;
        av_channel_layout_default(&t.ctx->ch_layout, 2);
        t.ctx->time_base = AVRational{ 1, kSampleRate };
        if (fmt->oformat->flags & AVFMT_GLOBALHEADER) {
            t.ctx->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
        }
        if (avcodec_open2(t.ctx, aac, nullptr) < 0 ||
            avcodec_parameters_from_context(t.stream->codecpar, t.ctx) < 0) {
            error = "Failed to initialize aac encoder";
            ok = false;
            break;
        }
        t.stream->time_base = t.ctx->time_base;
    }

    if (ok && !(fmt->oformat->flags & AVFMT_NOFILE) && avio_open(&fmt->pb, path.c_str(), AVIO_FLAG_WRITE) < 0) {
        error = "avio_open failed for video+audio fixture";
        ok = false;
    }
    if (ok && avformat_write_header(fmt, nullptr) < 0) {
        error = "avformat_write_header failed for video+audio fixture";
        ok = false;
    }

    AVFrame* vframe = av_frame_alloc();
    AVFrame* aframe = av_frame_alloc();
    AVPacket* pkt = av_packet_alloc();
    if (!vframe || !aframe || !pkt) {
        error = "Failed to allocate frames/packet";
        ok = false;
    }

    auto drain = [&](AVCodecContext* ctx, AVStream* st) -> bool {
        while (true) {
            const int recErr = avcodec_receive_packet(ctx, pkt);
            if (recErr == AVERROR(EAGAIN) || recErr == AVERROR_EOF) return true;
            if (recErr < 0) {
                error = "avcodec_receive_packet failed";
                return false;
            }
            av_packet_rescale_ts(pkt, ctx->time_base, st->time_base);
            pkt->stream_index = st->index;
            if (av_interleaved_write_frame(fmt, pkt) < 0) {
                av_packet_unref(pkt);
                error = "av_interleaved_write_frame failed";
                return false;
            }
            av_packet_unref(pkt);
        }
    };

    for (int f = 0; ok && f < totalVideoFrames; ++f) {
        av_frame_unref(vframe);
        vframe->format = videoCtx->pix_fmt;
        vframe->width = kWidth;
        vframe->height = kHeight;
        if (av_frame_get_buffer(vframe, 32) < 0) {
            error = "av_frame_get_buffer failed for video";
            ok = false;
            break;
        }
        for (int y = 0; y < kHeight; ++y) {
            std::memset(vframe->data[0] + y * vframe->linesize[0], (f * 7 + y) & 0xff, static_cast<size_t>(kWidth));
        }
        for (int y = 0; y < kHeight / 2; ++y) {
            std::memset(vframe->data[1] + y * vframe->linesize[1], (f * 3 + y) & 0xff, static_cast<size_t>(kWidth / 2));
            std::memset(vframe->data[2] + y * vframe->linesize[2], (f * 5 + y) & 0xff, static_cast<size_t>(kWidth / 2));
        }
        vframe->pts = f;
        if (avcodec_send_frame(videoCtx, vframe) < 0 || !drain(videoCtx, videoStream)) {
            ok = false;
            break;
        }
    }
    if (ok && (avcodec_send_frame(videoCtx, nullptr) < 0 || !drain(videoCtx, videoStream))) {
        ok = false;
    }

    while (ok) {
        bool anyActive = false;
        for (EncTrack& t : encs) {
            if (t.flushed) continue;
            anyActive = true;
            if (t.nextPts >= totalAudioSamples) {
                if (avcodec_send_frame(t.ctx, nullptr) < 0 || !drain(t.ctx, t.stream)) {
                    ok = false;
                    break;
                }
                t.flushed = true;
                continue;
            }
            const int frameSize = t.ctx->frame_size > 0 ? t.ctx->frame_size : 1024;
            const int nb = static_cast<int>((std::min)(static_cast<int64_t>(frameSize), totalAudioSamples - t.nextPts));
            av_frame_unref(aframe);
            aframe->format = t.ctx->sample_fmt;
            aframe->sample_rate = t.ctx->sample_rate;
            aframe->nb_samples = nb;
            av_channel_layout_copy(&aframe->ch_layout, &t.ctx->ch_layout);
            if (av_frame_get_buffer(aframe, 0) < 0) {
                error = "av_frame_get_buffer failed for audio";
                ok = false;
                break;
            }
            float* left = reinterpret_cast<float*>(aframe->data[0]);
            float* right = reinterpret_cast<float*>(aframe->data[1]);
            for (int n = 0; n < nb; ++n) {
                const double sec = static_cast<double>(t.nextPts + n) / static_cast<double>(kSampleRate);
                const float value = static_cast<float>(0.5 * std::sin(2.0 * kPi * t.freqHz * sec));
                left[n] = value;
                right[n] = value;
            }
            aframe->pts = t.nextPts;
            t.nextPts += nb;
            if (avcodec_send_frame(t.ctx, aframe) < 0 || !drain(t.ctx, t.stream)) {
                ok = false;
                break;
            }
        }
        if (!anyActive) break;
    }

    if (ok && av_write_trailer(fmt) < 0) {
        error = "av_write_trailer failed for video+audio fixture";
        ok = false;
    }

    av_frame_free(&vframe);
    av_frame_free(&aframe);
    av_packet_free(&pkt);
    avcodec_free_context(&videoCtx);
    for (EncTrack& t : encs) {
        avcodec_free_context(&t.ctx);
    }
    if (!(fmt->oformat->flags & AVFMT_NOFILE) && fmt->pb) {
        avio_closep(&fmt->pb);
    }
    avformat_free_context(fmt);
    return ok;
}

bool checkVideoPlusAudioAndShorterSlot0(const std::string& videoAudioPath, const std::string& shortSlot0Path) {
    char err[512] = {};

    // Case 1: Real MP4 containing an mpeg4 video stream + 3 AAC audio tracks (440/660/880 Hz).
    {
        RewindAudioSourceSpec sources[3] = {
            { videoAudioPath.c_str(), 0 },
            { videoAudioPath.c_str(), 1 },
            { videoAudioPath.c_str(), 2 },
        };
        DecoderGuard decoder;
        if (rewind_audio_decoder_open(sources, &decoder.ptr, err, sizeof(err)) != REWIND_MEDIA_OK) {
            std::fprintf(stderr, "open video+audio fixture failed: %s\n", err);
            return false;
        }

        constexpr std::array<double, 3> freqs = { 440.0, 660.0, 880.0 };
        constexpr std::array<double, 12> targets = { 0.0, 3.37, 1.15, 4.42, 2.08, 0.55, 3.91, 1.73, 2.84, 4.10, 0.25, 3.0 };
        std::vector<float> pcm;
        std::vector<double> seekMs;
        seekMs.reserve(targets.size());
        constexpr int window = 2048;

        for (double target : targets) {
            const auto t0 = std::chrono::steady_clock::now();
            if (rewind_audio_decoder_seek(decoder.ptr, target, err, sizeof(err)) != REWIND_MEDIA_OK) {
                std::fprintf(stderr, "video+audio seek(%.3f) failed: %s\n", target, err);
                return false;
            }
            const int got = readExactFrames(decoder.ptr, pcm, window);
            const auto t1 = std::chrono::steady_clock::now();
            seekMs.push_back(std::chrono::duration<double, std::milli>(t1 - t0).count());
            if (got != window) {
                std::fprintf(stderr, "video+audio seek(%.3f) got %d frames\n", target, got);
                return false;
            }
            std::array<double, 3> offsets = {};
            for (int slot = 0; slot < 3; ++slot) {
                const ToneFit own = measureTone(pcm.data(), window, slot * 2, freqs[static_cast<size_t>(slot)]);
                if (own.amplitude < 0.35) {
                    std::fprintf(stderr, "video+audio seek(%.3f) slot %d weak tone %.3f\n", target, slot, own.amplitude);
                    return false;
                }
                const double expected = wrapRad(2.0 * kPi * freqs[static_cast<size_t>(slot)] * target);
                offsets[static_cast<size_t>(slot)] = (wrapRad(own.phaseRad - expected) / (2.0 * kPi * freqs[static_cast<size_t>(slot)])) * kSampleRate;
                if (std::fabs(offsets[static_cast<size_t>(slot)]) > 4.0) {
                    std::fprintf(stderr, "video+audio seek(%.3f) slot %d offset %.2f samples\n", target, slot, offsets[static_cast<size_t>(slot)]);
                    return false;
                }
            }
            const double skew = (std::max)({
                std::fabs(offsets[0] - offsets[1]),
                std::fabs(offsets[1] - offsets[2]),
                std::fabs(offsets[0] - offsets[2]),
            });
            if (skew > 2.0) {
                std::fprintf(stderr, "video+audio seek(%.3f) skew %.2f samples\n", target, skew);
                return false;
            }
        }
        std::sort(seekMs.begin(), seekMs.end());
        const double medianMs = seekMs[seekMs.size() / 2];
        if (medianMs > 25.0) {
            std::fprintf(stderr, "video+audio median seek latency %.2f ms exceeded 25 ms budget\n", medianMs);
            return false;
        }
        std::printf("  video+3audio 12x seek+read(2048f): median=%.2f ms max=%.2f ms\n", medianMs, seekMs.back());
    }

    // Case 2: Shared MP4 where slot 0 (0.8s @ 440 Hz) is shorter than slot 1 (2.4s @ 660 Hz), seeking past slot 0's end.
    {
        RewindAudioSourceSpec sources[3] = {
            { shortSlot0Path.c_str(), 0 },
            { shortSlot0Path.c_str(), 1 },
            { nullptr, 0 },
        };
        DecoderGuard decoder;
        if (rewind_audio_decoder_open(sources, &decoder.ptr, err, sizeof(err)) != REWIND_MEDIA_OK) {
            std::fprintf(stderr, "open short-slot0 fixture failed: %s\n", err);
            return false;
        }

        std::vector<float> all;
        std::vector<float> chunk(static_cast<size_t>(1024) * kOutChannels);
        bool hitEof = false;
        for (int iter = 0; iter < 400; ++iter) {
            int32_t got = 0;
            const int32_t st = rewind_audio_decoder_read_frames(decoder.ptr, chunk.data(), 1024, &got, err, sizeof(err));
            if (st == REWIND_MEDIA_EOF) {
                hitEof = (got == 0);
                break;
            }
            if (st != REWIND_MEDIA_OK) {
                std::fprintf(stderr, "short-slot0 read failed (%d): %s\n", st, err);
                return false;
            }
            all.insert(all.end(), chunk.begin(), chunk.begin() + static_cast<size_t>(got) * kOutChannels);
        }
        const int totalFrames = static_cast<int>(all.size() / kOutChannels);
        if (!hitEof || totalFrames < static_cast<int>(2.3 * kSampleRate)) {
            std::fprintf(stderr, "short-slot0 EOF check failed (eof=%d totalFrames=%d)\n", hitEof, totalFrames);
            return false;
        }
        const float* early = all.data() + static_cast<size_t>(0.2 * kSampleRate) * kOutChannels;
        const float* late = all.data() + static_cast<size_t>(1.3 * kSampleRate) * kOutChannels;
        if (measureTone(early, 2048, 0, 440.0).amplitude < 0.35 || measureTone(early, 2048, 2, 660.0).amplitude < 0.35) {
            std::fprintf(stderr, "short-slot0 early window missing tones\n");
            return false;
        }
        if (maxAbsChannel(late, 2048, 0) != 0.0 || maxAbsChannel(late, 2048, 1) != 0.0 || measureTone(late, 2048, 2, 660.0).amplitude < 0.35) {
            std::fprintf(stderr, "short-slot0 late window did not silence ended slot 0 while playing slot 1\n");
            return false;
        }

        // Seek past slot 0's end (1.5s > 0.8s) must succeed using slot 1 as primary seek stream.
        if (rewind_audio_decoder_seek(decoder.ptr, 1.5, err, sizeof(err)) != REWIND_MEDIA_OK) {
            std::fprintf(stderr, "short-slot0 seek(1.5) failed: %s\n", err);
            return false;
        }
        std::vector<float> tail;
        if (readExactFrames(decoder.ptr, tail, 2048) != 2048) {
            std::fprintf(stderr, "short-slot0 seek(1.5) did not return 2048 frames\n");
            return false;
        }
        if (maxAbsChannel(tail.data(), 2048, 0) != 0.0 || maxAbsChannel(tail.data(), 2048, 1) != 0.0) {
            std::fprintf(stderr, "short-slot0 seek(1.5) slot 0 was not exact silence\n");
            return false;
        }
        const ToneFit slot1Fit = measureTone(tail.data(), 2048, 2, 660.0);
        const double expectedPhase = wrapRad(2.0 * kPi * 660.0 * 1.5);
        const double sampleOffset = (wrapRad(slot1Fit.phaseRad - expectedPhase) / (2.0 * kPi * 660.0)) * kSampleRate;
        if (slot1Fit.amplitude < 0.35 || std::fabs(sampleOffset) > 4.0) {
            std::fprintf(stderr, "short-slot0 seek(1.5) slot 1 amp=%.3f offset=%.2f samples\n", slot1Fit.amplitude, sampleOffset);
            return false;
        }
        bool tailEof = false;
        for (int iter = 0; iter < 300; ++iter) {
            int32_t got = 0;
            const int32_t st = rewind_audio_decoder_read_frames(decoder.ptr, chunk.data(), 1024, &got, err, sizeof(err));
            if (st == REWIND_MEDIA_EOF) {
                tailEof = (got == 0);
                break;
            }
            if (st != REWIND_MEDIA_OK) {
                std::fprintf(stderr, "short-slot0 tail read failed (%d): %s\n", st, err);
                return false;
            }
        }
        if (!tailEof) {
            std::fprintf(stderr, "short-slot0 seek(1.5) did not reach clean EOF\n");
            return false;
        }
    }

    return true;
}

} // namespace

int main() {
    TempFileGuard cleanup;
    const std::string threeTrackPath = makeTempPath("3track.mp4");
    const std::string unequalPath = makeTempPath("unequal.mp4");
    const std::string shortSlot0Path = makeTempPath("short-slot0.mp4");
    const std::string videoAudioPath = makeTempPath("video-3audio.mp4");
    const std::string extSysPath = makeTempPath("ext-sys.mp4");
    const std::string extMicPath = makeTempPath("ext-mic.mp4");
    cleanup.paths = { threeTrackPath, unequalPath, shortSlot0Path, videoAudioPath, extSysPath, extMicPath };

    std::string error;
    if (!createMultiTrackAacMp4(threeTrackPath, { { 440.0, 4.0 }, { 660.0, 4.0 }, { 880.0, 4.0 } }, error)) {
        std::fprintf(stderr, "Failed to generate 3-track fixture: %s\n", error.c_str());
        return 1;
    }
    if (!createMultiTrackAacMp4(unequalPath, { { 440.0, 2.0 }, { 660.0, 0.8 } }, error)) {
        std::fprintf(stderr, "Failed to generate unequal fixture: %s\n", error.c_str());
        return 1;
    }
    if (!createMultiTrackAacMp4(shortSlot0Path, { { 440.0, 0.8 }, { 660.0, 2.4 } }, error)) {
        std::fprintf(stderr, "Failed to generate short-slot0 fixture: %s\n", error.c_str());
        return 1;
    }
    if (!createVideoAndThreeTrackAacMp4(videoAudioPath, 5.0, error)) {
        std::fprintf(stderr, "Failed to generate video+3audio fixture: %s\n", error.c_str());
        return 1;
    }
    if (!createMultiTrackAacMp4(extSysPath, { { 440.0, 1.5 } }, error) ||
        !createMultiTrackAacMp4(extMicPath, { { 880.0, 0.7 } }, error)) {
        std::fprintf(stderr, "Failed to generate external fixtures: %s\n", error.c_str());
        return 1;
    }

    if (!checkErrorCases(threeTrackPath)) return 1;
    if (!checkThreeTrackSeeks(threeTrackPath)) return 1;
    if (!checkInactiveSlotSilence(threeTrackPath)) return 1;
    if (!checkUnequalTracksAndExternalFiles(unequalPath, extSysPath, extMicPath)) return 1;
    if (!checkVideoPlusAudioAndShorterSlot0(videoAudioPath, shortSlot0Path)) return 1;
    return 0;
}
