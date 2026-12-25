#include "MediaCoreCommon.h"

#include <cmath>
#include <deque>
#include <limits>
#include <unordered_map>
#include <vector>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

namespace {

constexpr int32_t kOutputRate = REWIND_AUDIO_SAMPLE_RATE;
constexpr int32_t kOutputChannelsPerSlot = 2;
constexpr size_t kMaxQueuedPacketsPerSlot = 512;
constexpr int64_t kMaxGapSilenceFrames = 60LL * kOutputRate;
constexpr double kSeekPrerollSeconds = 0.05;

struct AvChannelLayoutGuard {
    AVChannelLayout layout{};

    AvChannelLayoutGuard() noexcept = default;
    ~AvChannelLayoutGuard() noexcept {
        av_channel_layout_uninit(&layout);
    }
    AvChannelLayoutGuard(const AvChannelLayoutGuard&) = delete;
    AvChannelLayoutGuard& operator=(const AvChannelLayoutGuard&) = delete;
};

int32_t mapAvError(int avErr) noexcept {
    if (avErr == AVERROR(ENOENT) || avErr == AVERROR(EACCES) || avErr == AVERROR(EIO)) {
        return REWIND_MEDIA_ERR_IO;
    }
    return REWIND_MEDIA_ERR_FORMAT;
}

std::string normalizePathKey(const char* pathUtf8) {
    if (!pathUtf8 || pathUtf8[0] == '\0') return {};

    int wideLen = MultiByteToWideChar(CP_UTF8, 0, pathUtf8, -1, nullptr, 0);
    if (wideLen > 1) {
        std::wstring wide(static_cast<size_t>(wideLen), L'\0');
        if (MultiByteToWideChar(CP_UTF8, 0, pathUtf8, -1, wide.data(), wideLen) > 0) {
            DWORD fullLen = GetFullPathNameW(wide.c_str(), 0, nullptr, nullptr);
            if (fullLen > 0) {
                std::wstring full(static_cast<size_t>(fullLen), L'\0');
                DWORD written = GetFullPathNameW(wide.c_str(), fullLen, full.data(), nullptr);
                if (written > 0 && written < fullLen) {
                    full.resize(written);
                    for (wchar_t& ch : full) {
                        if (ch == L'/') ch = L'\\';
                    }
                    std::wstring lowered(full.size(), L'\0');
                    const int mapped = LCMapStringEx(
                        LOCALE_NAME_INVARIANT,
                        LCMAP_LOWERCASE,
                        full.data(),
                        static_cast<int>(full.size()),
                        lowered.data(),
                        static_cast<int>(lowered.size()),
                        nullptr,
                        nullptr,
                        0);
                    const std::wstring& normalized = mapped > 0 ? lowered : full;
                    const int normalizedLen = mapped > 0 ? mapped : static_cast<int>(full.size());
                    int utf8Len = WideCharToMultiByte(CP_UTF8, 0, normalized.data(), normalizedLen, nullptr, 0, nullptr, nullptr);
                    if (utf8Len > 0) {
                        std::string out(static_cast<size_t>(utf8Len), '\0');
                        if (WideCharToMultiByte(CP_UTF8, 0, normalized.data(), normalizedLen, out.data(), utf8Len, nullptr, nullptr) > 0) {
                            return out;
                        }
                    }
                }
            }
        }
    }

    std::string fallback(pathUtf8);
    for (char& ch : fallback) {
        if (ch == '/') ch = '\\';
        else if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch - 'A' + 'a');
    }
    return fallback;
}

struct InputSource {
    rewind_media::AvFormatInputPtr fmt;
    int primaryAudioStreamIndex = -1;
    // Negative MP4 start_time represents AAC preroll before presentation t=0, not a clip origin shift.
    double baseTimeSec = 0.0;
    bool eof = false;
    std::vector<int> slotIndices;
};

struct SlotState {
    bool active = false;
    int inputIndex = -1;
    int streamIndex = -1;
    AVStream* stream = nullptr;
    rewind_media::AvCodecContextPtr codecCtx;
    rewind_media::SwrContextPtr swrCtx;
    AVChannelLayout swrInLayout{};
    int swrInRate = 0;
    AVSampleFormat swrInFmt = AV_SAMPLE_FMT_NONE;

    std::deque<rewind_media::AvPacketPtr> packetQueue;
    bool drainSent = false;
    bool codecEof = false;
    bool slotEof = false;

