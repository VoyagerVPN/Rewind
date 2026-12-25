#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <shellapi.h>
#include <d3d11.h>
#include <d3d10.h>
#include <dxgi1_2.h>
#include <wrl/client.h>
#include "nvEncodeAPI.h"
#include <cstdio>
#include <cstdlib>
#include <cwchar>
#include <cerrno>
#include <climits>
#include <vector>
#include <deque>
#include <thread>
#include <mutex>
#include <condition_variable>
#include <algorithm>
#include <stdexcept>
#include <string>
#include <atomic>
#include <chrono>
#include <memory>
#include <avrt.h>
#include <psapi.h>

using Microsoft::WRL::ComPtr;
static void dx(HRESULT hr) { if (FAILED(hr)) throw std::runtime_error("DirectX HRESULT=" + std::to_string((unsigned long)hr)); }
static void nv(NVENCSTATUS status) { if (status != NV_ENC_SUCCESS) throw std::runtime_error("NVENC status=" + std::to_string(status)); }
static long long tick() { LARGE_INTEGER t; QueryPerformanceCounter(&t); return t.QuadPart; }

#include "NvEncoder.h"
#include "TransportStream.h"
#include "GpuTransform.h"
#include "RenderCheck.h"
#include "GpuVideoConvert.h"
#include "DesktopCanvas.h"
#include "WindowsCanvas.h"
#include "OverlayCompatibility.h"

static bool parseIntArg(const wchar_t* text, int& out) {
    if (!text || !*text) return false;
    errno = 0;
    wchar_t* end = nullptr;
    long value = std::wcstol(text, &end, 10);
    if (errno != 0 || end == text || *end != L'\0' || value < INT_MIN || value > INT_MAX) return false;
    out = (int)value;
    return true;
}

static bool parseDwordArg(const wchar_t* text, DWORD& out) {
    if (!text || !*text || *text == L'-') return false;
    errno = 0;
    wchar_t* end = nullptr;
    unsigned long value = std::wcstoul(text, &end, 10);
    if (errno != 0 || end == text || *end != L'\0') return false;
    out = (DWORD)value;
    return true;
}

static bool parseInt64Arg(const wchar_t* text, long long& out) {
    if (!text || !*text) return false;
    errno = 0;
    wchar_t* end = nullptr;
    long long value = std::wcstoll(text, &end, 10);
    if (errno != 0 || end == text || *end != L'\0') return false;
    out = value;
    return true;
}

