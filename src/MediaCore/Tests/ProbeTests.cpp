#include "MediaCore.h"
#include "MediaCoreCommon.h"

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <limits>
#include <string>
#include <vector>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

namespace {

namespace fs = std::filesystem;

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

bool writeSyntheticMp4(
    const fs::path& outputPath,
    int durationSeconds,
    int fps,
    int gopSize,
    bool faststart,
    std::string& errorOut) {
    const std::string pathUtf8 = toUtf8(outputPath);

    AVFormatContext* rawOut = nullptr;
    int err = avformat_alloc_output_context2(&rawOut, nullptr, "mp4", pathUtf8.c_str());
    if (err < 0 || !rawOut) {
        errorOut = "avformat_alloc_output_context2 failed";
        return false;
    }
    AvFormatOutputPtr formatCtx(rawOut);

    const AVCodec* encoder = avcodec_find_encoder_by_name("libopenh264");
    if (!encoder) {
        encoder = avcodec_find_encoder(AV_CODEC_ID_MPEG4);
    }
    if (!encoder) {
        errorOut = "No LGPL video encoder available for test fixture generation";
        return false;
    }

    AVStream* stream = avformat_new_stream(formatCtx.get(), nullptr);
    if (!stream) {
        errorOut = "avformat_new_stream failed";
        return false;
    }

    rewind_media::AvCodecContextPtr encCtx(avcodec_alloc_context3(encoder));
    if (!encCtx) {
        errorOut = "avcodec_alloc_context3 failed";
        return false;
    }

    encCtx->width = 320;
    encCtx->height = 240;
    encCtx->time_base = AVRational{1, fps};
    encCtx->framerate = AVRational{fps, 1};
    encCtx->pix_fmt = AV_PIX_FMT_YUV420P;
    encCtx->gop_size = gopSize;
    encCtx->max_b_frames = 0;
    encCtx->bit_rate = 500000;
    if (formatCtx->oformat->flags & AVFMT_GLOBALHEADER) {
        encCtx->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
    }

    err = avcodec_open2(encCtx.get(), encoder, nullptr);
    if (err < 0) {
        errorOut = "avcodec_open2 failed";
        return false;
    }

    err = avcodec_parameters_from_context(stream->codecpar, encCtx.get());
    if (err < 0) {
        errorOut = "avcodec_parameters_from_context failed";
        return false;
    }
    stream->time_base = encCtx->time_base;

    if (!(formatCtx->oformat->flags & AVFMT_NOFILE)) {
        err = avio_open(&formatCtx->pb, pathUtf8.c_str(), AVIO_FLAG_WRITE);
        if (err < 0) {
            errorOut = "avio_open failed";
            return false;
        }
    }

    AVDictionary* rawOpts = nullptr;
    if (faststart) {
        av_dict_set(&rawOpts, "movflags", "faststart", 0);
    }
    rewind_media::AvDictionaryPtr opts(rawOpts);
    AVDictionary* optsPass = opts.release();
    err = avformat_write_header(formatCtx.get(), &optsPass);
    opts.reset(optsPass);
    if (err < 0) {
        errorOut = "avformat_write_header failed";
        return false;
    }

    rewind_media::AvFramePtr frame(av_frame_alloc());
    rewind_media::AvPacketPtr pkt(av_packet_alloc());
    if (!frame || !pkt) {
        errorOut = "av_frame_alloc or av_packet_alloc failed";
        return false;
    }

    frame->format = encCtx->pix_fmt;
    frame->width = encCtx->width;
    frame->height = encCtx->height;
    err = av_frame_get_buffer(frame.get(), 0);
    if (err < 0) {
        errorOut = "av_frame_get_buffer failed";
        return false;
    }

    auto drainPackets = [&]() -> bool {
        while (true) {
            const int recvErr = avcodec_receive_packet(encCtx.get(), pkt.get());
            if (recvErr == AVERROR(EAGAIN) || recvErr == AVERROR_EOF) {
                return true;
            }
            if (recvErr < 0) {
                errorOut = "avcodec_receive_packet failed";
                return false;
            }
            av_packet_rescale_ts(pkt.get(), encCtx->time_base, stream->time_base);
            pkt->stream_index = stream->index;
            const int writeErr = av_interleaved_write_frame(formatCtx.get(), pkt.get());
            av_packet_unref(pkt.get());
            if (writeErr < 0) {
                errorOut = "av_interleaved_write_frame failed";
                return false;
            }
        }
    };

    const int totalFrames = durationSeconds * fps;
    for (int i = 0; i < totalFrames; ++i) {
        err = av_frame_make_writable(frame.get());
        if (err < 0) {
            errorOut = "av_frame_make_writable failed";
            return false;
        }
        // Moving gradient pattern ensures non-trivial coded slices for every frame.
        for (int y = 0; y < encCtx->height; ++y) {
            uint8_t* row = frame->data[0] + y * frame->linesize[0];
            for (int x = 0; x < encCtx->width; ++x) {
                row[x] = static_cast<uint8_t>((x * 3 + y * 5 + i * 11) & 0xFF);
            }
        }
        for (int y = 0; y < encCtx->height / 2; ++y) {
            uint8_t* uRow = frame->data[1] + y * frame->linesize[1];
            uint8_t* vRow = frame->data[2] + y * frame->linesize[2];
            for (int x = 0; x < encCtx->width / 2; ++x) {
                uRow[x] = static_cast<uint8_t>((128 + x + i * 3) & 0xFF);
                vRow[x] = static_cast<uint8_t>((64 + y + i * 5) & 0xFF);
            }
        }
        frame->pts = i;
        frame->pict_type = (i % gopSize == 0) ? AV_PICTURE_TYPE_I : AV_PICTURE_TYPE_NONE;

        err = avcodec_send_frame(encCtx.get(), frame.get());
        if (err < 0) {
            errorOut = "avcodec_send_frame failed";
            return false;
        }
        if (!drainPackets()) return false;
    }

    err = avcodec_send_frame(encCtx.get(), nullptr);
    if (err < 0) {
        errorOut = "encoder flush failed";
        return false;
    }
    if (!drainPackets()) return false;

    err = av_write_trailer(formatCtx.get());
    if (err < 0) {
        errorOut = "av_write_trailer failed";
        return false;
    }

    return true;
}

bool writeSyntheticTs(
    const fs::path& outputPath,
    const char* preferredEncoder,
    AVCodecID fallbackCodecId,
    int durationSeconds,
    int fps,
    int gopSize,
    int maxBFrames,
    double startOffsetSeconds,
    bool withEarlierAudio,
    std::string& errorOut,
    const char* kvazaarParams = nullptr) {
    const std::string pathUtf8 = toUtf8(outputPath);

    AVFormatContext* rawOut = nullptr;
    int err = avformat_alloc_output_context2(&rawOut, nullptr, "mpegts", pathUtf8.c_str());
    if (err < 0 || !rawOut) {
        errorOut = "avformat_alloc_output_context2(mpegts) failed";
        return false;
    }
    AvFormatOutputPtr formatCtx(rawOut);

    const AVCodec* encoder = preferredEncoder ? avcodec_find_encoder_by_name(preferredEncoder) : nullptr;
    if (!encoder && fallbackCodecId != AV_CODEC_ID_NONE) {
        encoder = avcodec_find_encoder(fallbackCodecId);
    }
    if (!encoder) {
        errorOut = "No requested LGPL video encoder available for MPEG-TS test fixture generation";
        return false;
    }

    AVStream* videoStream = avformat_new_stream(formatCtx.get(), nullptr);
    if (!videoStream) {
        errorOut = "avformat_new_stream(video) failed";
        return false;
    }

    rewind_media::AvCodecContextPtr encCtx(avcodec_alloc_context3(encoder));
    if (!encCtx) {
        errorOut = "avcodec_alloc_context3(video) failed";
        return false;
    }

    encCtx->width = 320;
    encCtx->height = 240;
    encCtx->time_base = AVRational{1, fps};
    encCtx->framerate = AVRational{fps, 1};
    encCtx->pix_fmt = AV_PIX_FMT_YUV420P;
    encCtx->gop_size = gopSize;
    encCtx->max_b_frames = maxBFrames;
    encCtx->bit_rate = 500000;
    if (kvazaarParams && encCtx->priv_data) {
        err = av_opt_set(encCtx->priv_data, "kvazaar-params", kvazaarParams, 0);
        if (err < 0) {
            errorOut = "av_opt_set(kvazaar-params) failed";
            return false;
        }
    }

    err = avcodec_open2(encCtx.get(), encoder, nullptr);
    if (err < 0) {
        errorOut = "avcodec_open2(video) failed";
        return false;
    }

    err = avcodec_parameters_from_context(videoStream->codecpar, encCtx.get());
    if (err < 0) {
        errorOut = "avcodec_parameters_from_context(video) failed";
        return false;
    }
    videoStream->time_base = AVRational{1, 90000};

    AVStream* audioStream = nullptr;
    rewind_media::AvCodecContextPtr audioCtx;
    if (withEarlierAudio) {
        const AVCodec* aac = avcodec_find_encoder(AV_CODEC_ID_AAC);
        if (!aac) {
            errorOut = "No LGPL AAC encoder available for multi-stream MPEG-TS test fixture";
            return false;
        }
        audioStream = avformat_new_stream(formatCtx.get(), nullptr);
        audioCtx.reset(avcodec_alloc_context3(aac));
        if (!audioStream || !audioCtx) {
            errorOut = "Could not allocate audio stream or context";
            return false;
        }
        audioCtx->sample_rate = 48000;
        av_channel_layout_default(&audioCtx->ch_layout, 2);
        audioCtx->sample_fmt = AV_SAMPLE_FMT_FLTP;
        audioCtx->bit_rate = 96000;
        audioCtx->time_base = AVRational{1, audioCtx->sample_rate};
        err = avcodec_open2(audioCtx.get(), aac, nullptr);
        if (err < 0) {
            errorOut = "avcodec_open2(audio) failed";
            return false;
        }
        err = avcodec_parameters_from_context(audioStream->codecpar, audioCtx.get());
        if (err < 0) {
            errorOut = "avcodec_parameters_from_context(audio) failed";
            return false;
        }
        audioStream->time_base = AVRational{1, 90000};
    }

    if (!(formatCtx->oformat->flags & AVFMT_NOFILE)) {
        err = avio_open(&formatCtx->pb, pathUtf8.c_str(), AVIO_FLAG_WRITE);
        if (err < 0) {
            errorOut = "avio_open(mpegts) failed";
            return false;
        }
    }

    AVDictionary* rawOpts = nullptr;
    if (startOffsetSeconds > 0.0) {
        av_dict_set(&rawOpts, "mpegts_copyts", "1", 0);
    }
    rewind_media::AvDictionaryPtr opts(rawOpts);
    AVDictionary* optsPass = opts.release();
    err = avformat_write_header(formatCtx.get(), &optsPass);
    opts.reset(optsPass);
    if (err < 0) {
        errorOut = "avformat_write_header(mpegts) failed";
        return false;
    }

    rewind_media::AvPacketPtr pkt(av_packet_alloc());
    rewind_media::AvFramePtr vFrame(av_frame_alloc());
    if (!pkt || !vFrame) {
        errorOut = "av_packet_alloc or av_frame_alloc failed";
        return false;
    }

    const int64_t offset90k = static_cast<int64_t>(std::llround(startOffsetSeconds * 90000.0));
    const int64_t videoLead90k = withEarlierAudio ? 4500 : 0; // Audio starts 50ms before video.

    auto drainStream = [&](AVCodecContext* ctx, AVStream* stream, int64_t extraOffset90k) -> bool {
        while (true) {
            const int recvErr = avcodec_receive_packet(ctx, pkt.get());
            if (recvErr == AVERROR(EAGAIN) || recvErr == AVERROR_EOF) {
                return true;
            }
            if (recvErr < 0) {
                errorOut = "avcodec_receive_packet(mpegts) failed";
                return false;
            }
            av_packet_rescale_ts(pkt.get(), ctx->time_base, stream->time_base);
            if (pkt->pts != AV_NOPTS_VALUE) pkt->pts += offset90k + extraOffset90k;
            if (pkt->dts != AV_NOPTS_VALUE) pkt->dts += offset90k + extraOffset90k;
            pkt->stream_index = stream->index;
            const int writeErr = av_interleaved_write_frame(formatCtx.get(), pkt.get());
            av_packet_unref(pkt.get());
            if (writeErr < 0) {
                errorOut = "av_interleaved_write_frame(mpegts) failed";
                return false;
            }
        }
    };

    if (withEarlierAudio && audioCtx && audioStream) {
        rewind_media::AvFramePtr aFrame(av_frame_alloc());
        if (!aFrame) {
            errorOut = "av_frame_alloc(audio) failed";
            return false;
        }
        aFrame->format = audioCtx->sample_fmt;
        aFrame->sample_rate = audioCtx->sample_rate;
        aFrame->nb_samples = audioCtx->frame_size > 0 ? audioCtx->frame_size : 1024;
        if (av_channel_layout_copy(&aFrame->ch_layout, &audioCtx->ch_layout) < 0 ||
            av_frame_get_buffer(aFrame.get(), 0) < 0) {
            errorOut = "audio frame setup failed";
            return false;
        }
        const int64_t totalSamples = static_cast<int64_t>(durationSeconds) * audioCtx->sample_rate;
        for (int64_t sample = 0; sample < totalSamples; sample += aFrame->nb_samples) {
            if (av_frame_make_writable(aFrame.get()) < 0) {
                errorOut = "av_frame_make_writable(audio) failed";
                return false;
            }
            for (int ch = 0; ch < 2; ++ch) {
                float* dst = reinterpret_cast<float*>(aFrame->data[ch]);
                for (int s = 0; s < aFrame->nb_samples; ++s) {
                    dst[s] = 0.05f * std::sin(static_cast<float>((sample + s) * 2.0 * 3.14159265 * 440.0 / 48000.0));
                }
            }
            aFrame->pts = sample;
            if (avcodec_send_frame(audioCtx.get(), aFrame.get()) < 0 ||
                !drainStream(audioCtx.get(), audioStream, 0)) {
                return false;
            }
        }
        if (avcodec_send_frame(audioCtx.get(), nullptr) < 0 ||
            !drainStream(audioCtx.get(), audioStream, 0)) {
            return false;
        }
    }

    vFrame->format = encCtx->pix_fmt;
    vFrame->width = encCtx->width;
    vFrame->height = encCtx->height;
    err = av_frame_get_buffer(vFrame.get(), 0);
    if (err < 0) {
        errorOut = "av_frame_get_buffer(video) failed";
        return false;
    }

    const int totalFrames = durationSeconds * fps;
    for (int i = 0; i < totalFrames; ++i) {
        err = av_frame_make_writable(vFrame.get());
        if (err < 0) {
            errorOut = "av_frame_make_writable(video) failed";
            return false;
        }
        for (int y = 0; y < encCtx->height; ++y) {
            uint8_t* row = vFrame->data[0] + y * vFrame->linesize[0];
            for (int x = 0; x < encCtx->width; ++x) {
                row[x] = static_cast<uint8_t>((x * 3 + y * 5 + i * 11) & 0xFF);
            }
        }
        for (int y = 0; y < encCtx->height / 2; ++y) {
            uint8_t* uRow = vFrame->data[1] + y * vFrame->linesize[1];
            uint8_t* vRow = vFrame->data[2] + y * vFrame->linesize[2];
            for (int x = 0; x < encCtx->width / 2; ++x) {
                uRow[x] = static_cast<uint8_t>((128 + x + i * 3) & 0xFF);
                vRow[x] = static_cast<uint8_t>((64 + y + i * 5) & 0xFF);
            }
        }
        vFrame->pts = i;
        vFrame->pict_type = (i % gopSize == 0) ? AV_PICTURE_TYPE_I : AV_PICTURE_TYPE_NONE;

        if (avcodec_send_frame(encCtx.get(), vFrame.get()) < 0 ||
            !drainStream(encCtx.get(), videoStream, videoLead90k)) {
            return false;
        }
    }

    if (avcodec_send_frame(encCtx.get(), nullptr) < 0 ||
        !drainStream(encCtx.get(), videoStream, videoLead90k)) {
        return false;
    }

    err = av_write_trailer(formatCtx.get());
    if (err < 0) {
        errorOut = "av_write_trailer(mpegts) failed";
        return false;
    }
    return true;
}

bool readFileBytes(const fs::path& path, std::vector<uint8_t>& outBytes) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return false;
    in.seekg(0, std::ios::end);
    const std::streamoff size = in.tellg();
    if (size < 0) return false;
    in.seekg(0, std::ios::beg);
    outBytes.resize(static_cast<size_t>(size));
    if (size > 0 && !in.read(reinterpret_cast<char*>(outBytes.data()), size)) return false;
    return true;
}