    bool seekingToTarget = true;
    bool seenFirstFrameAfterSeek = false;
    double seekOriginSec = 0.0;
    double targetSeconds = 0.0;
    double fallbackNextPtsSec = 0.0;
    int64_t emittedOrBufferedFrames = 0;

    std::vector<float> fifo;
    size_t fifoReadFrame = 0;
    std::vector<float> resampleScratch;

    ~SlotState() noexcept {
        av_channel_layout_uninit(&swrInLayout);
    }

    size_t fifoFrameCount() const noexcept {
        return (fifo.size() / static_cast<size_t>(kOutputChannelsPerSlot)) - fifoReadFrame;
    }

    void compactFifo() {
        const size_t totalFrames = fifo.size() / static_cast<size_t>(kOutputChannelsPerSlot);
        if (fifoReadFrame == 0) return;
        if (fifoReadFrame >= totalFrames) {
            fifo.clear();
            fifoReadFrame = 0;
            return;
        }
        if (fifoReadFrame >= 4096 || fifoReadFrame * 2 >= totalFrames) {
            const size_t readOffset = fifoReadFrame * static_cast<size_t>(kOutputChannelsPerSlot);
            const size_t remaining = fifo.size() - readOffset;
            std::memmove(fifo.data(), fifo.data() + readOffset, remaining * sizeof(float));
            fifo.resize(remaining);
            fifoReadFrame = 0;
        }
    }

    void appendStereo(const float* samples, size_t frames) {
        if (frames == 0) return;
        const size_t floatCount = frames * static_cast<size_t>(kOutputChannelsPerSlot);
        fifo.insert(fifo.end(), samples, samples + floatCount);
        emittedOrBufferedFrames += static_cast<int64_t>(frames);
    }

    void appendSilence(size_t frames) {
        if (frames == 0) return;
        const size_t floatCount = frames * static_cast<size_t>(kOutputChannelsPerSlot);
        fifo.resize(fifo.size() + floatCount, 0.0f);
        emittedOrBufferedFrames += static_cast<int64_t>(frames);
    }

    void resetForSeek(double positionSeconds) {
        packetQueue.clear();
        drainSent = false;
        codecEof = false;
        slotEof = false;
        seekingToTarget = true;
        seenFirstFrameAfterSeek = false;
        seekOriginSec = positionSeconds;
        targetSeconds = positionSeconds;
        fallbackNextPtsSec = positionSeconds;
        emittedOrBufferedFrames = 0;
        fifo.clear();
        fifoReadFrame = 0;
        swrCtx.reset();
        av_channel_layout_uninit(&swrInLayout);
        swrInRate = 0;
        swrInFmt = AV_SAMPLE_FMT_NONE;
        if (codecCtx) {
            avcodec_flush_buffers(codecCtx.get());
        }
    }
};

bool ensureResampler(SlotState& slot, const AVFrame* frame, char* errorBuf, int32_t errorBufSize) {
    const int inRate = frame->sample_rate > 0 ? frame->sample_rate : slot.codecCtx->sample_rate;
    const AVSampleFormat inFmt = static_cast<AVSampleFormat>(frame->format);
    if (inRate <= 0 || inFmt == AV_SAMPLE_FMT_NONE) {
        rewind_media::writeError(errorBuf, errorBufSize, "Decoded audio frame has invalid sample rate or format.");
        return false;
    }

    AvChannelLayoutGuard inLayout;
    if (frame->ch_layout.nb_channels <= 0) {
        rewind_media::writeError(errorBuf, errorBufSize, "Decoded audio frame has no channels.");
        return false;
    }
    if (frame->ch_layout.order == AV_CHANNEL_ORDER_UNSPEC) {
        av_channel_layout_default(&inLayout.layout, frame->ch_layout.nb_channels);
    } else if (av_channel_layout_copy(&inLayout.layout, &frame->ch_layout) < 0) {
        rewind_media::writeError(errorBuf, errorBufSize, "Failed to copy input audio channel layout.");
        return false;
    }

    if (slot.swrCtx &&
        slot.swrInRate == inRate &&
        slot.swrInFmt == inFmt &&
        av_channel_layout_compare(&slot.swrInLayout, &inLayout.layout) == 0) {
        return true;
    }

    slot.swrCtx.reset();
    av_channel_layout_uninit(&slot.swrInLayout);

    AVChannelLayout outLayout = AV_CHANNEL_LAYOUT_STEREO;
    SwrContext* rawSwr = nullptr;
    int avErr = swr_alloc_set_opts2(
        &rawSwr,
        &outLayout,
        AV_SAMPLE_FMT_FLT,
        kOutputRate,
        &inLayout.layout,
        inFmt,
        inRate,
        0,
        nullptr);
    if (avErr < 0 || !rawSwr) {
        if (rawSwr) swr_free(&rawSwr);
        rewind_media::writeAvError(errorBuf, errorBufSize, "swr_alloc_set_opts2 failed", avErr);
        return false;
    }
    slot.swrCtx.reset(rawSwr);

    avErr = swr_init(slot.swrCtx.get());
    if (avErr < 0) {
        slot.swrCtx.reset();
        rewind_media::writeAvError(errorBuf, errorBufSize, "swr_init failed", avErr);
        return false;
    }

    if (av_channel_layout_copy(&slot.swrInLayout, &inLayout.layout) < 0) {
        slot.swrCtx.reset();
        rewind_media::writeError(errorBuf, errorBufSize, "Failed to store input audio channel layout.");
        return false;
    }
    slot.swrInRate = inRate;
    slot.swrInFmt = inFmt;
    return true;
}

