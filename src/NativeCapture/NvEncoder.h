#pragma once
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <deque>
#include <exception>
#include <functional>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>
#include "FrameTiming.h"
#include "PacketQueue.h"

enum class VideoCodec { H264, Hevc, Av1 };

struct CodecCapability {
    VideoCodec codec = VideoCodec::H264;
    bool supported = false;
    UINT minWidth = 0;
    UINT minHeight = 0;
    UINT maxWidth = 0;
    UINT maxHeight = 0;
};

inline const char* videoCodecName(VideoCodec codec) noexcept {
    switch (codec) {
        case VideoCodec::H264: return "h264";
        case VideoCodec::Hevc: return "hevc";
        case VideoCodec::Av1: return "av1";
    }
    return "h264";
}

inline const char* videoCodecDisplayName(VideoCodec codec) noexcept {
    switch (codec) {
        case VideoCodec::H264: return "H.264";
        case VideoCodec::Hevc: return "HEVC";
        case VideoCodec::Av1: return "AV1";
    }
    return "H.264";
}

inline GUID videoCodecGuid(VideoCodec codec) noexcept {
    switch (codec) {
        case VideoCodec::H264: return NV_ENC_CODEC_H264_GUID;
        case VideoCodec::Hevc: return NV_ENC_CODEC_HEVC_GUID;
        case VideoCodec::Av1: return NV_ENC_CODEC_AV1_GUID;
    }
    return NV_ENC_CODEC_H264_GUID;
}

inline UINT videoCodecMaxDimensionCap(VideoCodec codec) noexcept {
    return codec == VideoCodec::H264 ? 4096U : 8192U;
}

inline bool parseVideoCodec(const wchar_t* text, VideoCodec& out) noexcept {
    if (!text || !*text) return false;
    std::string lower;
    for (const wchar_t* p = text; *p; ++p) {
        wchar_t ch = *p;
        if (ch < 0 || ch > 127) return false;
        if (ch >= L'A' && ch <= L'Z') ch = (wchar_t)(ch - L'A' + L'a');
        lower.push_back((char)ch);
        if (lower.size() > 8) return false;
    }
    if (lower == "h264") { out = VideoCodec::H264; return true; }
    if (lower == "hevc") { out = VideoCodec::Hevc; return true; }
    if (lower == "av1") { out = VideoCodec::Av1; return true; }
    return false;
}

// Общий проверенный NVENC-тракт. Полноразмерные изображения остаются в видеопамяти.
class Encoder {
    struct MetricRing {
        static constexpr size_t capacity = 512;
        std::array<double, capacity> values{};
        size_t cursor = 0;
        size_t count = 0;

        void push(double value) noexcept {
            values[cursor] = value;
            cursor = (cursor + 1) % capacity;
            if (count < capacity) count++;
        }

        double percentile95() {
            if (!count) return 0.0;
            size_t index = (count - 1) * 95 / 100;
            std::nth_element(values.begin(), values.begin() + index, values.begin() + count);
            return values[index];
        }
    };

    struct Slot {
        ComPtr<ID3D11Texture2D> texture;
        NV_ENC_REGISTERED_PTR registered = nullptr;
        NV_ENC_INPUT_PTR mapped = nullptr;
        NV_ENC_OUTPUT_PTR output = nullptr;
        HANDLE event = nullptr;
        bool eventRegistered = false;
        ImageStamp stamp;
        int64_t submitted100ns = 0;
        bool bitstreamLocked = false;
    };

    ComPtr<ID3D11Device> device;
    std::mutex metricsMutex;
    MetricRing submitUs, outputUs, queueWaitUs;
    MetricRing prepareUs, flushUs, mapUs, encodeUs;
    MetricRing completionUs, bitstreamUs, transportUs, unmapUs;

    HMODULE library = nullptr;
    NV_ENCODE_API_FUNCTION_LIST api = {};
    void* encoder = nullptr;
    // Асинхронному NVENC без B-кадров и lookahead достаточно кольца из 8 слотов.
    // Выходные буферы также занимают RAM, даже когда транспортная очередь пуста.
    static constexpr size_t slotCount = 8;
    Slot slots[slotCount];
    std::mutex mutex;
    std::condition_variable changed;
    std::deque<size_t> free, ready;
    size_t unpublished = 0;
    std::exception_ptr failure;
    bool done = false;
    bool aborted = false;
    HANDLE abortEvent = nullptr;
    HANDLE output = GetStdHandle(STD_OUTPUT_HANDLE);
    UINT width, height;
    VideoCodec codec = VideoCodec::H264;
    bool nv12 = false;
    double frequency;
    std::function<void(const unsigned char*, size_t, uint64_t, bool, const std::atomic<bool>&)> sink;
    int64_t epoch100ns = 0;
    ImageTimingWindow imageWindow;
    std::function<void(ImageTiming)> imageObserver;
    // Потоковые владельцы объявляются последними, чтобы завершаться до освобождения общего состояния.
    std::unique_ptr<PacketQueue> packetQueue;
    std::thread writer;

    void sample(MetricRing& ring, double value) {
        std::lock_guard<std::mutex> lock(metricsMutex);
        ring.push(value);
    }

    bool deviceRemoved() const noexcept {
        return device && FAILED(device->GetDeviceRemovedReason());
    }

    void checkDevice() const {
        if (device) {
            HRESULT removed = device->GetDeviceRemovedReason();
            if (FAILED(removed)) dx(removed);
        }
    }

