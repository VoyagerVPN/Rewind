#include "MediaCore.h"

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
#include <string>
#include <vector>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/channel_layout.h>
#include <libavutil/dict.h>
#include <libavutil/opt.h>
}

namespace fs = std::filesystem;

namespace {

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

void writeSimplePattern(AVFrame* frame, int frameIndex) {
    const int w = frame->width;
    const int h = frame->height;
    for (int y = 0; y < h; ++y) {
        uint8_t* row = frame->data[0] + y * frame->linesize[0];
        for (int x = 0; x < w; ++x) {
            row[x] = static_cast<uint8_t>((x + y + frameIndex * 8) & 0xFF);
        }
    }
    for (int y = 0; y < h / 2; ++y) {
        uint8_t* uRow = frame->data[1] + y * frame->linesize[1];
        uint8_t* vRow = frame->data[2] + y * frame->linesize[2];
        for (int x = 0; x < w / 2; ++x) {
            uRow[x] = static_cast<uint8_t>(128 + (x % 32) - 16);
            vRow[x] = static_cast<uint8_t>(128 + (y % 32) - 16);
        }
    }
}

bool flushAndMux(AVFormatContext* fmt, AVCodecContext* enc, AVStream* stream, AVPacket* pkt) {
    if (avcodec_send_frame(enc, nullptr) < 0) {
        return false;
    }
    while (true) {
        const int err = avcodec_receive_packet(enc, pkt);
        if (err == AVERROR_EOF || err == AVERROR(EAGAIN)) {
            break;
        }
        if (err < 0) {
            return false;
        }
        av_packet_rescale_ts(pkt, enc->time_base, stream->time_base);
        pkt->stream_index = stream->index;
        const int writeErr = av_interleaved_write_frame(fmt, pkt);
        av_packet_unref(pkt);
        if (writeErr < 0) {
            return false;
        }
    }
    return true;
}

bool createSyntheticMp4(const fs::path& outputPath, int width, int height, int fps, int frameCount, int audioStreams) {
    const std::string outUtf8 = toUtf8(outputPath);
    AVFormatContext* fmt = nullptr;
    if (avformat_alloc_output_context2(&fmt, nullptr, "mp4", outUtf8.c_str()) < 0 || !fmt) {
        return false;
    }

    const AVCodec* videoCodec = avcodec_find_encoder(AV_CODEC_ID_MPEG4);
    const AVCodec* audioCodec = avcodec_find_encoder(AV_CODEC_ID_AAC);
    if (!videoCodec || !audioCodec) {
        avformat_free_context(fmt);
        return false;
    }

    AVStream* vStream = avformat_new_stream(fmt, nullptr);
    AVCodecContext* vEnc = avcodec_alloc_context3(videoCodec);
    if (!vStream || !vEnc) {
        if (vEnc) avcodec_free_context(&vEnc);
        avformat_free_context(fmt);
        return false;
    }

    vEnc->width = width;
    vEnc->height = height;
    vEnc->pix_fmt = AV_PIX_FMT_YUV420P;
    vEnc->time_base = AVRational{ 1, fps };
    vEnc->framerate = AVRational{ fps, 1 };
    vEnc->bit_rate = 400000;
    vEnc->gop_size = 10;
    if (fmt->oformat->flags & AVFMT_GLOBALHEADER) {
        vEnc->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
    }
    if (avcodec_open2(vEnc, videoCodec, nullptr) < 0 ||
        avcodec_parameters_from_context(vStream->codecpar, vEnc) < 0) {
        avcodec_free_context(&vEnc);
        avformat_free_context(fmt);
        return false;
    }
    vStream->time_base = vEnc->time_base;
    vStream->avg_frame_rate = AVRational{ fps, 1 };

    struct AudioTrack {
        AVStream* stream = nullptr;
        AVCodecContext* enc = nullptr;
    };
    std::vector<AudioTrack> tracks;
    tracks.reserve(static_cast<size_t>(audioStreams));
    bool ok = true;

    for (int i = 0; i < audioStreams; ++i) {
        AudioTrack track;
        track.stream = avformat_new_stream(fmt, nullptr);
        track.enc = avcodec_alloc_context3(audioCodec);
        if (!track.stream || !track.enc) {
            if (track.enc) avcodec_free_context(&track.enc);
            ok = false;
            break;
        }
        track.enc->sample_rate = 48000;
        av_channel_layout_default(&track.enc->ch_layout, 2);
        track.enc->sample_fmt = AV_SAMPLE_FMT_FLTP;
        track.enc->bit_rate = 64000;
        track.enc->time_base = AVRational{ 1, 48000 };
        if (fmt->oformat->flags & AVFMT_GLOBALHEADER) {
            track.enc->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
        }
        if (avcodec_open2(track.enc, audioCodec, nullptr) < 0 ||
            avcodec_parameters_from_context(track.stream->codecpar, track.enc) < 0) {
            avcodec_free_context(&track.enc);
            ok = false;
            break;
        }
        track.stream->time_base = track.enc->time_base;
        tracks.push_back(track);
    }

    if (ok && !(fmt->oformat->flags & AVFMT_NOFILE)) {
        ok = avio_open(&fmt->pb, outUtf8.c_str(), AVIO_FLAG_WRITE) >= 0;
    }
    if (ok) {
        ok = avformat_write_header(fmt, nullptr) >= 0;
    }

    AVPacket* pkt = av_packet_alloc();
    AVFrame* vFrame = av_frame_alloc();
    AVFrame* aFrame = av_frame_alloc();
    if (!pkt || !vFrame || !aFrame) {
        ok = false;
    }

    if (ok) {
        vFrame->format = vEnc->pix_fmt;
        vFrame->width = width;
        vFrame->height = height;
        ok = av_frame_get_buffer(vFrame, 0) >= 0;
    }
    for (int f = 0; ok && f < frameCount; ++f) {
        ok = av_frame_make_writable(vFrame) >= 0;
        if (!ok) break;
        writeSimplePattern(vFrame, f);
        vFrame->pts = f;
        if (avcodec_send_frame(vEnc, vFrame) < 0) {
            ok = false;
            break;
        }
        while (true) {
            const int err = avcodec_receive_packet(vEnc, pkt);
            if (err == AVERROR(EAGAIN) || err == AVERROR_EOF) break;
            if (err < 0) { ok = false; break; }
            av_packet_rescale_ts(pkt, vEnc->time_base, vStream->time_base);
            pkt->stream_index = vStream->index;
            const int writeErr = av_interleaved_write_frame(fmt, pkt);
            av_packet_unref(pkt);
            if (writeErr < 0) { ok = false; break; }
        }
    }
    if (ok) {
        ok = flushAndMux(fmt, vEnc, vStream, pkt);
    }

    const int64_t totalAudioSamples = (static_cast<int64_t>(frameCount) * 48000) / fps;
    for (AudioTrack& track : tracks) {
        if (!ok) break;
        const int frameSize = track.enc->frame_size > 0 ? track.enc->frame_size : 1024;
        av_frame_unref(aFrame);
        aFrame->format = track.enc->sample_fmt;
        aFrame->nb_samples = frameSize;
        if (av_channel_layout_copy(&aFrame->ch_layout, &track.enc->ch_layout) < 0 ||
            av_frame_get_buffer(aFrame, 0) < 0) {
            ok = false;
            break;
        }
        int64_t pts = 0;
        while (ok && pts < totalAudioSamples) {
            if (av_frame_make_writable(aFrame) < 0) { ok = false; break; }
            for (int ch = 0; ch < 2; ++ch) {
                std::memset(aFrame->data[ch], 0, static_cast<size_t>(frameSize) * sizeof(float));
            }
            aFrame->pts = pts;
            pts += frameSize;
            if (avcodec_send_frame(track.enc, aFrame) < 0) { ok = false; break; }
            while (true) {
                const int err = avcodec_receive_packet(track.enc, pkt);
                if (err == AVERROR(EAGAIN) || err == AVERROR_EOF) break;
                if (err < 0) { ok = false; break; }
                av_packet_rescale_ts(pkt, track.enc->time_base, track.stream->time_base);
                pkt->stream_index = track.stream->index;
                const int writeErr = av_interleaved_write_frame(fmt, pkt);
                av_packet_unref(pkt);
                if (writeErr < 0) { ok = false; break; }
            }
        }
        if (ok) {
            ok = flushAndMux(fmt, track.enc, track.stream, pkt);
        }
    }

    if (ok) {
        ok = av_write_trailer(fmt) >= 0;
    }

    av_frame_free(&aFrame);
    av_frame_free(&vFrame);
    av_packet_free(&pkt);
    for (AudioTrack& track : tracks) {
        avcodec_free_context(&track.enc);
    }
    avcodec_free_context(&vEnc);
    if (!(fmt->oformat->flags & AVFMT_NOFILE) && fmt->pb) {
        avio_closep(&fmt->pb);
    }
    avformat_free_context(fmt);
    return ok;
}

bool createLiveMkvWithDurationTag(const fs::path& outputPath, const char* tagKey, const char* tagValue) {
    const std::string outUtf8 = toUtf8(outputPath);
    AVFormatContext* fmt = nullptr;
    if (avformat_alloc_output_context2(&fmt, nullptr, "matroska", outUtf8.c_str()) < 0 || !fmt) {
        return false;
    }

    const AVCodec* videoCodec = avcodec_find_encoder(AV_CODEC_ID_MPEG4);
    if (!videoCodec) {
        avformat_free_context(fmt);
        return false;
    }

    AVStream* vStream = avformat_new_stream(fmt, nullptr);
    AVCodecContext* vEnc = avcodec_alloc_context3(videoCodec);
    if (!vStream || !vEnc) {
        if (vEnc) avcodec_free_context(&vEnc);
        avformat_free_context(fmt);
        return false;
    }

    vEnc->width = 320;
    vEnc->height = 180;
    vEnc->pix_fmt = AV_PIX_FMT_YUV420P;
    vEnc->time_base = AVRational{ 1, 25 };
    vEnc->framerate = AVRational{ 25, 1 };
    vEnc->bit_rate = 250000;
    if (fmt->oformat->flags & AVFMT_GLOBALHEADER) {
        vEnc->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
    }
    if (avcodec_open2(vEnc, videoCodec, nullptr) < 0 ||
        avcodec_parameters_from_context(vStream->codecpar, vEnc) < 0) {
        avcodec_free_context(&vEnc);
        avformat_free_context(fmt);
        return false;
    }
    vStream->time_base = vEnc->time_base;
    av_dict_set(&vStream->metadata, tagKey, tagValue, 0);

    bool ok = avio_open(&fmt->pb, outUtf8.c_str(), AVIO_FLAG_WRITE) >= 0;
    AVDictionary* muxOpts = nullptr;
    av_dict_set(&muxOpts, "live", "1", 0);
    if (ok) {
        ok = avformat_write_header(fmt, &muxOpts) >= 0;
    }
    av_dict_free(&muxOpts);

    AVPacket* pkt = av_packet_alloc();
    AVFrame* vFrame = av_frame_alloc();
    if (!pkt || !vFrame) {
        ok = false;
    }
    if (ok) {
        vFrame->format = vEnc->pix_fmt;
        vFrame->width = vEnc->width;
        vFrame->height = vEnc->height;
        ok = av_frame_get_buffer(vFrame, 0) >= 0;
    }
    for (int f = 0; ok && f < 5; ++f) {
        if (av_frame_make_writable(vFrame) < 0) { ok = false; break; }
        writeSimplePattern(vFrame, f);
        vFrame->pts = f;
        if (avcodec_send_frame(vEnc, vFrame) < 0) { ok = false; break; }
        while (true) {
            const int err = avcodec_receive_packet(vEnc, pkt);
            if (err == AVERROR(EAGAIN) || err == AVERROR_EOF) break;
            if (err < 0) { ok = false; break; }
            av_packet_rescale_ts(pkt, vEnc->time_base, vStream->time_base);
            pkt->stream_index = vStream->index;
            const int writeErr = av_interleaved_write_frame(fmt, pkt);
            av_packet_unref(pkt);
            if (writeErr < 0) { ok = false; break; }
        }
    }
    if (ok) {
        ok = flushAndMux(fmt, vEnc, vStream, pkt);
    }
    if (ok) {
        ok = av_write_trailer(fmt) >= 0;
    }

    av_frame_free(&vFrame);
    av_packet_free(&pkt);
    avcodec_free_context(&vEnc);
    if (fmt->pb) {
        avio_closep(&fmt->pb);
    }
    avformat_free_context(fmt);
    return ok;
}

bool readFileBytes(const fs::path& path, std::vector<uint8_t>& outBytes) {
    std::ifstream in(path, std::ios::binary | std::ios::ate);
    if (!in) {
        return false;
    }
    const std::streamsize size = in.tellg();
    if (size <= 0) {
        return false;
    }
    outBytes.resize(static_cast<size_t>(size));
    in.seekg(0, std::ios::beg);
    return static_cast<bool>(in.read(reinterpret_cast<char*>(outBytes.data()), size));
}

bool verifyJpegDimensions(const fs::path& jpgPath, int expectedW, int expectedH) {
    const std::string utf8 = toUtf8(jpgPath);
    AVFormatContext* fmt = nullptr;
    if (avformat_open_input(&fmt, utf8.c_str(), nullptr, nullptr) < 0 || !fmt) {
        return false;
    }
    bool ok = false;
    if (avformat_find_stream_info(fmt, nullptr) >= 0 && fmt->nb_streams > 0) {
        const AVCodecParameters* par = fmt->streams[0]->codecpar;
        ok = par->codec_type == AVMEDIA_TYPE_VIDEO && par->width == expectedW && par->height == expectedH;
    }
    avformat_close_input(&fmt);
    return ok;
}

bool verifyMkvLacksHeaderDuration(const fs::path& mkvPath) {
    const std::string utf8 = toUtf8(mkvPath);
    AVFormatContext* fmt = nullptr;
    if (avformat_open_input(&fmt, utf8.c_str(), nullptr, nullptr) < 0 || !fmt) {
        return false;
    }
    bool lacksHeaderDuration = false;
    if (avformat_find_stream_info(fmt, nullptr) >= 0 && fmt->nb_streams > 0) {
        const AVStream* stream = fmt->streams[0];
        lacksHeaderDuration = (fmt->duration == AV_NOPTS_VALUE || fmt->duration <= 0) &&
                              (stream->duration == AV_NOPTS_VALUE || stream->duration <= 0);
    }
    avformat_close_input(&fmt);
    return lacksHeaderDuration;
}

} // namespace