int convertFrame(SlotState& slot, const AVFrame* frame, char* errorBuf, int32_t errorBufSize) {
    const int inSamples = frame ? frame->nb_samples : 0;
    const int capacity = swr_get_out_samples(slot.swrCtx.get(), inSamples);
    if (capacity < 0) {
        rewind_media::writeAvError(errorBuf, errorBufSize, "swr_get_out_samples failed", capacity);
        return capacity;
    }
    if (capacity == 0) return 0;

    const size_t neededFloats = static_cast<size_t>(capacity) * static_cast<size_t>(kOutputChannelsPerSlot);
    if (slot.resampleScratch.size() < neededFloats) {
        slot.resampleScratch.resize(neededFloats);
    }

    uint8_t* outPlanes[1] = { reinterpret_cast<uint8_t*>(slot.resampleScratch.data()) };
    const uint8_t* const* inPlanes = frame ? const_cast<const uint8_t* const*>(frame->extended_data) : nullptr;
    const int converted = swr_convert(slot.swrCtx.get(), outPlanes, capacity, inPlanes, inSamples);
    if (converted < 0) {
        rewind_media::writeAvError(errorBuf, errorBufSize, "swr_convert failed", converted);
    }
    return converted;
}

int32_t processDecodedFrame(SlotState& slot, const InputSource& input, const AVFrame* frame, char* errorBuf, int32_t errorBufSize) {
    if (frame->nb_samples <= 0) return REWIND_MEDIA_OK;

    const int inRate = frame->sample_rate > 0 ? frame->sample_rate : slot.codecCtx->sample_rate;
    if (inRate <= 0) {
        rewind_media::writeError(errorBuf, errorBufSize, "Decoded audio frame has invalid sample rate.");
        return REWIND_MEDIA_ERR_CODEC;
    }

    const int64_t pts = (frame->best_effort_timestamp != AV_NOPTS_VALUE) ? frame->best_effort_timestamp : frame->pts;
    const double frameStartSec = (pts != AV_NOPTS_VALUE)
        ? (static_cast<double>(pts) * av_q2d(slot.stream->time_base) - input.baseTimeSec)
        : slot.fallbackNextPtsSec;
    const double frameDurSec = static_cast<double>(frame->nb_samples) / static_cast<double>(inRate);
    const double frameEndSec = frameStartSec + frameDurSec;
    slot.fallbackNextPtsSec = frameEndSec;

    if (!slot.seekingToTarget) {
        if (!ensureResampler(slot, frame, errorBuf, errorBufSize)) return REWIND_MEDIA_ERR_CODEC;
        const int outFrames = convertFrame(slot, frame, errorBuf, errorBufSize);
        if (outFrames < 0) return REWIND_MEDIA_ERR_CODEC;
        slot.appendStereo(slot.resampleScratch.data(), static_cast<size_t>(outFrames));
        return REWIND_MEDIA_OK;
    }

    const double halfOutSampleSec = 0.5 / static_cast<double>(kOutputRate);
    if (frameEndSec <= slot.targetSeconds + halfOutSampleSec) {
        // Warm up the resampler briefly before the target timestamp when sample-rate conversion is active.
        if (inRate != kOutputRate && frameEndSec >= slot.targetSeconds - 0.05) {
            if (!ensureResampler(slot, frame, errorBuf, errorBufSize)) return REWIND_MEDIA_ERR_CODEC;
            if (convertFrame(slot, frame, errorBuf, errorBufSize) < 0) return REWIND_MEDIA_ERR_CODEC;
        }
        return REWIND_MEDIA_OK;
    }

    if (!ensureResampler(slot, frame, errorBuf, errorBufSize)) return REWIND_MEDIA_ERR_CODEC;
    const int64_t delayInSamples = swr_get_delay(slot.swrCtx.get(), inRate);
    const int outFrames = convertFrame(slot, frame, errorBuf, errorBufSize);
    if (outFrames < 0) return REWIND_MEDIA_ERR_CODEC;
    if (outFrames == 0) return REWIND_MEDIA_OK;

    const double outStartSec = frameStartSec - (static_cast<double>(delayInSamples) / static_cast<double>(inRate));
    const int64_t deltaFrames = static_cast<int64_t>(std::llround((outStartSec - slot.targetSeconds) * static_cast<double>(kOutputRate)));
    if (deltaFrames < 0) {
        const uint64_t skip = static_cast<uint64_t>(-deltaFrames);
        if (skip >= static_cast<uint64_t>(outFrames)) {
            return REWIND_MEDIA_OK;
        }
        const size_t remaining = static_cast<size_t>(outFrames) - static_cast<size_t>(skip);
        const size_t srcOffset = static_cast<size_t>(skip) * static_cast<size_t>(kOutputChannelsPerSlot);
        slot.appendStereo(slot.resampleScratch.data() + srcOffset, remaining);
    } else {
        if (!slot.seenFirstFrameAfterSeek && deltaFrames > 0) {
            const size_t gap = static_cast<size_t>((std::min)(deltaFrames, kMaxGapSilenceFrames));
            slot.appendSilence(gap);
        }
        slot.appendStereo(slot.resampleScratch.data(), static_cast<size_t>(outFrames));
    }

    slot.seekingToTarget = false;
    slot.seenFirstFrameAfterSeek = true;
    return REWIND_MEDIA_OK;
}