    bool waitEventOrAbort(HANDLE event, DWORD timeoutMs) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
        HANDLE handles[2] = { event, abortEvent };
        for (;;) {
            const auto now = std::chrono::steady_clock::now();
            if (now >= deadline) return false;
            const auto remainingMs = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
            const DWORD slice = (DWORD)(std::min)(remainingMs > 0 ? remainingMs : 1LL, 250LL);
            DWORD result = WaitForMultipleObjects(2, handles, FALSE, slice);
            if (result == WAIT_OBJECT_0) return true;
            if (result == WAIT_OBJECT_0 + 1) return false;
            if (result != WAIT_TIMEOUT) dx(HRESULT_FROM_WIN32(GetLastError()));
            checkDevice();
        }
    }

    void cleanup() noexcept {
        {
            std::lock_guard<std::mutex> lock(mutex);
            done = true;
            aborted = true;
        }
        if (abortEvent) SetEvent(abortEvent);
        try { changed.notify_all(); } catch (...) {}
        if (writer.joinable()) {
            if (packetQueue) {
                try { packetQueue->abort(std::make_exception_ptr(std::runtime_error("Encoder stopped before drain"))); } catch (...) {}
            }
            writer.join();
        }
        if (packetQueue) {
            try { packetQueue->finish(); } catch (...) {}
            packetQueue.reset();
        }
        if (encoder) {
            for (auto& slot : slots) {
                if (slot.bitstreamLocked && api.nvEncUnlockBitstream) {
                    api.nvEncUnlockBitstream(encoder, slot.output);
                    slot.bitstreamLocked = false;
                }
                if (slot.mapped && api.nvEncUnmapInputResource) {
                    api.nvEncUnmapInputResource(encoder, slot.mapped);
                    slot.mapped = nullptr;
                }
                if (slot.registered && api.nvEncUnregisterResource) {
                    api.nvEncUnregisterResource(encoder, slot.registered);
                    slot.registered = nullptr;
                }
                if (slot.output && api.nvEncDestroyBitstreamBuffer) {
                    api.nvEncDestroyBitstreamBuffer(encoder, slot.output);
                    slot.output = nullptr;
                }
                if (slot.event) {
                    if (slot.eventRegistered && api.nvEncUnregisterAsyncEvent) {
                        NV_ENC_EVENT_PARAMS e = {};
                        e.version = NV_ENC_EVENT_PARAMS_VER;
                        e.completionEvent = slot.event;
                        api.nvEncUnregisterAsyncEvent(encoder, &e);
                        slot.eventRegistered = false;
                    }
                    CloseHandle(slot.event);
                    slot.event = nullptr;
                }
            }
            if (api.nvEncDestroyEncoder) api.nvEncDestroyEncoder(encoder);
            encoder = nullptr;
        } else {
            for (auto& slot : slots) {
                if (slot.event) {
                    CloseHandle(slot.event);
                    slot.event = nullptr;
                }
            }
        }
        if (abortEvent) { CloseHandle(abortEvent); abortEvent = nullptr; }
        if (library) { FreeLibrary(library); library = nullptr; }
    }

    static bool hasEncodeGuid(const std::vector<GUID>& guids, const GUID& target) noexcept {
        for (const GUID& guid : guids) {
            if (std::memcmp(&guid, &target, sizeof(GUID)) == 0) return true;
        }
        return false;
    }

    static std::vector<GUID> listEncodeGuids(const NV_ENCODE_API_FUNCTION_LIST& fn, void* session) {
        uint32_t count = 0;
        nv(fn.nvEncGetEncodeGUIDCount(session, &count));
        if (count == 0) return {};
        std::vector<GUID> guids(count);
        uint32_t returned = 0;
        nv(fn.nvEncGetEncodeGUIDs(session, guids.data(), count, &returned));
        guids.resize(returned);
        return guids;
    }

    static int queryCodecCap(const NV_ENCODE_API_FUNCTION_LIST& fn, void* session, const GUID& guid, NV_ENC_CAPS cap) {
        NV_ENC_CAPS_PARAM param = {};
        param.version = NV_ENC_CAPS_PARAM_VER;
        param.capsToQuery = cap;
        int value = 0;
        nv(fn.nvEncGetEncodeCaps(session, guid, &param, &value));
        return value;
    }