int main() {
    av_log_set_level(AV_LOG_QUIET);

    const fs::path tempRoot = fs::temp_directory_path() /
                              (L"rewind-index-tests-" + std::to_wstring(GetCurrentProcessId()));
    std::error_code ec;
    fs::remove_all(tempRoot, ec);
    const fs::path unicodeDir = tempRoot / L"\u043a\u043b\u0438\u043f-\u0442\u0435\u0441\u0442";
    fs::create_directories(unicodeDir, ec);
    if (ec) {
        return fail("Failed to create temp directory"), 1;
    }

    bool passed = true;
    char errorBuf[512] = {};

    // 1. 3-audio-stream MP4 with Unicode path + thumbnail JPEG verification.
    const fs::path mp4Path = unicodeDir / L"sample_3audio.mp4";
    const fs::path thumbPath = unicodeDir / L"\u043f\u0440\u0435\u0432\u044c\u044e.jpg";
    if (!createSyntheticMp4(mp4Path, 640, 360, 30, 15, 3)) {
        passed = fail("Failed to create 3-audio-stream MP4 fixture");
    } else {
        const std::string mp4Utf8 = toUtf8(mp4Path);
        const std::string thumbUtf8 = toUtf8(thumbPath);
        RewindClipInfo info{};
        const int32_t status = rewind_media_inspect_clip(mp4Utf8.c_str(), thumbUtf8.c_str(), 480, &info, errorBuf, sizeof(errorBuf));
        if (status != REWIND_MEDIA_OK) {
            passed = fail("Inspect 3-audio-stream MP4 failed", errorBuf);
        } else {
            if (info.width != 640 || info.height != 360) {
                passed = fail("Unexpected MP4 dimensions");
            }
            if (std::abs(info.fps - 30.0) > 0.1) {
                passed = fail("Unexpected MP4 fps");
            }
            if (info.duration_seconds < 0.45 || info.duration_seconds > 1.0) {
                passed = fail("Unexpected MP4 duration");
            }
            if (info.audio_stream_count != 3) {
                passed = fail("Expected 3 audio streams in MP4");
            }
            if (info.thumbnail_written != 1) {
                passed = fail("Expected thumbnail_written == 1");
            }

            std::vector<uint8_t> jpegBytes;
            if (!readFileBytes(thumbPath, jpegBytes) || jpegBytes.size() < 4 ||
                jpegBytes[0] != 0xFF || jpegBytes[1] != 0xD8 ||
                jpegBytes[jpegBytes.size() - 2] != 0xFF || jpegBytes[jpegBytes.size() - 1] != 0xD9) {
                passed = fail("Generated thumbnail is not a valid JPEG (missing SOI/EOI)");
            } else if (!verifyJpegDimensions(thumbPath, 480, 270)) {
                passed = fail("Generated JPEG thumbnail dimensions mismatch (expected 480x270)");
            }
        }

        // 2. Metadata-only mode (null and empty thumbnail path).
        RewindClipInfo metaOnly{};
        if (rewind_media_inspect_clip(mp4Utf8.c_str(), nullptr, 480, &metaOnly, errorBuf, sizeof(errorBuf)) != REWIND_MEDIA_OK ||
            metaOnly.width != 640 || metaOnly.height != 360 || metaOnly.audio_stream_count != 3 || metaOnly.thumbnail_written != 0) {
            passed = fail("Metadata-only inspect (null thumbnail path) failed", errorBuf);
        }
        RewindClipInfo metaEmpty{};
        if (rewind_media_inspect_clip(mp4Utf8.c_str(), "", 480, &metaEmpty, errorBuf, sizeof(errorBuf)) != REWIND_MEDIA_OK ||
            metaEmpty.thumbnail_written != 0 || metaEmpty.audio_stream_count != 3) {
            passed = fail("Metadata-only inspect (empty thumbnail path) failed", errorBuf);
        }

        // Valid-header clip with unwritable thumbnail path must still return OK with thumbnail_written == 0.
        const std::string badThumbUtf8 = toUtf8(tempRoot / L"missing-dir" / L"thumb.jpg");
        RewindClipInfo thumbFailInfo{};
        if (rewind_media_inspect_clip(mp4Utf8.c_str(), badThumbUtf8.c_str(), 480, &thumbFailInfo, errorBuf, sizeof(errorBuf)) != REWIND_MEDIA_OK ||
            thumbFailInfo.thumbnail_written != 0 || thumbFailInfo.audio_stream_count != 3) {
            passed = fail("Unwritable thumbnail path should return OK with thumbnail_written == 0", errorBuf);
        }
    }

    // 3. MKV DURATION tag fallback (live Matroska header omits numeric Duration).
    const fs::path mkvPath = tempRoot / L"tag_duration.mkv";
    if (!createLiveMkvWithDurationTag(mkvPath, "DURATION-eng", "00:01:23.456000000")) {
        passed = fail("Failed to create live MKV fixture with DURATION tag");
    } else if (!verifyMkvLacksHeaderDuration(mkvPath)) {
        passed = fail("Live MKV fixture unexpectedly contains header duration; tag parser would not be exercised");
    } else {
        const std::string mkvUtf8 = toUtf8(mkvPath);
        RewindClipInfo mkvInfo{};
        if (rewind_media_inspect_clip(mkvUtf8.c_str(), nullptr, 480, &mkvInfo, errorBuf, sizeof(errorBuf)) != REWIND_MEDIA_OK) {
            passed = fail("Inspect MKV with DURATION tag failed", errorBuf);
        } else {
            if (mkvInfo.width != 320 || mkvInfo.height != 180 || mkvInfo.audio_stream_count != 0) {
                passed = fail("Unexpected MKV stream metadata");
            }
            if (std::abs(mkvInfo.duration_seconds - 83.456) > 0.001) {
                passed = fail("MKV DURATION tag was not parsed accurately");
            }
        }
    }

    // 4. Corrupt, empty, missing, and invalid-argument error handling.
    const fs::path corruptPath = tempRoot / L"corrupt.mp4";
    {
        std::ofstream out(corruptPath, std::ios::binary);
        out << "this is definitely not a valid media container payload";
    }
    RewindClipInfo errInfo{};
    if (rewind_media_inspect_clip(toUtf8(corruptPath).c_str(), nullptr, 480, &errInfo, errorBuf, sizeof(errorBuf)) != REWIND_MEDIA_ERR_FORMAT ||
        errorBuf[0] == '\0') {
        passed = fail("Corrupt file should return REWIND_MEDIA_ERR_FORMAT with error message");
    }

    const fs::path emptyPath = tempRoot / L"empty.mp4";
    {
        std::ofstream out(emptyPath, std::ios::binary);
    }
    if (rewind_media_inspect_clip(toUtf8(emptyPath).c_str(), nullptr, 480, &errInfo, errorBuf, sizeof(errorBuf)) == REWIND_MEDIA_OK) {
        passed = fail("Empty file must fail inspect");
    }

    const fs::path missingPath = tempRoot / L"does-not-exist.mp4";
    if (rewind_media_inspect_clip(toUtf8(missingPath).c_str(), nullptr, 480, &errInfo, errorBuf, sizeof(errorBuf)) != REWIND_MEDIA_ERR_IO) {
        passed = fail("Missing file should return REWIND_MEDIA_ERR_IO");
    }

    if (rewind_media_inspect_clip(nullptr, nullptr, 480, &errInfo, errorBuf, sizeof(errorBuf)) != REWIND_MEDIA_ERR_INVALID_ARG ||
        rewind_media_inspect_clip(toUtf8(corruptPath).c_str(), nullptr, 480, nullptr, errorBuf, sizeof(errorBuf)) != REWIND_MEDIA_ERR_INVALID_ARG) {
        passed = fail("Null arguments should return REWIND_MEDIA_ERR_INVALID_ARG");
    }

    fs::remove_all(tempRoot, ec);
    return passed ? 0 : 1;
}