bool writeFileBytes(const fs::path& path, const uint8_t* data, size_t size) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out) return false;
    if (size > 0 && !out.write(reinterpret_cast<const char*>(data), static_cast<std::streamsize>(size))) return false;
    return true;
}

uint32_t readBe32(const uint8_t* p) noexcept {
    return (static_cast<uint32_t>(p[0]) << 24) |
           (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8) |
           static_cast<uint32_t>(p[3]);
}

bool findMdatPayloadRange(const std::vector<uint8_t>& bytes, size_t& outOffset, size_t& outLength) noexcept {
    size_t pos = 0;
    while (pos + 8 <= bytes.size()) {
        const uint32_t size32 = readBe32(bytes.data() + pos);
        const bool isMdat =
            bytes[pos + 4] == 'm' && bytes[pos + 5] == 'd' &&
            bytes[pos + 6] == 'a' && bytes[pos + 7] == 't';
        size_t headerSize = 8;
        uint64_t boxSize = size32;
        if (size32 == 1) {
            if (pos + 16 > bytes.size()) return false;
            boxSize = (static_cast<uint64_t>(readBe32(bytes.data() + pos + 8)) << 32) |
                      static_cast<uint64_t>(readBe32(bytes.data() + pos + 12));
            headerSize = 16;
        } else if (size32 == 0) {
            boxSize = bytes.size() - pos;
        }
        if (boxSize < headerSize || pos + boxSize > bytes.size()) return false;
        if (isMdat) {
            outOffset = pos + headerSize;
            outLength = static_cast<size_t>(boxSize - headerSize);
            return true;
        }
        pos += static_cast<size_t>(boxSize);
    }
    return false;
}