int32_t flushSlotResampler(SlotState& slot, char* errorBuf, int32_t errorBufSize) {
    if (!slot.swrCtx || slot.seekingToTarget) return REWIND_MEDIA_OK;
    while (true) {
        const int outFrames = convertFrame(slot, nullptr, errorBuf, errorBufSize);
        if (outFrames < 0) return REWIND_MEDIA_ERR_CODEC;
        if (outFrames == 0) break;
        slot.appendStereo(slot.resampleScratch.data(), static_cast<size_t>(outFrames));
    }
    return REWIND_MEDIA_OK;
}

int32_t decodeSlotUpTo(
    SlotState& slot,
    const InputSource& input,
    size_t targetFrames,
    AVFrame* frame,
    char* errorBuf,
    int32_t errorBufSize) {
    while (slot.fifoFrameCount() < targetFrames && !slot.slotEof) {
        if (!slot.codecEof) {
            const int recErr = avcodec_receive_frame(slot.codecCtx.get(), frame);
            if (recErr == 0) {
                const int32_t status = processDecodedFrame(slot, input, frame, errorBuf, errorBufSize);
                av_frame_unref(frame);
                if (status != REWIND_MEDIA_OK) return status;
                continue;
            }
            if (recErr == AVERROR_EOF) {
                slot.codecEof = true;
                const int32_t status = flushSlotResampler(slot, errorBuf, errorBufSize);
                slot.slotEof = true;
                if (status != REWIND_MEDIA_OK) return status;
                break;
            }
            if (recErr != AVERROR(EAGAIN)) {
                rewind_media::writeAvError(errorBuf, errorBufSize, "avcodec_receive_frame failed", recErr);
                return REWIND_MEDIA_ERR_CODEC;
            }
        }

        if (!slot.packetQueue.empty()) {
            rewind_media::AvPacketPtr pkt = std::move(slot.packetQueue.front());
            slot.packetQueue.pop_front();
            const int sendErr = avcodec_send_packet(slot.codecCtx.get(), pkt.get());
            if (sendErr == AVERROR(EAGAIN)) {
                slot.packetQueue.push_front(std::move(pkt));
                break;
            }
            if (sendErr == AVERROR_INVALIDDATA) {
                continue;
            }
            if (sendErr == AVERROR_EOF) {
                slot.codecEof = true;
                continue;
            }
            if (sendErr < 0) {
                rewind_media::writeAvError(errorBuf, errorBufSize, "avcodec_send_packet failed", sendErr);
                return REWIND_MEDIA_ERR_CODEC;
            }
            continue;
        }

        if (input.eof && !slot.drainSent) {
            const int drainErr = avcodec_send_packet(slot.codecCtx.get(), nullptr);
            slot.drainSent = true;
            if (drainErr < 0 && drainErr != AVERROR_EOF && drainErr != AVERROR(EAGAIN)) {
                rewind_media::writeAvError(errorBuf, errorBufSize, "Audio decoder drain failed", drainErr);
                return REWIND_MEDIA_ERR_CODEC;
            }
            continue;
        }

        break;
    }

    return REWIND_MEDIA_OK;
}