public:
    static constexpr size_t packetByteLimit = 16 * 1024 * 1024;

    static std::vector<CodecCapability> queryCodecs(ID3D11Device* d) {
        if (!d) throw std::invalid_argument("Direct3D device is null");
        std::vector<CodecCapability> results = {
            { VideoCodec::H264, false, 0, 0, 0, 0 },
            { VideoCodec::Hevc, false, 0, 0, 0, 0 },
            { VideoCodec::Av1, false, 0, 0, 0, 0 },
        };
        struct SessionGuard {
            HMODULE module = nullptr;
            NV_ENCODE_API_FUNCTION_LIST fn = {};
            void* session = nullptr;
            ~SessionGuard() noexcept {
                if (session && fn.nvEncDestroyEncoder) fn.nvEncDestroyEncoder(session);
                if (module) FreeLibrary(module);
            }
        } guard;
        guard.module = LoadLibraryExW(L"nvEncodeAPI64.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!guard.module) return results;
        auto create = reinterpret_cast<NVENCSTATUS(NVENCAPI*)(NV_ENCODE_API_FUNCTION_LIST*)>(GetProcAddress(guard.module, "NvEncodeAPICreateInstance"));
        if (!create) return results;
        guard.fn.version = NV_ENCODE_API_FUNCTION_LIST_VER;
        if (create(&guard.fn) != NV_ENC_SUCCESS) return results;
        NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS open = {};
        open.version = NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS_VER;
        open.device = d;
        open.deviceType = NV_ENC_DEVICE_TYPE_DIRECTX;
        open.apiVersion = NVENCAPI_VERSION;
        const NVENCSTATUS openStatus = guard.fn.nvEncOpenEncodeSessionEx(&open, &guard.session);
        if (openStatus == NV_ENC_ERR_NO_ENCODE_DEVICE || openStatus == NV_ENC_ERR_UNSUPPORTED_DEVICE) return results;
        nv(openStatus);

        const std::vector<GUID> guids = listEncodeGuids(guard.fn, guard.session);
        for (CodecCapability& entry : results) {
            const GUID guid = videoCodecGuid(entry.codec);
            if (!hasEncodeGuid(guids, guid)) continue;
            entry.supported = true;
            const int minW = queryCodecCap(guard.fn, guard.session, guid, NV_ENC_CAPS_WIDTH_MIN);
            const int minH = queryCodecCap(guard.fn, guard.session, guid, NV_ENC_CAPS_HEIGHT_MIN);
            const int maxW = queryCodecCap(guard.fn, guard.session, guid, NV_ENC_CAPS_WIDTH_MAX);
            const int maxH = queryCodecCap(guard.fn, guard.session, guid, NV_ENC_CAPS_HEIGHT_MAX);
            const UINT capLimit = videoCodecMaxDimensionCap(entry.codec);
            entry.minWidth = minW > 0 ? (UINT)minW : 0U;
            entry.minHeight = minH > 0 ? (UINT)minH : 0U;
            entry.maxWidth = maxW > 0 ? (std::min)((UINT)maxW, capLimit) : capLimit;
            entry.maxHeight = maxH > 0 ? (std::min)((UINT)maxH, capLimit) : capLimit;
        }
        return results;
    }

    static uint32_t computeMaxBitRate(UINT w, UINT h, int fps) noexcept {
        // Верхний предел битрейта пропорционален разрешению и FPS (~0.225 бит/пиксель,
        // 40..120 Мбит/с: ~100 Мбит/с для 1440p120), чтобы шумные сцены не пробивали транспортный буфер 16 МБ.
        constexpr uint64_t minBitRate = 40'000'000ULL;
        constexpr uint64_t maxBitRate = 120'000'000ULL;
        const uint64_t pixelRate = static_cast<uint64_t>(w) * static_cast<uint64_t>(h) * static_cast<uint64_t>(fps > 0 ? fps : 60);
        const uint64_t scaled = (pixelRate * 9ULL) / 40ULL;
        return static_cast<uint32_t>(std::clamp(scaled, minBitRate, maxBitRate));
    }
    struct Timings {
        double queueP95Us, submitP95Us, outputP95Us, prepareP95Us, flushP95Us, mapP95Us, encodeP95Us;
        size_t pending;
    };

    ImageTimingWindow::Snapshot imageTimings() { return imageWindow.snapshot(); }

    void logImageTimings() {
        auto value = imageTimings();
        std::fprintf(stderr,
            "{\"selectedImageTiming\":true,\"count\":%llu,\"window\":%zu,\"compositorSamples\":%zu,\"lastPts100ns\":%llu,\"lastSequence\":%llu,\"lastSource100ns\":%lld,\"lastReceived100ns\":%lld,\"lastPrepared100ns\":%lld,\"lastSubmitted100ns\":%lld,\"lastOutput100ns\":%lld,\"compositorMinMs\":%.3f,\"compositorP95Ms\":%.3f,\"receivedP95Ms\":%.3f,\"preparedP95Ms\":%.3f,\"encodeP95Ms\":%.3f,\"outputLagP95Ms\":%.3f,\"negativeCompositorOffsets\":%llu}\n",
            (unsigned long long)value.count, value.stored, value.compositorSamples,
            (unsigned long long)value.last.pts, (unsigned long long)value.last.sequence,
            (long long)value.last.source100ns, (long long)value.last.received100ns,
            (long long)value.last.prepared100ns, (long long)value.last.submitted100ns, (long long)value.last.output100ns,
            value.compositorMinMs, value.compositorP95Ms, value.receivedP95Ms,
            value.preparedP95Ms, value.encodeP95Ms, value.lagP95Ms,
            (unsigned long long)value.negativeCompositorOffsets);
    }

    void logOutputStages() {
        MetricRing completionCopy, bitstreamCopy, transportCopy, unmapCopy;
        {
            std::lock_guard<std::mutex> lock(metricsMutex);
            completionCopy = completionUs;
            bitstreamCopy = bitstreamUs;
            transportCopy = transportUs;
            unmapCopy = unmapUs;
        }
        std::fprintf(stderr,
            "{\"encoderOutput\":true,\"completionP95Us\":%.3f,\"bitstreamP95Us\":%.3f,\"transportP95Us\":%.3f,\"unmapP95Us\":%.3f}\n",
            completionCopy.percentile95(), bitstreamCopy.percentile95(), transportCopy.percentile95(), unmapCopy.percentile95());
        if (packetQueue) {
            auto value = packetQueue->snapshot();
            std::fprintf(stderr,
                "{\"transportQueue\":true,\"bytes\":%zu,\"peakBytes\":%zu,\"pending\":%zu,\"accepted\":%llu,\"delivered\":%llu,\"failed\":%s,\"pooledBuffers\":%zu,\"pooledBytes\":%zu,\"poolReuses\":%llu}\n",
                value.bytes, value.peakBytes, value.pending,
                (unsigned long long)value.accepted, (unsigned long long)value.delivered, value.failed ? "true" : "false",
                value.pooledBuffers, value.pooledBytes, (unsigned long long)value.poolReuses);
        }
    }

    Timings timings() {
        MetricRing queueCopy, submitCopy, outputCopy, prepareCopy, flushCopy, mapCopy, encodeCopy;
        {
            std::lock_guard<std::mutex> lock(metricsMutex);
            queueCopy = queueWaitUs;
            submitCopy = submitUs;
            outputCopy = outputUs;
            prepareCopy = prepareUs;
            flushCopy = flushUs;
            mapCopy = mapUs;
            encodeCopy = encodeUs;
        }
        Timings value = {
            queueCopy.percentile95(), submitCopy.percentile95(), outputCopy.percentile95(),
            prepareCopy.percentile95(), flushCopy.percentile95(), mapCopy.percentile95(), encodeCopy.percentile95(),
            0
        };
        {
            std::lock_guard<std::mutex> lock(mutex);
            value.pending = slotCount - free.size();
        }
        return value;
    }

    Encoder(ID3D11Device* d, UINT w, UINT h, int fps, double hz,
        std::function<void(const unsigned char*, size_t, uint64_t, bool, const std::atomic<bool>&)> outputSink = {},
        bool useNv12 = false, int64_t epoch = 0, std::function<void(ImageTiming)> observer = {},
        VideoCodec videoCodec = VideoCodec::H264)
        : device(d), width(w), height(h), codec(videoCodec), nv12(useNv12), frequency(hz), sink(std::move(outputSink)), epoch100ns(epoch), imageObserver(std::move(observer)) {
        try {
            if (!device) throw std::invalid_argument("Direct3D device is null");
            abortEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
            if (!abortEvent) throw std::runtime_error("NVENC abort event failed");
            library = LoadLibraryExW(L"nvEncodeAPI64.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
            if (!library) throw std::runtime_error("NVENC runtime not found");
            auto create = reinterpret_cast<NVENCSTATUS(NVENCAPI*)(NV_ENCODE_API_FUNCTION_LIST*)>(GetProcAddress(library, "NvEncodeAPICreateInstance"));
            if (!create) throw std::runtime_error("NVENC entry point not found");
            api.version = NV_ENCODE_API_FUNCTION_LIST_VER;
            nv(create(&api));
            NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS open = {};
            open.version = NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS_VER;
            open.device = device.Get();
            open.deviceType = NV_ENC_DEVICE_TYPE_DIRECTX;
            open.apiVersion = NVENCAPI_VERSION;
            nv(api.nvEncOpenEncodeSessionEx(&open, &encoder));

            const GUID encodeGUID = videoCodecGuid(codec);
            const char* codecLabel = videoCodecDisplayName(codec);
            const std::vector<GUID> supportedGuids = listEncodeGuids(api, encoder);
            if (!hasEncodeGuid(supportedGuids, encodeGUID)) {
                throw std::runtime_error(std::string("NVENC ") + codecLabel + " encoding is not supported by this GPU");
            }

            const int maxWidth = queryCodecCap(api, encoder, encodeGUID, NV_ENC_CAPS_WIDTH_MAX);
            const int maxHeight = queryCodecCap(api, encoder, encodeGUID, NV_ENC_CAPS_HEIGHT_MAX);
            const int minWidth = queryCodecCap(api, encoder, encodeGUID, NV_ENC_CAPS_WIDTH_MIN);
            const int minHeight = queryCodecCap(api, encoder, encodeGUID, NV_ENC_CAPS_HEIGHT_MIN);
            const UINT capLimit = videoCodecMaxDimensionCap(codec);
            const UINT effectiveMaxWidth = maxWidth > 0 ? (std::min)((UINT)maxWidth, capLimit) : capLimit;
            const UINT effectiveMaxHeight = maxHeight > 0 ? (std::min)((UINT)maxHeight, capLimit) : capLimit;
            const UINT effectiveMinWidth = minWidth > 0 ? (UINT)minWidth : 0U;
            const UINT effectiveMinHeight = minHeight > 0 ? (UINT)minHeight : 0U;
            if (w > effectiveMaxWidth || h > effectiveMaxHeight || w < effectiveMinWidth || h < effectiveMinHeight) {
                throw std::runtime_error(
                    "Capture resolution " + std::to_string(w) + "x" + std::to_string(h) +
                    " is outside NVENC " + codecLabel + " limits (" +
                    std::to_string(effectiveMinWidth) + "x" + std::to_string(effectiveMinHeight) + ".." +
                    std::to_string(effectiveMaxWidth) + "x" + std::to_string(effectiveMaxHeight) + ")");
            }

            NV_ENC_PRESET_CONFIG preset = {};
            preset.version = NV_ENC_PRESET_CONFIG_VER;
            preset.presetCfg.version = NV_ENC_CONFIG_VER;
            nv(api.nvEncGetEncodePresetConfigEx(encoder, encodeGUID, NV_ENC_PRESET_P4_GUID, NV_ENC_TUNING_INFO_HIGH_QUALITY, &preset));
            NV_ENC_CONFIG config = preset.presetCfg;
            std::fprintf(stderr, "{\"presetMultipass\":%u,\"spatialAQ\":%u,\"temporalAQ\":%u,\"codec\":\"%s\"}\n",
                (unsigned)config.rcParams.multiPass, (unsigned)config.rcParams.enableAQ, (unsigned)config.rcParams.enableTemporalAQ,
                videoCodecName(codec));
            config.gopLength = (uint32_t)fps * 2U;
            config.frameIntervalP = 1;
            const uint32_t maxBitRate = computeMaxBitRate(w, h, fps);
            config.rcParams.rateControlMode = NV_ENC_PARAMS_RC_VBR;
            config.rcParams.averageBitRate = 0;
            config.rcParams.maxBitRate = maxBitRate;
            config.rcParams.targetQuality = (codec == VideoCodec::H264) ? 18 : 20;
            config.rcParams.enableLookahead = 0;

            if (codec == VideoCodec::H264) {
                config.profileGUID = NV_ENC_H264_PROFILE_HIGH_GUID;
                auto& h264 = config.encodeCodecConfig.h264Config;
                h264.idrPeriod = (uint32_t)fps * 2U;
                h264.repeatSPSPPS = 1;
                h264.outputAUD = 1;
                auto& vui = h264.h264VUIParameters;
                vui.videoSignalTypePresentFlag = 1;
                vui.videoFormat = NV_ENC_VUI_VIDEO_FORMAT_UNSPECIFIED;
                vui.videoFullRangeFlag = 0;
                vui.colourDescriptionPresentFlag = 1;
                vui.colourPrimaries = NV_ENC_VUI_COLOR_PRIMARIES_BT709;
                vui.transferCharacteristics = NV_ENC_VUI_TRANSFER_CHARACTERISTIC_SRGB;
                vui.colourMatrix = NV_ENC_VUI_MATRIX_COEFFS_SMPTE170M;
            } else if (codec == VideoCodec::Hevc) {
                config.profileGUID = NV_ENC_HEVC_PROFILE_MAIN_GUID;
                auto& hevc = config.encodeCodecConfig.hevcConfig;
                hevc.idrPeriod = (uint32_t)fps * 2U;
                hevc.repeatSPSPPS = 1;
                hevc.outputAUD = 1;
                hevc.chromaFormatIDC = 1;
                hevc.inputBitDepth = NV_ENC_BIT_DEPTH_8;
                hevc.outputBitDepth = NV_ENC_BIT_DEPTH_8;
                auto& vui = hevc.hevcVUIParameters;
                vui.videoSignalTypePresentFlag = 1;
                vui.videoFormat = NV_ENC_VUI_VIDEO_FORMAT_UNSPECIFIED;
                vui.videoFullRangeFlag = 0;
                vui.colourDescriptionPresentFlag = 1;
                vui.colourPrimaries = NV_ENC_VUI_COLOR_PRIMARIES_BT709;
                vui.transferCharacteristics = NV_ENC_VUI_TRANSFER_CHARACTERISTIC_SRGB;
                vui.colourMatrix = NV_ENC_VUI_MATRIX_COEFFS_SMPTE170M;
            } else {
                config.profileGUID = NV_ENC_AV1_PROFILE_MAIN_GUID;
                auto& av1 = config.encodeCodecConfig.av1Config;
                av1.idrPeriod = (uint32_t)fps * 2U;
                av1.repeatSeqHdr = 1;
                av1.chromaFormatIDC = 1;
                av1.inputBitDepth = NV_ENC_BIT_DEPTH_8;
                av1.outputBitDepth = NV_ENC_BIT_DEPTH_8;
                av1.colorRange = 0;
                av1.colorPrimaries = NV_ENC_VUI_COLOR_PRIMARIES_BT709;
                av1.transferCharacteristics = NV_ENC_VUI_TRANSFER_CHARACTERISTIC_SRGB;
                av1.matrixCoefficients = NV_ENC_VUI_MATRIX_COEFFS_SMPTE170M;
            }

            NV_ENC_INITIALIZE_PARAMS init = {};
            init.version = NV_ENC_INITIALIZE_PARAMS_VER;
            init.encodeGUID = encodeGUID;
            init.presetGUID = NV_ENC_PRESET_P4_GUID;
            init.encodeWidth = init.darWidth = w;
            init.encodeHeight = init.darHeight = h;
            init.frameRateNum = (uint32_t)fps;
            init.frameRateDen = 1;
            init.enableEncodeAsync = 1;
            init.enablePTD = 1;
            init.tuningInfo = NV_ENC_TUNING_INFO_HIGH_QUALITY;
            init.encodeConfig = &config;
            nv(api.nvEncInitializeEncoder(encoder, &init));
            std::fprintf(stderr, "encoder-initialized\n");

            for (size_t i = 0; i < slotCount; i++) {
                Slot& slot = slots[i];
                D3D11_TEXTURE2D_DESC desc = {};
                desc.Width = w;
                desc.Height = h;
                desc.MipLevels = desc.ArraySize = 1;
                desc.Format = nv12 ? DXGI_FORMAT_NV12 : DXGI_FORMAT_B8G8R8A8_UNORM;
                desc.SampleDesc.Count = 1;
                desc.Usage = D3D11_USAGE_DEFAULT;
                dx(device->CreateTexture2D(&desc, nullptr, &slot.texture));
                NV_ENC_REGISTER_RESOURCE resource = {};
                resource.version = NV_ENC_REGISTER_RESOURCE_VER;
                resource.resourceType = NV_ENC_INPUT_RESOURCE_TYPE_DIRECTX;
                resource.resourceToRegister = slot.texture.Get();
                resource.width = w;
                resource.height = h;
                resource.bufferFormat = nv12 ? NV_ENC_BUFFER_FORMAT_NV12 : NV_ENC_BUFFER_FORMAT_ARGB;
                resource.bufferUsage = NV_ENC_INPUT_IMAGE;
                nv(api.nvEncRegisterResource(encoder, &resource));
                slot.registered = resource.registeredResource;
                NV_ENC_CREATE_BITSTREAM_BUFFER stream = {};
                stream.version = NV_ENC_CREATE_BITSTREAM_BUFFER_VER;
                nv(api.nvEncCreateBitstreamBuffer(encoder, &stream));
                slot.output = stream.bitstreamBuffer;
                slot.event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
                if (!slot.event) throw std::runtime_error("CreateEvent failed");
                NV_ENC_EVENT_PARAMS event = {};
                event.version = NV_ENC_EVENT_PARAMS_VER;
                event.completionEvent = slot.event;
                nv(api.nvEncRegisterAsyncEvent(encoder, &event));
                slot.eventRegistered = true;
                free.push_back(i);
            }
            std::fprintf(stderr, "{\"encoderResources\":true,\"slots\":%zu,\"width\":%u,\"height\":%u,\"pixelFormat\":\"%s\",\"codec\":\"%s\",\"maxBitRate\":%u}\n",
                slotCount, w, h, nv12 ? "nv12" : "argb", videoCodecName(codec), (unsigned)maxBitRate);

            packetQueue = std::make_unique<PacketQueue>(packetByteLimit, 20000000, std::chrono::milliseconds(2000),
                [this](const Packet& packet, const std::atomic<bool>& cancelled) {
                    long long stage = tick();
                    if (cancelled) throw std::runtime_error("Transport cancelled");
                    if (sink) sink(packet.bytes.data(), packet.bytes.size(), packet.pts, packet.key, cancelled);
                    else {
                        size_t offset = 0;
                        while (offset < packet.bytes.size()) {
                            if (cancelled) throw std::runtime_error("Transport cancelled");
                            DWORD wrote = 0;
                            if (!WriteFile(output, packet.bytes.data() + offset, (DWORD)(packet.bytes.size() - offset), &wrote, nullptr) || !wrote)
                                throw std::runtime_error("Encoded output pipe failed");
                            offset += wrote;
                        }
                    }
                    sample(transportUs, (tick() - stage) * 1000000.0 / frequency);
                },
                [this](std::exception_ptr error) {
                    {
                        std::lock_guard<std::mutex> lock(mutex);
                        if (!failure) failure = error;
                        done = true;
                        aborted = true;
                    }
                    SetEvent(abortEvent);
                    changed.notify_all();
                });

            writer = std::thread([this] {
                (void)SetThreadDescription(GetCurrentThread(), L"Rewind NVENC output");
                try {
                    for (;;) {
                        size_t index = 0;
                        {
                            std::unique_lock<std::mutex> lock(mutex);
                            changed.wait(lock, [&] { return aborted || failure != nullptr || done || !ready.empty(); });
                            if (aborted || failure != nullptr) break;
                            if (ready.empty()) break;
                            index = ready.front();
                            ready.pop_front();
                        }
                        checkDevice();
                        Slot& slot = slots[index];
                        long long before = tick(), stage = before;
                        if (!waitEventOrAbort(slot.event, 10000)) {
                            if (WaitForSingleObject(abortEvent, 0) == WAIT_OBJECT_0) break;
                            throw std::runtime_error("NVENC completion timeout");
                        }
                        sample(completionUs, (tick() - stage) * 1000000.0 / frequency);
                        stage = tick();
                        NV_ENC_LOCK_BITSTREAM stream = {};
                        stream.version = NV_ENC_LOCK_BITSTREAM_VER;
                        stream.outputBitstream = slot.output;
                        stream.doNotWait = 0;
                        nv(api.nvEncLockBitstream(encoder, &stream));
                        slot.bitstreamLocked = true;
                        sample(bitstreamUs, (tick() - stage) * 1000000.0 / frequency);
                        stage = tick();
                        auto imageTiming = measureImageTiming(slot.stamp, stream.outputTimeStamp, epoch100ns, slot.submitted100ns, (int64_t)(tick() * 10000000.0 / frequency));
                        imageWindow.record(imageTiming);
                        if (imageObserver) imageObserver(imageTiming);
                        bool discard = false;
                        {
                            std::lock_guard<std::mutex> lock(mutex);
                            discard = aborted || failure != nullptr;
                        }
                        Packet packet;
                        std::exception_ptr packetFailure;
                        if (!discard) {
                            try {
                                if (!stream.bitstreamSizeInBytes || stream.bitstreamSizeInBytes > packetByteLimit)
                                    throw std::runtime_error("Encoded packet exceeds transport byte limit");
                                packet.bytes = packetQueue->acquireBuffer(stream.bitstreamSizeInBytes);
                                const auto* bitstream = static_cast<const unsigned char*>(stream.bitstreamBufferPtr);
                                packet.bytes.assign(bitstream, bitstream + stream.bitstreamSizeInBytes);
                                packet.pts = stream.outputTimeStamp;
                                packet.key = stream.pictureType == NV_ENC_PIC_TYPE_IDR;
                            } catch (...) {
                                packetFailure = std::current_exception();
                            }
                        }
                        stage = tick();
                        nv(api.nvEncUnlockBitstream(encoder, slot.output));
                        slot.bitstreamLocked = false;
                        nv(api.nvEncUnmapInputResource(encoder, slot.mapped));
                        slot.mapped = nullptr;
                        sample(unmapUs, (tick() - stage) * 1000000.0 / frequency);
                        sample(outputUs, (tick() - before) * 1000000.0 / frequency);
                        {
                            std::lock_guard<std::mutex> lock(mutex);
                            free.push_back(index);
                        }
                        changed.notify_all();
                        // Ресурс NVENC уже свободен; ожидание ёмкости транспорта не удерживает вход.
                        if (!discard) {
                            try {
                                if (packetFailure) std::rethrow_exception(packetFailure);
                                packetQueue->submit(std::move(packet));
                            } catch (...) {
                                auto error = std::current_exception();
                                {
                                    std::lock_guard<std::mutex> lock(mutex);
                                    if (!failure) failure = error;
                                    done = true;
                                    aborted = true;
                                }
                                SetEvent(abortEvent);
                                changed.notify_all();
                                packetQueue->abort(error);
                            }
                        }
                        {
                            std::lock_guard<std::mutex> lock(mutex);
                            unpublished--;
                        }
                        changed.notify_all();
                    }
                } catch (...) {
                    auto error = std::current_exception();
                    {
                        std::lock_guard<std::mutex> lock(mutex);
                        if (!failure) failure = error;
                        done = true;
                        aborted = true;
                    }
                    SetEvent(abortEvent);
                    changed.notify_all();
                    if (packetQueue) packetQueue->abort(error);
                }
            });
        } catch (...) {
            cleanup();
            throw;
        }
    }

    void submit(ID3D11DeviceContext* context, ID3D11Texture2D* image, int frame, int fps, uint64_t timestamp100ns = UINT64_MAX, bool forceKeyframe = false) {
        submitPrepared(context, (uint64_t)frame, fps, timestamp100ns, forceKeyframe, [&](ID3D11Texture2D* destination) {
            context->CopyResource(destination, image);
        });
    }

    template<class Prepare>
    void submitPrepared(ID3D11DeviceContext* context, uint64_t frame, int fps, uint64_t timestamp100ns, bool forceKeyframe, Prepare&& prepare) {
        long long before = tick();
        size_t index = 0;
        {
            std::unique_lock<std::mutex> lock(mutex);
            if (!changed.wait_for(lock, std::chrono::seconds(2), [&] { return failure != nullptr || aborted || !free.empty(); }))
                throw std::runtime_error("NVENC input capacity deadline exceeded");
            if (failure) std::rethrow_exception(failure);
            if (aborted) throw std::runtime_error("NVENC encoder stopped");
            index = free.front();
            free.pop_front();
        }
        sample(queueWaitUs, (tick() - before) * 1000000.0 / frequency);

        struct SubmitGuard {
            Encoder* self;
            size_t slotIndex;
            bool active = true;
            void dismiss() noexcept { active = false; }
            ~SubmitGuard() noexcept {
                if (!active) return;
                Slot& s = self->slots[slotIndex];
                if (s.mapped && self->encoder && self->api.nvEncUnmapInputResource) {
                    if (self->api.nvEncUnmapInputResource(self->encoder, s.mapped) == NV_ENC_SUCCESS)
                        s.mapped = nullptr;
                }
                {
                    std::lock_guard<std::mutex> lock(self->mutex);
                    self->free.push_back(slotIndex);
                }
                self->changed.notify_all();
            }
        } slotGuard{ this, index };

        // Ожидание свободного слота завершено до обращения к общему canvas.
        Slot& slot = slots[index];
        before = tick();
        long long stage = before;
        bool gpuDirty = true;
        if constexpr (std::is_convertible_v<std::invoke_result_t<Prepare, ID3D11Texture2D*>, ImageStamp>) {
            slot.stamp = prepare(slot.texture.Get());
            gpuDirty = slot.stamp.gpuDirty;
        } else {
            prepare(slot.texture.Get());
            slot.stamp = {};
        }
        sample(prepareUs, (tick() - stage) * 1000000.0 / frequency);

        stage = tick();
        if (gpuDirty) context->Flush();
        sample(flushUs, gpuDirty ? (tick() - stage) * 1000000.0 / frequency : 0.0);

        checkDevice();
        NV_ENC_MAP_INPUT_RESOURCE map = {};
        map.version = NV_ENC_MAP_INPUT_RESOURCE_VER;
        map.registeredResource = slot.registered;
        stage = tick();
        nv(api.nvEncMapInputResource(encoder, &map));
        slot.mapped = map.mappedResource;
        sample(mapUs, (tick() - stage) * 1000000.0 / frequency);

        NV_ENC_PIC_PARAMS pic = {};
        pic.version = NV_ENC_PIC_PARAMS_VER;
        pic.inputBuffer = slot.mapped;
        pic.bufferFmt = nv12 ? NV_ENC_BUFFER_FORMAT_NV12 : NV_ENC_BUFFER_FORMAT_ARGB;
        pic.inputWidth = width;
        pic.inputHeight = height;
        pic.outputBitstream = slot.output;
        pic.completionEvent = slot.event;
        pic.pictureStruct = NV_ENC_PIC_STRUCT_FRAME;
        pic.inputTimeStamp = timestamp100ns == UINT64_MAX ? frame * 10000000ULL / (uint64_t)fps : timestamp100ns;
        pic.inputDuration = (frame + 1) * 10000000ULL / (uint64_t)fps - frame * 10000000ULL / (uint64_t)fps;
        if (forceKeyframe) pic.encodePicFlags = NV_ENC_PIC_FLAG_FORCEIDR;

        stage = tick();
        slot.submitted100ns = (int64_t)(stage * 10000000.0 / frequency);
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (failure) std::rethrow_exception(failure);
            if (done || aborted) throw std::runtime_error("NVENC encoder stopped");
        }
        // Вызов драйвера NVENC выполняется без удержания Encoder::mutex.
        NVENCSTATUS status = api.nvEncEncodePicture(encoder, &pic);
        if (status == NV_ENC_ERR_NEED_MORE_INPUT)
            throw std::runtime_error("NVENC returned NV_ENC_ERR_NEED_MORE_INPUT in zero-reorder mode");
        nv(status);

        {
            std::lock_guard<std::mutex> lock(mutex);
            if (done || aborted) {
                if (failure) std::rethrow_exception(failure);
                throw std::runtime_error("NVENC writer stopped");
            }
            ready.push_back(index);
            unpublished++;
        }
        slotGuard.dismiss();
        changed.notify_all();
        sample(encodeUs, (tick() - stage) * 1000000.0 / frequency);
        sample(submitUs, (tick() - before) * 1000000.0 / frequency);
    }

    void finish() {
        std::exception_ptr existingFailure;
        {
            std::lock_guard<std::mutex> lock(mutex);
            existingFailure = failure;
        }
        if (!existingFailure && deviceRemoved()) {
            HRESULT removed = device->GetDeviceRemovedReason();
            existingFailure = std::make_exception_ptr(std::runtime_error("Direct3D device removed: HRESULT=" + std::to_string((unsigned long)removed)));
            std::lock_guard<std::mutex> lock(mutex);
            if (!failure) failure = existingFailure;
        }
        if (existingFailure) {
            {
                std::lock_guard<std::mutex> lock(mutex);
                done = true;
                aborted = true;
            }
            if (abortEvent) SetEvent(abortEvent);
            changed.notify_all();
            if (packetQueue) packetQueue->abort(existingFailure);
            if (writer.joinable()) writer.join();
            if (packetQueue) { try { packetQueue->finish(); } catch (...) {} }
            std::rethrow_exception(existingFailure);
        }

        if (!writer.joinable()) {
            if (packetQueue) packetQueue->finish();
            std::lock_guard<std::mutex> lock(mutex);
            if (failure) std::rethrow_exception(failure);
            return;
        }

        // Один транспортный срок проходит через оставшуюся публикацию, EOS и слив очереди.
        packetQueue->beginDrain();
        HANDLE completion = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (!completion) throw std::runtime_error("EOS event failed");
        NV_ENC_EVENT_PARAMS event = {};
        event.version = NV_ENC_EVENT_PARAMS_VER;
        event.completionEvent = completion;
        struct CompletionGuard {
            NV_ENCODE_API_FUNCTION_LIST* api;
            void* encoder;
            NV_ENC_EVENT_PARAMS* event;
            HANDLE handle;
            bool registered = false;
            ~CompletionGuard() noexcept {
                if (registered) api->nvEncUnregisterAsyncEvent(encoder, event);
                CloseHandle(handle);
            }
        } eosGuard{ &api, encoder, &event, completion };

        nv(api.nvEncRegisterAsyncEvent(encoder, &event));
        eosGuard.registered = true;
        NV_ENC_PIC_PARAMS eos = {};
        eos.version = NV_ENC_PIC_PARAMS_VER;
        eos.encodePicFlags = NV_ENC_PIC_FLAG_EOS;
        eos.completionEvent = completion;
        nv(api.nvEncEncodePicture(encoder, &eos));
        {
            std::lock_guard<std::mutex> lock(mutex);
            done = true;
        }
        changed.notify_all();
        writer.join();

        std::exception_ptr drainFailure;
        {
            std::lock_guard<std::mutex> lock(mutex);
            drainFailure = failure;
        }
        if (drainFailure) {
            if (packetQueue) { try { packetQueue->finish(); } catch (...) {} }
            std::rethrow_exception(drainFailure);
        }
        const bool eosSignaled = waitEventOrAbort(completion, 10000);
        {
            std::lock_guard<std::mutex> lock(mutex);
            drainFailure = failure;
        }
        if (drainFailure) {
            if (packetQueue) { try { packetQueue->finish(); } catch (...) {} }
            std::rethrow_exception(drainFailure);
        }
        if (!eosSignaled) {
            auto error = std::make_exception_ptr(std::runtime_error("EOS timeout"));
            packetQueue->abort(error);
            try { packetQueue->finish(); } catch (...) {}
            std::rethrow_exception(error);
        }
        // Успешный EOS включает доставку хвоста, а не только освобождение GPU-входов.
        packetQueue->finish();
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (failure) std::rethrow_exception(failure);
        }
    }

    void waitInputsIdle() {
        std::unique_lock<std::mutex> lock(mutex);
        if (!changed.wait_for(lock, std::chrono::seconds(10), [&] { return failure != nullptr || aborted || free.size() == slotCount; }))
            throw std::runtime_error("NVENC warmup timeout");
        if (failure) std::rethrow_exception(failure);
        if (aborted) throw std::runtime_error("NVENC encoder stopped");
    }

    void waitIdle() {
        {
            std::unique_lock<std::mutex> lock(mutex);
            // Между возвратом входа и публикацией пакета существует промежуток: пустой очереди недостаточно.
            if (!changed.wait_for(lock, std::chrono::seconds(10), [&] { return failure != nullptr || aborted || (free.size() == slotCount && unpublished == 0); }))
                throw std::runtime_error("NVENC output publication timeout");
            if (failure) std::rethrow_exception(failure);
            if (aborted) throw std::runtime_error("NVENC encoder stopped");
        }
        packetQueue->waitIdle();
    }

    ~Encoder() noexcept { cleanup(); }
};