bool expect(bool condition, const char* message) {
    if (!condition) {
        std::fprintf(stderr, "FAIL: %s\n", message);
        return false;
    }
    return true;
}

} // namespace

int main() {
    ScopedTempDir temp("rewind-probe-tests");

    const fs::path validMp4 = temp.dir / "valid.mp4";
    const fs::path faststartMp4 = temp.dir / "valid-faststart.mp4";
    const fs::path utf8Mp4 = temp.dir / fs::path(u8"тест-клип.mp4");

    std::string genErr;
    if (!writeSyntheticMp4(validMp4, 4, 30, 30, false, genErr)) {
        std::fprintf(stderr, "FAIL: could not generate valid.mp4: %s\n", genErr.c_str());
        return 1;
    }
    if (!writeSyntheticMp4(faststartMp4, 4, 30, 30, true, genErr)) {
        std::fprintf(stderr, "FAIL: could not generate valid-faststart.mp4: %s\n", genErr.c_str());
        return 1;
    }
    std::error_code copyEc;
    fs::copy_file(validMp4, utf8Mp4, fs::copy_options::overwrite_existing, copyEc);
    if (!expect(!copyEc, "copying valid fixture to UTF-8 filename should succeed")) return 1;

    RewindProbeResult result{};
    char errBuf[512] = {};

    // 1. Valid MP4 start probe (0.0s, 0.5s window).
    int32_t status = rewind_media_probe_video(toUtf8(validMp4).c_str(), 0.0, 0.5, &result, errBuf, sizeof(errBuf));
    if (!expect(status == REWIND_MEDIA_OK, "valid MP4 start probe should succeed")) {
        std::fprintf(stderr, "  status=%d err=%s\n", status, errBuf);
        return 1;
    }
    if (!expect(result.decoded_frames >= 10, "valid MP4 start probe should decode >= 10 frames across 0.5s at 30fps")) return 1;
    if (!expect(result.first_frame_seconds >= -0.05 && result.first_frame_seconds <= 0.1, "start probe first_frame_seconds should be near 0.0s")) return 1;

    // 2. Valid MP4 mid probe at keyframe (2.0s) and mid-GOP non-keyframe (1.5s).
    status = rewind_media_probe_video(toUtf8(validMp4).c_str(), 2.0, 0.5, &result, errBuf, sizeof(errBuf));
    if (!expect(status == REWIND_MEDIA_OK, "valid MP4 mid keyframe probe should succeed")) {
        std::fprintf(stderr, "  status=%d err=%s\n", status, errBuf);
        return 1;
    }
    if (!expect(result.decoded_frames >= 10, "valid MP4 mid probe should decode >= 10 frames")) return 1;
    if (!expect(result.first_frame_seconds >= 1.9 && result.first_frame_seconds <= 2.1, "mid probe first_frame_seconds should be near 2.0s")) return 1;

    status = rewind_media_probe_video(toUtf8(validMp4).c_str(), 1.5, 0.5, &result, errBuf, sizeof(errBuf));
    if (!expect(status == REWIND_MEDIA_OK, "valid MP4 non-keyframe mid probe should succeed")) {
        std::fprintf(stderr, "  status=%d err=%s\n", status, errBuf);
        return 1;
    }
    if (!expect(result.decoded_frames >= 10, "non-keyframe mid probe should decode >= 10 frames")) return 1;
    if (!expect(result.first_frame_seconds >= 1.4 && result.first_frame_seconds <= 1.6, "non-keyframe mid probe first_frame_seconds should be near 1.5s")) return 1;

    // 3. Near-EOF probe (exercises decoder flush) and default window (0.0 -> 0.5s).
    status = rewind_media_probe_video(toUtf8(validMp4).c_str(), 3.85, 0.5, &result, errBuf, sizeof(errBuf));
    if (!expect(status == REWIND_MEDIA_OK && result.decoded_frames >= 1, "near-EOF probe should flush remaining frames and succeed")) {
        std::fprintf(stderr, "  status=%d frames=%d err=%s\n", status, result.decoded_frames, errBuf);
        return 1;
    }

    status = rewind_media_probe_video(toUtf8(utf8Mp4).c_str(), 0.5, 0.0, &result, errBuf, sizeof(errBuf));
    if (!expect(status == REWIND_MEDIA_OK && result.decoded_frames >= 10, "UTF-8 path with default window should succeed")) {
        std::fprintf(stderr, "  status=%d frames=%d err=%s\n", status, result.decoded_frames, errBuf);
        return 1;
    }

    // 4. Truncated MP4 rejection (missing moov at end, and faststart truncated mid-mdat).
    std::vector<uint8_t> validBytes;
    if (!expect(readFileBytes(validMp4, validBytes) && validBytes.size() > 1024, "reading valid.mp4 bytes")) return 1;
    const fs::path truncatedNoMoov = temp.dir / "truncated-no-moov.mp4";
    if (!expect(writeFileBytes(truncatedNoMoov, validBytes.data(), validBytes.size() / 2), "writing truncated-no-moov.mp4")) return 1;

    status = rewind_media_probe_video(toUtf8(truncatedNoMoov).c_str(), 0.0, 0.5, &result, errBuf, sizeof(errBuf));
    if (!expect(status == REWIND_MEDIA_ERR_FORMAT && result.decoded_frames == 0 && errBuf[0] != '\0',
                "truncated MP4 without moov must be rejected with REWIND_MEDIA_ERR_FORMAT")) {
        std::fprintf(stderr, "  status=%d frames=%d err=%s\n", status, result.decoded_frames, errBuf);
        return 1;
    }

    std::vector<uint8_t> faststartBytes;
    if (!expect(readFileBytes(faststartMp4, faststartBytes) && faststartBytes.size() > 1024, "reading valid-faststart.mp4 bytes")) return 1;
    const fs::path truncatedFaststart = temp.dir / "truncated-faststart.mp4";
    if (!expect(writeFileBytes(truncatedFaststart, faststartBytes.data(), faststartBytes.size() * 45 / 100), "writing truncated-faststart.mp4")) return 1;

    status = rewind_media_probe_video(toUtf8(truncatedFaststart).c_str(), 2.5, 0.5, &result, errBuf, sizeof(errBuf));
    if (!expect(status != REWIND_MEDIA_OK && result.decoded_frames == 0 && errBuf[0] != '\0',
                "faststart MP4 truncated before probed segment must be rejected")) {
        std::fprintf(stderr, "  status=%d frames=%d err=%s\n", status, result.decoded_frames, errBuf);
        return 1;
    }

    // 5. Corrupt bitstream rejection (valid moov container, corrupted mdat payload) and recovery at later intact GOP.
    size_t mdatOffset = 0;
    size_t mdatLength = 0;
    if (!expect(findMdatPayloadRange(validBytes, mdatOffset, mdatLength) && mdatLength > 1024, "locating mdat payload in valid.mp4")) return 1;

    std::vector<uint8_t> corruptAllBytes = validBytes;
    for (size_t i = 0; i < mdatLength; ++i) {
        corruptAllBytes[mdatOffset + i] = static_cast<uint8_t>((i * 73 + 0xA5) & 0xFF);
    }
    const fs::path corruptBitstreams = temp.dir / "corrupt-mdat.mp4";
    if (!expect(writeFileBytes(corruptBitstreams, corruptAllBytes.data(), corruptAllBytes.size()), "writing corrupt-mdat.mp4")) return 1;

    status = rewind_media_probe_video(toUtf8(corruptBitstreams).c_str(), 0.0, 0.5, &result, errBuf, sizeof(errBuf));
    if (!expect(status != REWIND_MEDIA_OK && result.decoded_frames == 0 && errBuf[0] != '\0',
                "MP4 with corrupted mdat bitstream must be rejected")) {
        std::fprintf(stderr, "  status=%d frames=%d err=%s\n", status, result.decoded_frames, errBuf);
        return 1;
    }

    std::vector<uint8_t> corruptStartOnlyBytes = validBytes;
    const size_t corruptPrefixLen = mdatLength / 6;
    for (size_t i = 0; i < corruptPrefixLen; ++i) {
        corruptStartOnlyBytes[mdatOffset + i] = static_cast<uint8_t>((i * 37 + 0x5A) & 0xFF);
    }
    const fs::path partialCorruptMp4 = temp.dir / "corrupt-start-intact-later.mp4";
    if (!expect(writeFileBytes(partialCorruptMp4, corruptStartOnlyBytes.data(), corruptStartOnlyBytes.size()), "writing corrupt-start-intact-later.mp4")) return 1;

    status = rewind_media_probe_video(toUtf8(partialCorruptMp4).c_str(), 0.0, 0.5, &result, errBuf, sizeof(errBuf));
    if (!expect(status != REWIND_MEDIA_OK && result.decoded_frames == 0,
                "partially corrupt MP4 must fail when probing the damaged start segment")) {
        std::fprintf(stderr, "  status=%d frames=%d err=%s\n", status, result.decoded_frames, errBuf);
        return 1;
    }
    status = rewind_media_probe_video(toUtf8(partialCorruptMp4).c_str(), 2.5, 0.5, &result, errBuf, sizeof(errBuf));
    if (!expect(status == REWIND_MEDIA_OK && result.decoded_frames >= 10,
                "partially corrupt MP4 must succeed when probing a later intact segment")) {
        std::fprintf(stderr, "  status=%d frames=%d err=%s\n", status, result.decoded_frames, errBuf);
        return 1;
    }

    // Also reject non-media garbage and 0-byte files.
    const fs::path garbageFile = temp.dir / "garbage.mp4";
    const std::string garbageData(256, 'X');
    if (!expect(writeFileBytes(garbageFile, reinterpret_cast<const uint8_t*>(garbageData.data()), garbageData.size()), "writing garbage.mp4")) return 1;
    status = rewind_media_probe_video(toUtf8(garbageFile).c_str(), 0.0, 0.5, &result, errBuf, sizeof(errBuf));
    if (!expect(status == REWIND_MEDIA_ERR_FORMAT && result.decoded_frames == 0, "garbage file must be rejected with REWIND_MEDIA_ERR_FORMAT")) return 1;

    const fs::path emptyFile = temp.dir / "empty.mp4";
    if (!expect(writeFileBytes(emptyFile, nullptr, 0), "writing empty.mp4")) return 1;
    status = rewind_media_probe_video(toUtf8(emptyFile).c_str(), 0.0, 0.5, &result, errBuf, sizeof(errBuf));
    if (!expect(status == REWIND_MEDIA_ERR_FORMAT && result.decoded_frames == 0, "empty file must be rejected with REWIND_MEDIA_ERR_FORMAT")) return 1;

    // 6. Past-EOF rejection (REWIND_MEDIA_ERR_NO_FRAMES).
    status = rewind_media_probe_video(toUtf8(validMp4).c_str(), 4.05, 0.5, &result, errBuf, sizeof(errBuf));
    if (!expect(status == REWIND_MEDIA_ERR_NO_FRAMES && result.decoded_frames == 0 && errBuf[0] != '\0',
                "probe just past EOF must fail with REWIND_MEDIA_ERR_NO_FRAMES")) {
        std::fprintf(stderr, "  status=%d frames=%d err=%s\n", status, result.decoded_frames, errBuf);
        return 1;
    }

    status = rewind_media_probe_video(toUtf8(validMp4).c_str(), 12.0, 0.5, &result, errBuf, sizeof(errBuf));
    if (!expect(status == REWIND_MEDIA_ERR_NO_FRAMES && result.decoded_frames == 0 && errBuf[0] != '\0',
                "probe far past EOF must fail with REWIND_MEDIA_ERR_NO_FRAMES")) {
        std::fprintf(stderr, "  status=%d frames=%d err=%s\n", status, result.decoded_frames, errBuf);
        return 1;
    }

    // 7. Missing file rejection (REWIND_MEDIA_ERR_IO).
    const fs::path missingFile = temp.dir / "does-not-exist.mp4";
    status = rewind_media_probe_video(toUtf8(missingFile).c_str(), 0.0, 0.5, &result, errBuf, sizeof(errBuf));
    if (!expect(status == REWIND_MEDIA_ERR_IO && result.decoded_frames == 0 && errBuf[0] != '\0',
                "missing file must fail with REWIND_MEDIA_ERR_IO")) {
        std::fprintf(stderr, "  status=%d frames=%d err=%s\n", status, result.decoded_frames, errBuf);
        return 1;
    }

    const fs::path missingUtf8File = temp.dir / fs::path(u8"отсутствующий-клип.mp4");
    status = rewind_media_probe_video(toUtf8(missingUtf8File).c_str(), 0.0, 0.5, &result, errBuf, sizeof(errBuf));
    if (!expect(status == REWIND_MEDIA_ERR_IO && result.decoded_frames == 0 && errBuf[0] != '\0',
                "missing UTF-8 file must fail with REWIND_MEDIA_ERR_IO")) {
        std::fprintf(stderr, "  status=%d frames=%d err=%s\n", status, result.decoded_frames, errBuf);
        return 1;
    }

    // 8. Invalid argument checks.
    status = rewind_media_probe_video("", 0.0, 0.5, &result, errBuf, sizeof(errBuf));
    if (!expect(status == REWIND_MEDIA_ERR_INVALID_ARG, "empty path must return REWIND_MEDIA_ERR_INVALID_ARG")) return 1;

    status = rewind_media_probe_video(toUtf8(validMp4).c_str(), std::numeric_limits<double>::quiet_NaN(), 0.5, &result, errBuf, sizeof(errBuf));
    if (!expect(status == REWIND_MEDIA_ERR_INVALID_ARG, "NaN position must return REWIND_MEDIA_ERR_INVALID_ARG")) return 1;

    // 9. MPEG-TS regression: H.264 GOP=60 with CaptureWorker-style non-zero start_time (0.283333s).
    const fs::path h264Ts = temp.dir / "valid-h264-offset.ts";
    if (!writeSyntheticTs(h264Ts, "libopenh264", AV_CODEC_ID_MPEG4, 5, 30, 60, 0, 0.283333, false, genErr)) {
        std::fprintf(stderr, "FAIL: could not generate valid-h264-offset.ts: %s\n", genErr.c_str());
        return 1;
    }
    for (double pos : {0.0, 0.25, 0.5, 1.0, 1.5, 1.95, 2.0, 2.5, 4.5, 4.85}) {
        status = rewind_media_probe_video(toUtf8(h264Ts).c_str(), pos, 0.5, &result, errBuf, sizeof(errBuf));
        const int32_t minFrames = pos >= 4.7 ? 1 : 10;
        if (!expect(status == REWIND_MEDIA_OK && result.decoded_frames >= minFrames,
                    "healthy H.264 MPEG-TS with non-zero start_time must succeed at arbitrary timestamps")) {
            std::fprintf(stderr, "  pos=%.2f status=%d frames=%d first=%.4f err=%s\n", pos, status, result.decoded_frames, result.first_frame_seconds, errBuf);
            return 1;
        }
        if (!expect(result.first_frame_seconds >= pos - 0.08 && result.first_frame_seconds <= pos + 0.08,
                    "H.264 MPEG-TS first_frame_seconds must stay aligned to requested position")) {
            std::fprintf(stderr, "  pos=%.2f first=%.4f\n", pos, result.first_frame_seconds);
            return 1;
        }
    }
    for (double eofPos : {5.1, 70.0, 100.0}) {
        status = rewind_media_probe_video(toUtf8(h264Ts).c_str(), eofPos, 0.5, &result, errBuf, sizeof(errBuf));
        if (!expect(status == REWIND_MEDIA_ERR_NO_FRAMES && result.decoded_frames == 0,
                    "H.264 MPEG-TS past EOF (including >60s) must return REWIND_MEDIA_ERR_NO_FRAMES")) {
            std::fprintf(stderr, "  pos=%.2f status=%d frames=%d err=%s\n", eofPos, status, result.decoded_frames, errBuf);
            return 1;
        }
    }

    // 10. MPEG-TS regression: B-frame stream (DTS < PTS reordering skips GOP keyframes under raw binary seek).
    const fs::path bframeTs = temp.dir / "valid-bframes.ts";
    if (!writeSyntheticTs(bframeTs, "mpeg2video", AV_CODEC_ID_MPEG2VIDEO, 5, 30, 60, 2, 0.233333, false, genErr)) {
        std::fprintf(stderr, "FAIL: could not generate valid-bframes.ts: %s\n", genErr.c_str());
        return 1;
    }
    for (double pos : {0.0, 0.25, 0.5, 1.5, 1.95, 2.0, 2.05, 2.5, 4.85}) {
        status = rewind_media_probe_video(toUtf8(bframeTs).c_str(), pos, 0.5, &result, errBuf, sizeof(errBuf));
        const int32_t minFrames = pos >= 4.7 ? 1 : 10;
        if (!expect(status == REWIND_MEDIA_OK && result.decoded_frames >= minFrames,
                    "healthy B-frame MPEG-TS must succeed across GOP boundaries and mid-GOP positions")) {
            std::fprintf(stderr, "  pos=%.2f status=%d frames=%d first=%.4f err=%s\n", pos, status, result.decoded_frames, result.first_frame_seconds, errBuf);
            return 1;
        }
    }
    for (double eofPos : {5.1, 70.0, 100.0}) {
        status = rewind_media_probe_video(toUtf8(bframeTs).c_str(), eofPos, 0.5, &result, errBuf, sizeof(errBuf));
        if (!expect(status == REWIND_MEDIA_ERR_NO_FRAMES && result.decoded_frames == 0,
                    "B-frame MPEG-TS past EOF (including >60s) must return REWIND_MEDIA_ERR_NO_FRAMES")) {
            std::fprintf(stderr, "  pos=%.2f status=%d frames=%d err=%s\n", eofPos, status, result.decoded_frames, errBuf);
            return 1;
        }
    }

    // 11. MPEG-TS regression: audio stream starts 50ms earlier than video stream.
    const fs::path avOffsetTs = temp.dir / "valid-av-offset.ts";
    if (!writeSyntheticTs(avOffsetTs, "libopenh264", AV_CODEC_ID_MPEG4, 5, 30, 60, 0, 1.4, true, genErr)) {
        std::fprintf(stderr, "FAIL: could not generate valid-av-offset.ts: %s\n", genErr.c_str());
        return 1;
    }
    for (double pos : {0.0, 0.01, 0.04, 0.5, 1.5, 2.0, 2.5}) {
        status = rewind_media_probe_video(toUtf8(avOffsetTs).c_str(), pos, 0.5, &result, errBuf, sizeof(errBuf));
        if (!expect(status == REWIND_MEDIA_OK && result.decoded_frames >= 10,
                    "MPEG-TS where audio precedes video must succeed at start and mid-GOP positions")) {
            std::fprintf(stderr, "  pos=%.2f status=%d frames=%d first=%.4f err=%s\n", pos, status, result.decoded_frames, result.first_frame_seconds, errBuf);
            return 1;
        }
    }

    // 12. MPEG-TS partial corruption: damaged GOP 0 payload must fail at 0.5s and recover at 2.5s.
    std::vector<uint8_t> tsBytes;
    if (!expect(readFileBytes(h264Ts, tsBytes) && tsBytes.size() > 188 * 20, "reading valid-h264-offset.ts bytes")) return 1;
    size_t corruptedPackets = 0;
    for (size_t off = 188 * 10; off + 188 <= tsBytes.size() / 4; off += 188) {
        if (tsBytes[off] != 0x47) continue;
        const int pid = ((tsBytes[off + 1] & 0x1F) << 8) | tsBytes[off + 2];
        if (pid == 0x100) {
            for (size_t k = 12; k < 188; ++k) {
                tsBytes[off + k] ^= 0xAA;
            }
            ++corruptedPackets;
        }
    }
    if (!expect(corruptedPackets > 0, "should corrupt video TS packets inside GOP 0")) return 1;
    const fs::path partialCorruptTs = temp.dir / "corrupt-gop0.ts";
    if (!expect(writeFileBytes(partialCorruptTs, tsBytes.data(), tsBytes.size()), "writing corrupt-gop0.ts")) return 1;

    status = rewind_media_probe_video(toUtf8(partialCorruptTs).c_str(), 0.5, 0.5, &result, errBuf, sizeof(errBuf));
    if (!expect(status != REWIND_MEDIA_OK && result.decoded_frames == 0,
                "partially corrupt MPEG-TS must reject damaged GOP 0 segment")) {
        std::fprintf(stderr, "  status=%d frames=%d err=%s\n", status, result.decoded_frames, errBuf);
        return 1;
    }
    status = rewind_media_probe_video(toUtf8(partialCorruptTs).c_str(), 2.5, 0.5, &result, errBuf, sizeof(errBuf));
    if (!expect(status == REWIND_MEDIA_OK && result.decoded_frames >= 10,
                "partially corrupt MPEG-TS must succeed when probing intact GOP 1 mid-GOP")) {
        std::fprintf(stderr, "  status=%d frames=%d err=%s\n", status, result.decoded_frames, errBuf);
        return 1;
    }

    // 13. MPEG-TS regression: LGPL HEVC (libkvazaar) GOP=60 with non-zero start_time (0.233333s),
    // far-past-EOF (>60s), and partial GOP-0 corruption recovery.
    if (!expect(avcodec_find_encoder_by_name("libkvazaar") != nullptr,
                "libkvazaar HEVC encoder must be available in the LGPL FFmpeg SDK")) {
        return 1;
    }
    const fs::path hevcTs = temp.dir / "valid-hevc-kvazaar.ts";
    if (!writeSyntheticTs(hevcTs, "libkvazaar", AV_CODEC_ID_NONE, 5, 30, 60, 0, 0.233333, false, genErr, "gop=0,period=60")) {
        std::fprintf(stderr, "FAIL: could not generate valid-hevc-kvazaar.ts: %s\n", genErr.c_str());
        return 1;
    }
    for (double pos : {0.0, 0.25, 0.5, 1.0, 1.5, 1.95, 2.0, 2.05, 2.5, 4.5, 4.85}) {
        status = rewind_media_probe_video(toUtf8(hevcTs).c_str(), pos, 0.5, &result, errBuf, sizeof(errBuf));
        const int32_t minFrames = pos >= 4.7 ? 1 : 10;
        if (!expect(status == REWIND_MEDIA_OK && result.decoded_frames >= minFrames,
                    "healthy libkvazaar HEVC MPEG-TS must succeed at arbitrary mid-GOP and GOP boundary timestamps")) {
            std::fprintf(stderr, "  pos=%.2f status=%d frames=%d first=%.4f err=%s\n", pos, status, result.decoded_frames, result.first_frame_seconds, errBuf);
            return 1;
        }
        if (!expect(result.first_frame_seconds >= pos - 0.08 && result.first_frame_seconds <= pos + 0.08,
                    "HEVC MPEG-TS first_frame_seconds must stay aligned to requested position")) {
            std::fprintf(stderr, "  pos=%.2f first=%.4f\n", pos, result.first_frame_seconds);
            return 1;
        }
    }
    for (double eofPos : {5.1, 65.0, 70.0, 100.0}) {
        status = rewind_media_probe_video(toUtf8(hevcTs).c_str(), eofPos, 0.5, &result, errBuf, sizeof(errBuf));
        if (!expect(status == REWIND_MEDIA_ERR_NO_FRAMES && result.decoded_frames == 0,
                    "HEVC MPEG-TS past EOF (including >60s) must return REWIND_MEDIA_ERR_NO_FRAMES")) {
            std::fprintf(stderr, "  pos=%.2f status=%d frames=%d err=%s\n", eofPos, status, result.decoded_frames, errBuf);
            return 1;
        }
    }

    std::vector<uint8_t> hevcTsBytes;
    if (!expect(readFileBytes(hevcTs, hevcTsBytes) && hevcTsBytes.size() > 188 * 20, "reading valid-hevc-kvazaar.ts bytes")) return 1;
    size_t corruptedHevcPackets = 0;
    for (size_t off = 188 * 10; off + 188 <= hevcTsBytes.size() / 4; off += 188) {
        if (hevcTsBytes[off] != 0x47) continue;
        const int pid = ((hevcTsBytes[off + 1] & 0x1F) << 8) | hevcTsBytes[off + 2];
        if (pid == 0x100) {
            for (size_t k = 12; k < 188; ++k) {
                hevcTsBytes[off + k] ^= 0xAA;
            }
            ++corruptedHevcPackets;
        }
    }
    if (!expect(corruptedHevcPackets > 0, "should corrupt video TS packets inside HEVC GOP 0")) return 1;
    const fs::path partialCorruptHevcTs = temp.dir / "corrupt-hevc-gop0.ts";
    if (!expect(writeFileBytes(partialCorruptHevcTs, hevcTsBytes.data(), hevcTsBytes.size()), "writing corrupt-hevc-gop0.ts")) return 1;

    status = rewind_media_probe_video(toUtf8(partialCorruptHevcTs).c_str(), 0.5, 0.5, &result, errBuf, sizeof(errBuf));
    if (!expect(status != REWIND_MEDIA_OK && result.decoded_frames == 0,
                "partially corrupt HEVC MPEG-TS must reject damaged GOP 0 segment")) {
        std::fprintf(stderr, "  status=%d frames=%d err=%s\n", status, result.decoded_frames, errBuf);
        return 1;
    }
    status = rewind_media_probe_video(toUtf8(partialCorruptHevcTs).c_str(), 2.5, 0.5, &result, errBuf, sizeof(errBuf));
    if (!expect(status == REWIND_MEDIA_OK && result.decoded_frames >= 10,
                "partially corrupt HEVC MPEG-TS must succeed when probing intact GOP 1 mid-GOP")) {
        std::fprintf(stderr, "  status=%d frames=%d err=%s\n", status, result.decoded_frames, errBuf);
        return 1;
    }

    // 14. Open-GOP H.264 MP4 regression: leading cross-GOP B-frames and B-pyramid recovery points.
    const fs::path fixturesDir = fs::path(__FILE__).parent_path() / "Fixtures";
    const fs::path openGopMp4 = fixturesDir / "h264-open-gop.mp4";
    const fs::path openGopPyramidMp4 = fixturesDir / "h264-open-gop-pyramid.mp4";
    for (const fs::path& fixture : {openGopMp4, openGopPyramidMp4}) {
        if (!expect(fs::exists(fixture), "open-GOP H.264 MP4 fixture must exist")) {
            std::fprintf(stderr, "  missing=%s\n", toUtf8(fixture).c_str());
            return 1;
        }
        for (double pos : {0.0, 0.5, 0.87, 0.93, 1.0, 1.07, 1.5, 2.0, 2.5}) {
            status = rewind_media_probe_video(toUtf8(fixture).c_str(), pos, 0.5, &result, errBuf, sizeof(errBuf));
            if (!expect(status == REWIND_MEDIA_OK && result.decoded_frames >= 5,
                        "healthy open-GOP H.264 MP4 must succeed across all GOPs and leading B-frames")) {
                std::fprintf(stderr, "  file=%s pos=%.2f status=%d frames=%d first=%.4f err=%s\n",
                             toUtf8(fixture.filename()).c_str(), pos, status, result.decoded_frames, result.first_frame_seconds, errBuf);
                return 1;
            }
            if (!expect(result.first_frame_seconds >= pos - 0.1 && result.first_frame_seconds <= pos + 0.1,
                        "open-GOP H.264 MP4 first_frame_seconds must stay aligned to requested position")) {
                std::fprintf(stderr, "  file=%s pos=%.2f first=%.4f\n",
                             toUtf8(fixture.filename()).c_str(), pos, result.first_frame_seconds);
                return 1;
            }
        }
        for (double eofPos : {3.1, 70.0}) {
            status = rewind_media_probe_video(toUtf8(fixture).c_str(), eofPos, 0.5, &result, errBuf, sizeof(errBuf));
            if (!expect(status == REWIND_MEDIA_ERR_NO_FRAMES && result.decoded_frames == 0,
                        "open-GOP H.264 MP4 past EOF must return REWIND_MEDIA_ERR_NO_FRAMES")) {
                std::fprintf(stderr, "  file=%s pos=%.2f status=%d frames=%d err=%s\n",
                             toUtf8(fixture.filename()).c_str(), eofPos, status, result.decoded_frames, errBuf);
                return 1;
            }
        }
    }

    // Corrupt GOP 1 inside the open-GOP pyramid MP4 to confirm post-seek H.264 checks still reject real damage.
    std::vector<uint8_t> ogBytes;
    if (!expect(readFileBytes(openGopPyramidMp4, ogBytes) && ogBytes.size() > 1024, "reading h264-open-gop-pyramid.mp4 bytes")) return 1;
    size_t ogMdatOffset = 0;
    size_t ogMdatLength = 0;
    if (!expect(findMdatPayloadRange(ogBytes, ogMdatOffset, ogMdatLength) && ogMdatLength > 256,
                "locating mdat payload in h264-open-gop-pyramid.mp4")) return 1;
    const size_t ogCorruptStart = ogMdatOffset + ogMdatLength * 40 / 100;
    for (size_t i = 0; i < 64 && ogCorruptStart + i < ogMdatOffset + ogMdatLength; ++i) {
        ogBytes[ogCorruptStart + i] ^= 0xFF;
    }
    const fs::path corruptOpenGopMp4 = temp.dir / "corrupt-open-gop-gop1.mp4";
    if (!expect(writeFileBytes(corruptOpenGopMp4, ogBytes.data(), ogBytes.size()), "writing corrupt-open-gop-gop1.mp4")) return 1;

    status = rewind_media_probe_video(toUtf8(corruptOpenGopMp4).c_str(), 1.0, 0.5, &result, errBuf, sizeof(errBuf));
    if (!expect(status != REWIND_MEDIA_OK && result.decoded_frames == 0,
                "corrupt open-GOP H.264 MP4 must reject damaged GOP 1 segment")) {
        std::fprintf(stderr, "  status=%d frames=%d err=%s\n", status, result.decoded_frames, errBuf);
        return 1;
    }
    status = rewind_media_probe_video(toUtf8(corruptOpenGopMp4).c_str(), 2.5, 0.5, &result, errBuf, sizeof(errBuf));
    if (!expect(status == REWIND_MEDIA_OK && result.decoded_frames >= 5,
                "partially corrupt open-GOP H.264 MP4 must recover at intact GOP 2")) {
        std::fprintf(stderr, "  status=%d frames=%d err=%s\n", status, result.decoded_frames, errBuf);
        return 1;
    }

    return 0;
}
