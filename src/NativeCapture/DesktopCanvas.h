#pragma once
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <exception>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>
#include "FrameTiming.h"

// DDA обновляет только последнее изображение. Очередь кодировщика не задерживает получение следующего кадра.
class DesktopCanvas {
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    ComPtr<IDXGIOutput> output;
    ComPtr<IDXGIOutput1> output1;
    ComPtr<IDXGIOutputDuplication> duplication;
    ComPtr<ID3D11Texture2D> captureTexture, latest;
    ComPtr<ID3D11ShaderResourceView> captureView, latestView;
    UINT captureWidth = 0, captureHeight = 0;
    DXGI_OUTPUT_DESC incomingDisplay = {}, display = {};
    DXGI_OUTDUPL_DESC incomingInfo = {}, info = {};
    GpuTransform transform;
    bool outputNv12 = false;
    std::atomic<bool>& stopping;
    std::mutex mutex;
    std::condition_variable ready;
    HANDLE updated = nullptr, freshTimer = nullptr, stopEvent = nullptr;
    std::exception_ptr failure;
    bool have = false;
    ID3D11Texture2D* rendered = nullptr;
    uint64_t desktopSequence = 0, pointerSequence = 0, renderedDesktop = 0, renderedPointer = 0;
    uint64_t renderedRevision = 0;
    std::vector<std::pair<ID3D11Texture2D*, uint64_t>> destinationRevisions;
    uint64_t acquiredFrames = 0, accumulatedFrames = 0, usedFrames = 0, renderedFrames = 0;
    long long lastPresent = 0, lastPointer = 0, received100ns = 0;
    ImageStamp renderedStamp;
    double frequency;
    int fps;
    std::array<double, 512> acquisitionUs{};
    size_t acquisitionCursor = 0, acquisitionCount = 0;
    // Поток объявляется последним, чтобы завершиться и уничтожиться до остальных полей.
    std::thread capture;

    static bool isSupportedCaptureFormat(DXGI_FORMAT format) noexcept {
        return format == DXGI_FORMAT_B8G8R8A8_UNORM || format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
    }

    void createCaptureTexture(UINT width, UINT height) {
        D3D11_TEXTURE2D_DESC desc = {};
        desc.Width = width;
        desc.Height = height;
        desc.MipLevels = desc.ArraySize = 1;
        desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        desc.SampleDesc.Count = 1;
        desc.Usage = D3D11_USAGE_DEFAULT;
        desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        ComPtr<ID3D11Texture2D> nextTexture;
        ComPtr<ID3D11ShaderResourceView> nextView;
        dx(device->CreateTexture2D(&desc, nullptr, &nextTexture));
        dx(device->CreateShaderResourceView(nextTexture.Get(), nullptr, &nextView));
        captureTexture = std::move(nextTexture);
        captureView = std::move(nextView);
        captureWidth = width;
        captureHeight = height;
    }

    void attach() {
        duplication.Reset();
        captureView.Reset();
        captureTexture.Reset();
        captureWidth = 0;
        captureHeight = 0;
        dx(output1->DuplicateOutput(device.Get(), &duplication));
        duplication->GetDesc(&incomingInfo);
        dx(output->GetDesc(&incomingDisplay));
        if (incomingInfo.ModeDesc.Width == 0 || incomingInfo.ModeDesc.Height == 0) {
            throw std::runtime_error("Desktop duplication returned empty mode dimensions");
        }
        if (incomingInfo.ModeDesc.Format != DXGI_FORMAT_UNKNOWN &&
            !isSupportedCaptureFormat(incomingInfo.ModeDesc.Format)) {
            throw std::runtime_error(
                "Unsupported desktop duplication pixel format: " + std::to_string((int)incomingInfo.ModeDesc.Format));
        }
        createCaptureTexture(incomingInfo.ModeDesc.Width, incomingInfo.ModeDesc.Height);
        std::fprintf(stderr, "{\"capture\":\"attached\",\"width\":%u,\"height\":%u,\"format\":%d}\n",
            captureWidth, captureHeight, (int)incomingInfo.ModeDesc.Format);
    }

    void cleanup() noexcept {
        stop();
        if (updated) { CloseHandle(updated); updated = nullptr; }
        if (freshTimer) { CloseHandle(freshTimer); freshTimer = nullptr; }
        if (stopEvent) { CloseHandle(stopEvent); stopEvent = nullptr; }
    }