int32_t demuxOnePacket(
    InputSource& input,
    SlotState slots[REWIND_AUDIO_SLOT_COUNT],
    AVPacket* scratchPkt,
    char* errorBuf,
    int32_t errorBufSize) {
    av_packet_unref(scratchPkt);
    const int readErr = av_read_frame(input.fmt.get(), scratchPkt);
    if (readErr == AVERROR_EOF) {
        input.eof = true;
        return REWIND_MEDIA_EOF;
    }
    if (readErr < 0) {
        rewind_media::writeAvError(errorBuf, errorBufSize, "av_read_frame failed", readErr);
        return mapAvError(readErr);
    }

    int lastTargetSlot = -1;
    int matchCount = 0;
    for (int slotIndex : input.slotIndices) {
        if (slots[slotIndex].active && slots[slotIndex].streamIndex == scratchPkt->stream_index) {
            lastTargetSlot = slotIndex;
            ++matchCount;
        }
    }
    if (matchCount == 0) {
        av_packet_unref(scratchPkt);
        return REWIND_MEDIA_OK;
    }

    for (int slotIndex : input.slotIndices) {
        SlotState& slot = slots[slotIndex];
        if (!slot.active || slot.streamIndex != scratchPkt->stream_index) continue;
        rewind_media::AvPacketPtr queued(av_packet_alloc());
        if (!queued) {
            av_packet_unref(scratchPkt);
            rewind_media::writeError(errorBuf, errorBufSize, "Out of memory allocating audio packet.");
            return REWIND_MEDIA_ERR_INTERNAL;
        }
        if (slotIndex == lastTargetSlot) {
            av_packet_move_ref(queued.get(), scratchPkt);
        } else {
            const int refErr = av_packet_ref(queued.get(), scratchPkt);
            if (refErr < 0) {
                av_packet_unref(scratchPkt);
                rewind_media::writeAvError(errorBuf, errorBufSize, "av_packet_ref failed", refErr);
                return REWIND_MEDIA_ERR_INTERNAL;
            }
        }
        slot.packetQueue.push_back(std::move(queued));
    }

    return REWIND_MEDIA_OK;
}

int findAudioStreamIndex(const AVFormatContext* fmt, int32_t ordinal) noexcept {
    int32_t seen = 0;
    for (unsigned int i = 0; i < fmt->nb_streams; ++i) {
        const AVStream* st = fmt->streams[i];
        if (st && st->codecpar && st->codecpar->codec_type == AVMEDIA_TYPE_AUDIO) {
            if (seen == ordinal) return static_cast<int>(i);
            ++seen;
        }
    }
    return -1;
}

} // namespace

struct RewindAudioDecoder {
    std::vector<InputSource> inputs;
    SlotState slots[REWIND_AUDIO_SLOT_COUNT];
    rewind_media::AvFramePtr scratchFrame;
    rewind_media::AvPacketPtr scratchPacket;
};

