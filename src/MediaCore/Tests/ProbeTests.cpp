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

    return 0;
}