    void run() {
        (void)SetThreadDescription(GetCurrentThread(), L"Rewind desktop acquisition");
        HANDLE polling = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
        const long long frameInterval100ns = fps > 0 ? (10000000LL / fps) : 166666LL;
        const long long minWait100ns = (std::min)(20000LL, frameInterval100ns);
        const long long maxWait100ns = (std::min)(160000LL, frameInterval100ns);
        long long idleWait100ns = minWait100ns;
        try {
            if (!polling) throw std::runtime_error("Desktop acquisition timer failed");
            while (!stopping) {
                DXGI_OUTDUPL_FRAME_INFO frame = {};
                ComPtr<IDXGIResource> resource;
                // Ненулевой timeout DDA удерживает драйверный контекст и задерживает NVENC на этом же устройстве.
                long long before = tick();
                HRESULT result = duplication->AcquireNextFrame(0, &frame, &resource);
                double waited = (tick() - before) * 1000000.0 / frequency;
                if (result == DXGI_ERROR_ACCESS_LOST || result == DXGI_ERROR_ACCESS_DENIED) {
                    std::fprintf(stderr, "{\"capture\":\"reconnecting\"}\n");
                    long long recovery = tick();
                    while (!stopping) {
                        try { attach(); break; }
                        catch (...) {
                            if (FAILED(device->GetDeviceRemovedReason()) || tick() - recovery > frequency * 15) throw;
                            Sleep(100);
                        }
                    }
                    idleWait100ns = minWait100ns;
                    continue;
                }
                if (result == DXGI_ERROR_WAIT_TIMEOUT) {
                    HRESULT removed = device->GetDeviceRemovedReason();
                    if (FAILED(removed)) dx(removed);
                    LARGE_INTEGER due;
                    due.QuadPart = -idleWait100ns;
                    dx(SetWaitableTimer(polling, &due, 0, nullptr, nullptr, FALSE) ? S_OK : HRESULT_FROM_WIN32(GetLastError()));
                    HANDLE waits[] = { stopEvent, polling };
                    WaitForMultipleObjects(2, waits, FALSE, INFINITE);
                    idleWait100ns = (std::min)(maxWait100ns, idleWait100ns + 20000LL);
                    continue;
                }
                dx(result);
                idleWait100ns = minWait100ns;
                try {
                    std::lock_guard<std::mutex> lock(mutex);
                    acquisitionUs[acquisitionCursor] = waited;
                    acquisitionCursor = (acquisitionCursor + 1) % acquisitionUs.size();
                    if (acquisitionCount < acquisitionUs.size()) acquisitionCount++;
                    if (frame.LastPresentTime.QuadPart || !have || latest.Get() != captureTexture.Get()) {
                        ComPtr<ID3D11Texture2D> image;
                        dx(resource.As(&image));
                        D3D11_TEXTURE2D_DESC srcDesc = {};
                        image->GetDesc(&srcDesc);
                        if (srcDesc.Width == 0 || srcDesc.Height == 0 || srcDesc.SampleDesc.Count != 1 ||
                            !isSupportedCaptureFormat(srcDesc.Format)) {
                            throw std::runtime_error(
                                "Incompatible desktop duplication surface: format=" + std::to_string((int)srcDesc.Format) +
                                " size=" + std::to_string(srcDesc.Width) + "x" + std::to_string(srcDesc.Height) +
                                " samples=" + std::to_string(srcDesc.SampleDesc.Count));
                        }
                        if (!captureTexture || srcDesc.Width != captureWidth || srcDesc.Height != captureHeight) {
                            createCaptureTexture(srcDesc.Width, srcDesc.Height);
                        }
                        if (srcDesc.MipLevels == 1 && srcDesc.ArraySize == 1) {
                            context->CopyResource(captureTexture.Get(), image.Get());
                        } else {
                            context->CopySubresourceRegion(captureTexture.Get(), 0, 0, 0, 0, image.Get(), 0, nullptr);
                        }
                        latest = captureTexture;
                        latestView = captureView;
                        display = incomingDisplay;
                        info = incomingInfo;
                        have = true;
                        desktopSequence++;
                        acquiredFrames++;
                        accumulatedFrames += frame.AccumulatedFrames;
                        if (frame.LastPresentTime.QuadPart) lastPresent = frame.LastPresentTime.QuadPart;
                    }
                    transform.pointer(duplication.Get(), frame);
                    if (frame.LastMouseUpdateTime.QuadPart || frame.PointerShapeBufferSize) pointerSequence++;
                    if (frame.LastMouseUpdateTime.QuadPart) lastPointer = frame.LastMouseUpdateTime.QuadPart;
                    received100ns = (int64_t)(tick() * 10000000.0 / frequency);
                } catch (...) {
                    duplication->ReleaseFrame();
                    throw;
                }
                dx(duplication->ReleaseFrame());
                SetEvent(updated);
                ready.notify_all();
            }
        } catch (...) {
            std::lock_guard<std::mutex> lock(mutex);
            failure = std::current_exception();
        }
        if (polling) CloseHandle(polling);
        SetEvent(updated);
        ready.notify_all();
    }

public:
    struct Snapshot {
        uint64_t acquired, accumulated, fresh, transforms;
        double acquireP95Us, imageAgeMs;
    };

    DesktopCanvas(ID3D11Device* d, ID3D11DeviceContext* c, IDXGIOutput* o, UINT width, UINT height, double hz, std::atomic<bool>& stop, bool nv12 = false, int targetFps = 60)
        : device(d), context(c), output(o), transform(d, c, width, height), outputNv12(nv12), stopping(stop), frequency(hz), fps(targetFps) {
        try {
            dx(output.As(&output1));
            attach();
            updated = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            freshTimer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
            stopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
            if (!updated || !freshTimer || !stopEvent) throw std::runtime_error("Desktop canvas notification failed");
            capture = std::thread([this] { run(); });
        } catch (...) {
            cleanup();
            throw;
        }
    }