int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR, int) {
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
    (void)SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    int argc = 0;
    LPWSTR* args = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (!args) return 2;
    if (argc == 2 && std::wstring(args[1]) == L"--render-check") {
        LocalFree(args);
        return renderCheck();
    }
    if (argc == 2 && std::wstring(args[1]) == L"--nv12-check") {
        LocalFree(args);
        try { return videoConvertCheck(); }
        catch (const std::exception& error) { std::fprintf(stderr, "%s\n", error.what()); return 1; }
    }
    if (argc == 3 && std::wstring(args[1]) == L"--query-codecs") {
        int adapterIndex = -1;
        const bool ok = parseIntArg(args[2], adapterIndex);
        LocalFree(args);
        if (!ok || adapterIndex < 0) {
            std::fprintf(stderr, "capture-error: Invalid adapter index\n");
            return 2;
        }
        try {
            ComPtr<IDXGIFactory1> factory;
            dx(CreateDXGIFactory1(IID_PPV_ARGS(&factory)));
            ComPtr<IDXGIAdapter1> adapter;
            dx(factory->EnumAdapters1((UINT)adapterIndex, &adapter));
            ComPtr<ID3D11Device> device;
            ComPtr<ID3D11DeviceContext> context;
            dx(D3D11CreateDevice(adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0, D3D11_SDK_VERSION, &device, nullptr, &context));
            const auto codecs = Encoder::queryCodecs(device.Get());
            std::fprintf(stdout, "{\"adapterIndex\":%d,\"codecs\":[", adapterIndex);
            for (size_t i = 0; i < codecs.size(); i++) {
                const auto& c = codecs[i];
                if (i > 0) std::fputc(',', stdout);
                std::fprintf(stdout,
                    "{\"codec\":\"%s\",\"supported\":%s,\"minWidth\":%u,\"minHeight\":%u,\"maxWidth\":%u,\"maxHeight\":%u}",
                    videoCodecName(c.codec), c.supported ? "true" : "false", c.minWidth, c.minHeight, c.maxWidth, c.maxHeight);
            }
            std::fprintf(stdout, "]}\n");
            std::fflush(stdout);
            return 0;
        } catch (const std::exception& error) {
            std::fprintf(stderr, "capture-error: %s\n", error.what());
            return 1;
        }
    }
    if (argc != 8 && argc != 9) {
        LocalFree(args);
        return 2;
    }

    int adapterIndex = -1, outputIndex = -1, fps = 0, width = 0, height = 0;
    DWORD parentId = 0;
    long long epoch = 0;
    VideoCodec codec = VideoCodec::H264;
    const bool parsed = parseIntArg(args[1], adapterIndex) && parseIntArg(args[2], outputIndex) &&
        parseIntArg(args[3], fps) && parseIntArg(args[4], width) && parseIntArg(args[5], height) &&
        parseDwordArg(args[6], parentId) && parseInt64Arg(args[7], epoch);
    const bool codecParsed = (argc == 8) || parseVideoCodec(args[8], codec);
    LocalFree(args);
    if (!parsed || adapterIndex < 0 || outputIndex < 0 || (fps != 30 && fps != 60 && fps != 120) ||
        width < 2 || height < 2 || (width % 2) != 0 || (height % 2) != 0 || epoch <= 0) {
        std::fprintf(stderr, "capture-error: Invalid capture arguments\n");
        return 2;
    }
    if (!codecParsed) {
        std::fprintf(stderr, "capture-error: Invalid video codec\n");
        return 2;
    }
    if (codec == VideoCodec::Av1) {
        std::fprintf(stderr, "capture-error: AV1 requires fMP4 transport and is not supported over legacy MPEG-TS\n");
        return 2;
    }
    if (codec == VideoCodec::H264 && (width > 4096 || height > 4096)) {
        std::fprintf(stderr, "capture-error: Capture resolution %dx%d exceeds H.264 maximum 4096x4096\n", width, height);
        return 2;
    }
    if (width > 8192 || height > 8192) {
        std::fprintf(stderr, "capture-error: Capture resolution %dx%d exceeds %s maximum 8192x8192\n", width, height, videoCodecDisplayName(codec));
        return 2;
    }

    HANDLE parent = nullptr;
    if (parentId != 0) {
        parent = OpenProcess(SYNCHRONIZE, FALSE, parentId);
        if (!parent && GetLastError() == ERROR_INVALID_PARAMETER) {
            return 0;
        }
    }
    HANDLE timer = nullptr;
    HANDLE input = GetStdHandle(STD_INPUT_HANDLE);
    HANDLE scheduling = nullptr;
    std::atomic<bool> stopping = false;
    std::atomic<bool> controlsDone = false;
    std::thread controls;

    auto stopControls = [&]() noexcept {
        stopping = true;
        if (controls.joinable()) {
            while (!controlsDone.load()) {
                CancelSynchronousIo(controls.native_handle());
                Sleep(5);
            }
            controls.join();
        }
    };

    auto cleanupResources = [&]() noexcept {
        stopControls();
        if (scheduling) { AvRevertMmThreadCharacteristics(scheduling); scheduling = nullptr; }
        if (timer) { CloseHandle(timer); timer = nullptr; }
        if (parent) { CloseHandle(parent); parent = nullptr; }
    };

    try {
        LARGE_INTEGER hz;
        QueryPerformanceFrequency(&hz);
        double frequency = (double)hz.QuadPart;
        winrt::init_apartment(winrt::apartment_type::multi_threaded);

        if (input != nullptr && input != INVALID_HANDLE_VALUE) {
            controls = std::thread([&] {
                (void)SetThreadDescription(GetCurrentThread(), L"Rewind capture controls");
                char byte = 0;
                DWORD count = 0;
                while (!stopping.load()) {
                    if (!ReadFile(input, &byte, 1, &count, nullptr) || count == 0) break;
                    if (byte == 'q') break;
                }
                stopping = true;
                controlsDone = true;
            });
        } else {
            controlsDone = true;
        }

        ComPtr<IDXGIFactory1> factory;
        dx(CreateDXGIFactory1(IID_PPV_ARGS(&factory)));
        ComPtr<IDXGIAdapter1> adapter;
        dx(factory->EnumAdapters1((UINT)adapterIndex, &adapter));
        ComPtr<ID3D11Device> device;
        ComPtr<ID3D11DeviceContext> context;
        bool nv12 = GetEnvironmentVariableW(L"REWIND_CAPTURE_ARGB", nullptr, 0) == 0;
        dx(D3D11CreateDevice(adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0, D3D11_SDK_VERSION, &device, nullptr, &context));
        ComPtr<ID3D10Multithread> threaded;
        dx(context.As(&threaded));
        threaded->SetMultithreadProtected(TRUE);
        ComPtr<IDXGIOutput> output;
        dx(adapter->EnumOutputs((UINT)outputIndex, &output));

        std::atomic<bool> publishing = false;
        TransportStream transport(codec == VideoCodec::Hevc ? TransportStream::streamTypeHevc : TransportStream::streamTypeH264);
        Encoder encoder(device.Get(), (UINT)width, (UINT)height, fps, frequency,
            [&](const unsigned char* bytes, size_t size, uint64_t pts, bool key, const std::atomic<bool>& cancelled) {
                if (publishing) transport.frame(bytes, size, pts, key, &cancelled);
            }, nv12, epoch, {}, codec);
        CaptureCanvas canvas(device.Get(), context.Get(), output.Get(), (UINT)width, (UINT)height, frequency, stopping, nv12, fps);
        timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
        if (!timer) throw std::runtime_error("Capture timer failed");
        (void)SetThreadDescription(GetCurrentThread(), L"Rewind CFR encoder clock");
        DWORD taskIndex = 0;
        scheduling = AvSetMmThreadCharacteristicsW(L"Capture", &taskIndex);
        auto clock100ns = [&] { return (std::max)(0LL, (long long)(tick() * 10000000.0 / frequency) - epoch); };

        bool initial = canvas.waitForImage();
        // Вспомогательное окно совместимости создаётся после ожидания первого кадра, чтобы сразу обслуживать очередь сообщений.
        OverlayCompatibility overlay(device.Get(), factory.Get(), GetModuleHandleW(L"nvspcap64.dll") != nullptr);
        if (initial) {
            // Первый GPU/IDR прогрев заканчивается до начала публичной CFR-шкалы.
            encoder.submitPrepared(context.Get(), 0, fps, 0, true, [&](ID3D11Texture2D* destination) {
                canvas.copyTo(destination, true);
            });
            encoder.waitIdle();
            publishing = true;
        }

        const uint64_t startClock = (uint64_t)clock100ns();
        uint64_t frameIndex = (std::max)(1ULL, (startClock * (uint64_t)fps + 9999999ULL) / 10000000ULL);
        uint64_t frames = 0, lateFrames = 0, duplicatedFrames = 0, lastEncodedSequence = 0;
        bool hasEncodedSequence = false;
        long long lastLog = tick();
        double maxLagMs = 0.0;

        if (initial) {
            std::fprintf(stderr, "{\"capture\":\"started\",\"seconds\":%.9f,\"firstFrame\":%llu,\"fps\":%d,\"codec\":\"%s\",\"mmcss\":%s}\n",
                (frameIndex * 10000000ULL / (uint64_t)fps) / 10000000.0, (unsigned long long)frameIndex, fps, videoCodecName(codec), scheduling ? "true" : "false");
        }

        while (!stopping && (!parent || WaitForSingleObject(parent, 0) != WAIT_OBJECT_0)) {
            if (!overlay.pump()) { stopping = true; break; }
            HRESULT removed = device->GetDeviceRemovedReason();
            if (FAILED(removed)) throw std::runtime_error("Direct3D device removed: HRESULT=" + std::to_string((unsigned long)removed));

            uint64_t timestamp = frameIndex * 10000000ULL / (uint64_t)fps;
            long long remaining = (long long)timestamp - clock100ns();
            if (remaining > 0) {
                LARGE_INTEGER due;
                due.QuadPart = -remaining;
                dx(SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE) ? S_OK : HRESULT_FROM_WIN32(GetLastError()));
                if (overlay.active()) {
                    for (;;) {
                        DWORD waitResult = MsgWaitForMultipleObjectsEx(1, &timer, INFINITE, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
                        if (waitResult == WAIT_OBJECT_0) break;
                        if (waitResult == WAIT_OBJECT_0 + 1) {
                            if (!overlay.pump()) { stopping = true; break; }
                            if (stopping) break;
                            if (!overlay.active()) {
                                DWORD timerResult = WaitForSingleObject(timer, INFINITE);
                                if (timerResult != WAIT_OBJECT_0) dx(HRESULT_FROM_WIN32(GetLastError()));
                                break;
                            }
                            continue;
                        }
                        dx(HRESULT_FROM_WIN32(GetLastError()));
                    }
                } else {
                    DWORD waitResult = WaitForSingleObject(timer, INFINITE);
                    if (waitResult != WAIT_OBJECT_0) dx(HRESULT_FROM_WIN32(GetLastError()));
                }
            }
            if (stopping) break;

            long long elapsed = clock100ns();
            uint64_t dueFrame = (uint64_t)elapsed * (uint64_t)fps / 10000000ULL;
            bool late = dueFrame > frameIndex;
            if (late) lateFrames++;
            double lagMs = (std::max)(0.0, (elapsed - (long long)timestamp) / 10000.0);
            maxLagMs = (std::max)(maxLagMs, lagMs);
            if (lagMs > 2000.0) throw std::runtime_error("Capture encoder cannot keep up with the bounded CFR clock");

            // Просроченные позиции получают последнее уже отрисованное изображение; свежий кадр не переносится в прошлое.
            encoder.submitPrepared(context.Get(), frameIndex, fps, timestamp, frames == 0 || frameIndex % ((uint64_t)fps * 2ULL) == 0,
                [&](ID3D11Texture2D* destination) {
                    long long preparedAt = clock100ns();
                    bool preparedLate = (uint64_t)preparedAt * (uint64_t)fps / 10000000ULL > frameIndex;
                    if (preparedLate && !late) { lateFrames++; late = true; }
                    lagMs = (std::max)(lagMs, (std::max)(0.0, (preparedAt - (long long)timestamp) / 10000.0));
                    maxLagMs = (std::max)(maxLagMs, lagMs);
                    ImageStamp stamp = canvas.copyTo(destination, !preparedLate);
                    if (hasEncodedSequence && stamp.sequence == lastEncodedSequence) duplicatedFrames++;
                    lastEncodedSequence = stamp.sequence;
                    hasEncodedSequence = true;
                    return stamp;
                });
            frames++;
            frameIndex++;
            long long now = tick();
            if (now - lastLog >= hz.QuadPart) {
                auto source = canvas.snapshot();
                auto timing = encoder.timings();
                std::fprintf(stderr,
                    "{\"capture\":\"progress\",\"frames\":%llu,\"fresh\":%llu,\"skipped\":%llu,\"lateFrames\":%llu,\"acquired\":%llu,\"accumulated\":%llu,\"transforms\":%llu,\"seconds\":%.6f,\"lastPtsSeconds\":%.9f,\"lagMs\":%.3f,\"maxLagMs\":%.3f,\"sourceAgeMs\":%.3f,\"acquireP95Us\":%.3f,\"queueP95Us\":%.3f,\"submitP95Us\":%.3f,\"outputP95Us\":%.3f,\"prepareP95Us\":%.3f,\"flushP95Us\":%.3f,\"mapP95Us\":%.3f,\"encodeP95Us\":%.3f,\"pending\":%zu}\n",
                    (unsigned long long)frames, (unsigned long long)source.fresh, (unsigned long long)duplicatedFrames,
                    (unsigned long long)lateFrames, (unsigned long long)source.acquired, (unsigned long long)source.accumulated,
                    (unsigned long long)source.transforms,
                    clock100ns() / 10000000.0, timestamp / 10000000.0, lagMs, maxLagMs,
                    source.imageAgeMs, source.acquireP95Us, timing.queueP95Us, timing.submitP95Us, timing.outputP95Us,
                    timing.prepareP95Us, timing.flushP95Us, timing.mapP95Us, timing.encodeP95Us, timing.pending);
                encoder.logOutputStages();
                encoder.logImageTimings();
                // Commit и общий working set различаются; резидентность может снижать сама Windows.
                PROCESS_MEMORY_COUNTERS_EX memory = {};
                memory.cb = sizeof(memory);
                DWORD handles = 0;
                if (K32GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&memory), sizeof(memory)) &&
                    GetProcessHandleCount(GetCurrentProcess(), &handles)) {
                    std::fprintf(stderr, "{\"captureMemory\":true,\"privateCommitBytes\":%zu,\"workingSetBytes\":%zu,\"handles\":%lu}\n",
                        memory.PrivateUsage, memory.WorkingSetSize, (unsigned long)handles);
                }
                lastLog = now;
            }
        }
        canvas.stop();
        encoder.finish();
        cleanupResources();
        return 0;
    } catch (const winrt::hresult_error& error) {
        std::string message;
        try { message = winrt::to_string(error.message()); } catch (...) {}
        std::fprintf(stderr, "capture-error: WinRT HRESULT=0x%08lx %s\n",
            (unsigned long)(HRESULT)error.code().value, message.c_str());
        cleanupResources();
        return 1;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "capture-error: %s\n", error.what());
        cleanupResources();
        return 1;
    } catch (...) {
        std::fprintf(stderr, "capture-error: Unknown native capture exception\n");
        cleanupResources();
        return 1;
    }
}