extern "C" {

REWIND_MEDIA_API int32_t rewind_audio_decoder_open(
    const RewindAudioSourceSpec sources[REWIND_AUDIO_SLOT_COUNT],
    RewindAudioDecoder** out_decoder,
    char* error_buf,
    int32_t error_buf_size) {
    if (out_decoder) *out_decoder = nullptr;
    if (!sources || !out_decoder) {
        rewind_media::writeError(error_buf, error_buf_size, "Invalid audio decoder open arguments.");
        return REWIND_MEDIA_ERR_INVALID_ARG;
    }

    (void)rewind_media_version();

    try {
        auto decoder = std::make_unique<RewindAudioDecoder>();
        decoder->scratchFrame.reset(av_frame_alloc());
        decoder->scratchPacket.reset(av_packet_alloc());
        if (!decoder->scratchFrame || !decoder->scratchPacket) {
            rewind_media::writeError(error_buf, error_buf_size, "Out of memory allocating decoder scratch buffers.");
            return REWIND_MEDIA_ERR_INTERNAL;
        }

        std::unordered_map<std::string, int> pathToInput;
        for (int s = 0; s < REWIND_AUDIO_SLOT_COUNT; ++s) {
            const RewindAudioSourceSpec& spec = sources[s];
            if (!spec.file_utf8 || spec.file_utf8[0] == '\0') {
                continue;
            }
            if (spec.audio_stream_ordinal < 0) {
                rewind_media::writeError(error_buf, error_buf_size, "Audio stream ordinal must be non-negative.");
                return REWIND_MEDIA_ERR_INVALID_ARG;
            }

            const std::string key = normalizePathKey(spec.file_utf8);
            int inputIndex = -1;
            const auto existing = pathToInput.find(key);
            if (existing != pathToInput.end()) {
                inputIndex = existing->second;
            } else {
                AVFormatContext* rawFmt = nullptr;
                int avErr = avformat_open_input(&rawFmt, spec.file_utf8, nullptr, nullptr);
                if (avErr < 0 || !rawFmt) {
                    if (rawFmt) avformat_close_input(&rawFmt);
                    rewind_media::writeAvError(error_buf, error_buf_size, "Could not open audio input", avErr);
                    return mapAvError(avErr);
                }

                InputSource input;
                input.fmt.reset(rawFmt);
                avErr = avformat_find_stream_info(input.fmt.get(), nullptr);
                if (avErr < 0) {
                    rewind_media::writeAvError(error_buf, error_buf_size, "Could not probe audio streams", avErr);
                    return REWIND_MEDIA_ERR_FORMAT;
                }
                if (input.fmt->start_time != AV_NOPTS_VALUE && input.fmt->start_time > 0) {
                    input.baseTimeSec = static_cast<double>(input.fmt->start_time) / static_cast<double>(AV_TIME_BASE);
                }

                inputIndex = static_cast<int>(decoder->inputs.size());
                decoder->inputs.push_back(std::move(input));
                pathToInput.emplace(key, inputIndex);
            }

            InputSource& input = decoder->inputs[static_cast<size_t>(inputIndex)];
            const int streamIndex = findAudioStreamIndex(input.fmt.get(), spec.audio_stream_ordinal);
            if (streamIndex < 0) {
                rewind_media::writeError(error_buf, error_buf_size, "Requested audio stream ordinal was not found.");
                return REWIND_MEDIA_ERR_FORMAT;
            }

            AVStream* stream = input.fmt->streams[streamIndex];
            const AVCodec* codec = avcodec_find_decoder(stream->codecpar->codec_id);
            if (!codec) {
                rewind_media::writeError(error_buf, error_buf_size, "No decoder available for audio stream.");
                return REWIND_MEDIA_ERR_CODEC;
            }

            SlotState& slot = decoder->slots[s];
            slot.codecCtx.reset(avcodec_alloc_context3(codec));
            if (!slot.codecCtx) {
                rewind_media::writeError(error_buf, error_buf_size, "Out of memory allocating audio codec context.");
                return REWIND_MEDIA_ERR_INTERNAL;
            }

            int avErr = avcodec_parameters_to_context(slot.codecCtx.get(), stream->codecpar);
            if (avErr < 0) {
                rewind_media::writeAvError(error_buf, error_buf_size, "avcodec_parameters_to_context failed", avErr);
                return REWIND_MEDIA_ERR_CODEC;
            }
            slot.codecCtx->pkt_timebase = stream->time_base;

            avErr = avcodec_open2(slot.codecCtx.get(), codec, nullptr);
            if (avErr < 0) {
                rewind_media::writeAvError(error_buf, error_buf_size, "avcodec_open2 failed", avErr);
                return REWIND_MEDIA_ERR_CODEC;
            }

            slot.active = true;
            slot.inputIndex = inputIndex;
            slot.streamIndex = streamIndex;
            slot.stream = stream;
            slot.resetForSeek(0.0);

            input.slotIndices.push_back(s);
        }

        for (InputSource& input : decoder->inputs) {
            std::vector<bool> selected(input.fmt->nb_streams, false);
            double bestDurationSec = -1.0;
            for (int slotIndex : input.slotIndices) {
                const int stIndex = decoder->slots[slotIndex].streamIndex;
                if (stIndex >= 0 && static_cast<unsigned int>(stIndex) < input.fmt->nb_streams) {
                    selected[static_cast<size_t>(stIndex)] = true;
                    const AVStream* st = input.fmt->streams[stIndex];
                    double streamDurationSec = 0.0;
                    if (st && st->duration != AV_NOPTS_VALUE && st->duration > 0 && st->time_base.num > 0 && st->time_base.den > 0) {
                        streamDurationSec = static_cast<double>(st->duration) * av_q2d(st->time_base);
                    }
                    if (input.primaryAudioStreamIndex < 0 || streamDurationSec > bestDurationSec) {
                        input.primaryAudioStreamIndex = stIndex;
                        bestDurationSec = streamDurationSec;
                    }
                }
            }
            for (unsigned int i = 0; i < input.fmt->nb_streams; ++i) {
                if (input.fmt->streams[i]) {
                    // Skip video/subtitle/unselected streams inside the demuxer to avoid reading unused media data from disk.
                    input.fmt->streams[i]->discard = selected[i] ? AVDISCARD_DEFAULT : AVDISCARD_ALL;
                }
            }
        }

        *out_decoder = decoder.release();
        return REWIND_MEDIA_OK;
    } catch (...) {
        rewind_media::writeError(error_buf, error_buf_size, "Unexpected failure opening audio decoder.");
        return REWIND_MEDIA_ERR_INTERNAL;
    }
}

REWIND_MEDIA_API int32_t rewind_audio_decoder_seek(
    RewindAudioDecoder* decoder,
    double position_seconds,
    char* error_buf,
    int32_t error_buf_size) {
    if (!decoder || !std::isfinite(position_seconds)) {
        rewind_media::writeError(error_buf, error_buf_size, "Invalid audio decoder seek arguments.");
        return REWIND_MEDIA_ERR_INVALID_ARG;
    }

    const double targetSeconds = (std::max)(0.0, position_seconds);
    try {
        for (InputSource& input : decoder->inputs) {
            input.eof = false;
            // Seeking by an audio stream avoids snapping back to a distant video keyframe.
            const double seekSeconds = (std::max)(0.0, targetSeconds - kSeekPrerollSeconds);
            const double absSeekSeconds = input.baseTimeSec + seekSeconds;
            int seekErr = AVERROR_UNKNOWN;
            if (input.primaryAudioStreamIndex >= 0 &&
                static_cast<unsigned int>(input.primaryAudioStreamIndex) < input.fmt->nb_streams) {
                AVStream* primaryStream = input.fmt->streams[input.primaryAudioStreamIndex];
                if (primaryStream && primaryStream->time_base.num > 0 && primaryStream->time_base.den > 0) {
                    const int64_t streamTs = static_cast<int64_t>(std::llround(absSeekSeconds / av_q2d(primaryStream->time_base)));
                    seekErr = av_seek_frame(input.fmt.get(), input.primaryAudioStreamIndex, streamTs, AVSEEK_FLAG_BACKWARD);
                }
            }
            if (seekErr < 0) {
                const int64_t globalTs = static_cast<int64_t>(std::llround(absSeekSeconds * static_cast<double>(AV_TIME_BASE)));
                seekErr = av_seek_frame(input.fmt.get(), -1, globalTs, AVSEEK_FLAG_BACKWARD);
            }
            if (seekErr < 0 && targetSeconds > 0.0) {
                rewind_media::writeAvError(error_buf, error_buf_size, "av_seek_frame failed", seekErr);
                return mapAvError(seekErr);
            }
        }

        for (int s = 0; s < REWIND_AUDIO_SLOT_COUNT; ++s) {
            if (decoder->slots[s].active) {
                decoder->slots[s].resetForSeek(targetSeconds);
            }
        }
        return REWIND_MEDIA_OK;
    } catch (...) {
        rewind_media::writeError(error_buf, error_buf_size, "Unexpected failure seeking audio decoder.");
        return REWIND_MEDIA_ERR_INTERNAL;
    }
}

REWIND_MEDIA_API int32_t rewind_audio_decoder_read_frames(
    RewindAudioDecoder* decoder,
    float* out_interleaved_6ch,
    int32_t max_frames,
    int32_t* out_frames,
    char* error_buf,
    int32_t error_buf_size) {
    if (out_frames) *out_frames = 0;
    if (!decoder || !out_interleaved_6ch || !out_frames || max_frames < 0) {
        rewind_media::writeError(error_buf, error_buf_size, "Invalid audio decoder read arguments.");
        return REWIND_MEDIA_ERR_INVALID_ARG;
    }
    if (max_frames == 0) {
        return REWIND_MEDIA_OK;
    }

    const size_t targetFrames = static_cast<size_t>(max_frames);
    try {
        while (true) {
            for (int s = 0; s < REWIND_AUDIO_SLOT_COUNT; ++s) {
                SlotState& slot = decoder->slots[s];
                if (!slot.active || slot.slotEof || slot.fifoFrameCount() >= targetFrames) continue;
                const InputSource& input = decoder->inputs[static_cast<size_t>(slot.inputIndex)];
                const int32_t status = decodeSlotUpTo(slot, input, targetFrames, decoder->scratchFrame.get(), error_buf, error_buf_size);
                if (status != REWIND_MEDIA_OK) return status;
            }

            bool allSatisfied = true;
            for (int s = 0; s < REWIND_AUDIO_SLOT_COUNT; ++s) {
                const SlotState& slot = decoder->slots[s];
                if (slot.active && !slot.slotEof && slot.fifoFrameCount() < targetFrames) {
                    allSatisfied = false;
                    break;
                }
            }
            if (allSatisfied) break;

            bool progressed = false;
            for (InputSource& input : decoder->inputs) {
                bool needsPacket = false;
                bool peerQueueFull = false;
                for (int slotIndex : input.slotIndices) {
                    const SlotState& slot = decoder->slots[slotIndex];
                    if (slot.packetQueue.size() >= kMaxQueuedPacketsPerSlot) {
                        peerQueueFull = true;
                    }
                    if (slot.active && !slot.slotEof && slot.fifoFrameCount() < targetFrames && slot.packetQueue.empty()) {
                        needsPacket = true;
                    }
                }
                if (!needsPacket) continue;

                if (input.eof) {
                    continue;
                }

                if (peerQueueFull) {
                    // Prevent unbounded lookahead memory when one track ends long before a peer in the same container.
                    for (int slotIndex : input.slotIndices) {
                        SlotState& slot = decoder->slots[slotIndex];
                        if (slot.active && !slot.slotEof && slot.fifoFrameCount() < targetFrames && slot.packetQueue.empty()) {
                            const size_t padFrames = targetFrames - slot.fifoFrameCount();
                            slot.appendSilence(padFrames);
                            slot.targetSeconds = slot.seekOriginSec + (static_cast<double>(slot.emittedOrBufferedFrames) / static_cast<double>(kOutputRate));
                            slot.seekingToTarget = true;
                            slot.seenFirstFrameAfterSeek = false;
                            progressed = true;
                        }
                    }
                    continue;
                }

                const int32_t demuxStatus = demuxOnePacket(input, decoder->slots, decoder->scratchPacket.get(), error_buf, error_buf_size);
                if (demuxStatus != REWIND_MEDIA_OK && demuxStatus != REWIND_MEDIA_EOF) {
                    return demuxStatus;
                }
                progressed = true;
            }

            if (!progressed) break;
        }

        bool anyOutputRemaining = false;
        size_t emitFrames = targetFrames;
        for (int s = 0; s < REWIND_AUDIO_SLOT_COUNT; ++s) {
            const SlotState& slot = decoder->slots[s];
            if (!slot.active) continue;
            const size_t available = slot.fifoFrameCount();
            if (!slot.slotEof || available > 0) {
                anyOutputRemaining = true;
                emitFrames = (std::min)(emitFrames, available);
            }
        }

        if (!anyOutputRemaining || emitFrames == 0) {
            *out_frames = 0;
            return REWIND_MEDIA_EOF;
        }

        for (size_t i = 0; i < emitFrames; ++i) {
            float* outFrame = out_interleaved_6ch + (i * REWIND_AUDIO_OUTPUT_CHANNELS);
            for (int s = 0; s < REWIND_AUDIO_SLOT_COUNT; ++s) {
                const SlotState& slot = decoder->slots[s];
                if (slot.active && slot.fifoFrameCount() >= emitFrames) {
                    const size_t srcIndex = (slot.fifoReadFrame + i) * static_cast<size_t>(kOutputChannelsPerSlot);
                    outFrame[s * 2] = slot.fifo[srcIndex];
                    outFrame[s * 2 + 1] = slot.fifo[srcIndex + 1];
                } else {
                    outFrame[s * 2] = 0.0f;
                    outFrame[s * 2 + 1] = 0.0f;
                }
            }
        }

        for (int s = 0; s < REWIND_AUDIO_SLOT_COUNT; ++s) {
            SlotState& slot = decoder->slots[s];
            if (slot.active && slot.fifoFrameCount() >= emitFrames) {
                slot.fifoReadFrame += emitFrames;
                slot.compactFifo();
            }
        }

        *out_frames = static_cast<int32_t>(emitFrames);
        return REWIND_MEDIA_OK;
    } catch (...) {
        rewind_media::writeError(error_buf, error_buf_size, "Unexpected failure reading audio frames.");
        return REWIND_MEDIA_ERR_INTERNAL;
    }
}

REWIND_MEDIA_API void rewind_audio_decoder_close(RewindAudioDecoder* decoder) {
    delete decoder;
}

} // extern "C"