    bool waitForImage() {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        std::unique_lock<std::mutex> lock(mutex);
        while (!have && !failure && !stopping) {
            HRESULT removed = device->GetDeviceRemovedReason();
            if (FAILED(removed)) dx(removed);
            const auto now = std::chrono::steady_clock::now();
            if (now >= deadline) throw std::runtime_error("First desktop image timeout");
            const auto step = (std::min)(deadline - now, std::chrono::steady_clock::duration(std::chrono::milliseconds(50)));
            ready.wait_for(lock, step, [&] { return have || failure || stopping.load(); });
        }
        if (failure) std::rethrow_exception(failure);
        return have && !stopping;
    }

    ImageStamp copyTo(ID3D11Texture2D* destination, bool useLatest) {
        std::unique_lock<std::mutex> lock(mutex);
        if (useLatest && rendered && desktopSequence == renderedDesktop && pointerSequence == renderedPointer && !stopping && !failure) {
            // Короткое ожидание нового изображения не удерживает ни canvas, ни драйвер DDA.
            ResetEvent(updated);
            lock.unlock();
            LARGE_INTEGER due;
            due.QuadPart = -15000;
            dx(SetWaitableTimer(freshTimer, &due, 0, nullptr, nullptr, FALSE) ? S_OK : HRESULT_FROM_WIN32(GetLastError()));
            HANDLE waits[] = { updated, freshTimer, stopEvent };
            WaitForMultipleObjects(3, waits, FALSE, INFINITE);
            lock.lock();
        }
        if (failure) std::rethrow_exception(failure);
        HRESULT removed = device->GetDeviceRemovedReason();
        if (FAILED(removed)) dx(removed);
        bool didGpuWork = false;
        if (!rendered || (useLatest && (desktopSequence != renderedDesktop || pointerSequence != renderedPointer))) {
            const UINT logicalWidth = (UINT)(display.DesktopCoordinates.right - display.DesktopCoordinates.left);
            const UINT logicalHeight = (UINT)(display.DesktopCoordinates.bottom - display.DesktopCoordinates.top);
            rendered = outputNv12
                ? transform.renderNv12(latestView.Get(), logicalWidth, logicalHeight, info.Rotation)
                : transform.render(latestView.Get(), logicalWidth, logicalHeight, info.Rotation);
            if (renderedDesktop != desktopSequence) usedFrames++;
            renderedDesktop = desktopSequence;
            renderedPointer = pointerSequence;
            renderedFrames++;
            renderedRevision++;
            didGpuWork = true;
            // Ревизия включает курсор; без LastPresentTime время источника остаётся неизвестным.
            long long sourceTick = (std::max)(lastPresent, lastPointer);
            renderedStamp = {
                renderedRevision,
                sourceTick ? (int64_t)(sourceTick * 10000000.0 / frequency) : 0,
                received100ns,
                (int64_t)(tick() * 10000000.0 / frequency),
                true
            };
        }
        auto cached = std::find_if(destinationRevisions.begin(), destinationRevisions.end(), [&](const auto& value) { return value.first == destination; });
        if (cached == destinationRevisions.end()) {
            destinationRevisions.push_back({ destination, 0 });
            cached = destinationRevisions.end() - 1;
        }
        // Повтор готового кадра не ставит одинаковое копирование снова в занятую графическую очередь.
        if (cached->second != renderedRevision) {
            context->CopyResource(destination, rendered);
            cached->second = renderedRevision;
            didGpuWork = true;
        }
        ImageStamp result = renderedStamp;
        result.gpuDirty = didGpuWork;
        return result;
    }

    Snapshot snapshot() {
        std::array<double, 512> sorted{};
        size_t count = 0;
        uint64_t acquired = 0, accumulated = 0, fresh = 0, transforms = 0;
        long long present = 0;
        {
            std::lock_guard<std::mutex> lock(mutex);
            sorted = acquisitionUs;
            count = acquisitionCount;
            acquired = acquiredFrames;
            accumulated = accumulatedFrames;
            fresh = usedFrames;
            transforms = renderedFrames;
            present = lastPresent;
        }
        double p95 = 0.0;
        if (count) {
            size_t index = (count - 1) * 95 / 100;
            std::nth_element(sorted.begin(), sorted.begin() + index, sorted.begin() + count);
            p95 = sorted[index];
        }
        return { acquired, accumulated, fresh, transforms, p95, present ? (tick() - present) * 1000.0 / frequency : 0.0 };
    }

    void stop() noexcept {
        stopping = true;
        if (stopEvent) SetEvent(stopEvent);
        if (updated) SetEvent(updated);
        try { ready.notify_all(); } catch (...) {}
        if (capture.joinable()) capture.join();
    }

    ~DesktopCanvas() noexcept { cleanup(); }
};
