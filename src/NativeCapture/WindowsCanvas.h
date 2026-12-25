#pragma once
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Graphics.Capture.h>
#include <winrt/Windows.Graphics.DirectX.Direct3D11.h>
#include <windows.graphics.capture.interop.h>
#include <windows.graphics.directx.direct3d11.interop.h>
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
#include <utility>
#include <vector>
#include "FrameTiming.h"

class WindowsCanvas {
    using Pool = winrt::Windows::Graphics::Capture::Direct3D11CaptureFramePool;
    using Session = winrt::Windows::Graphics::Capture::GraphicsCaptureSession;

    struct State {
        ComPtr<ID3D11Device> device;
        ComPtr<ID3D11DeviceContext> context;
        ComPtr<ID3D11Texture2D> latest;
        ComPtr<ID3D11ShaderResourceView> view;
        winrt::Windows::Graphics::DirectX::Direct3D11::IDirect3DDevice direct{ nullptr };
        std::mutex mutex;
        std::mutex recreateMutex;
        std::condition_variable ready;
        HANDLE updated = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        std::atomic<bool> closed = false;
        std::exception_ptr failure;
        uint64_t sequence = 0, accumulated = 0;
        UINT width = 0, height = 0;
        winrt::Windows::Graphics::SizeInt32 poolSize{ 0, 0 };
        long long relativeTime = 0, received100ns = 0;
        std::array<double, 512> copyUs{};
        size_t copyCursor = 0, copyCount = 0;

        ~State() noexcept {
            if (updated) CloseHandle(updated);
        }

        void pushCopyUs(double value) noexcept {
            copyUs[copyCursor] = value;
            copyCursor = (copyCursor + 1) % copyUs.size();
            if (copyCount < copyUs.size()) copyCount++;
        }

        void resize(UINT w, UINT h) {
            D3D11_TEXTURE2D_DESC desc = {};
            desc.Width = w;
            desc.Height = h;
            desc.MipLevels = desc.ArraySize = 1;
            desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
            desc.SampleDesc.Count = 1;
            desc.Usage = D3D11_USAGE_DEFAULT;
            desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
            ComPtr<ID3D11Texture2D> nextLatest;
            ComPtr<ID3D11ShaderResourceView> nextView;
            dx(device->CreateTexture2D(&desc, nullptr, &nextLatest));
            dx(device->CreateShaderResourceView(nextLatest.Get(), nullptr, &nextView));
            latest = std::move(nextLatest);
            view = std::move(nextView);
            width = w;
            height = h;
        }
    };

    std::shared_ptr<State> state;
    ComPtr<IDXGIOutput> output;
    Pool pool{ nullptr };
    Session session{ nullptr };
    winrt::event_token token{}, closedToken{};
    winrt::Windows::Graphics::Capture::GraphicsCaptureItem item{ nullptr };
    std::unique_ptr<GpuTransform> transform;
    std::unique_ptr<GpuVideoConvert> conversion;
    ComPtr<ID3D11Texture2D> argbCache;
    std::atomic<bool>& stopping;
    bool outputNv12 = false;
    UINT outputWidth, outputHeight;
    double frequency;
    int encodedFps = 60;
    std::array<wchar_t, 32> deviceName{};
    UINT lastModeWidth = 0, lastModeHeight = 0;
    long long lastIntervalUs = -1;
    long long lastModeCheckTick = 0;
    uint64_t renderedSequence = 0, transforms = 0;
    ImageStamp renderedStamp;
    ID3D11Texture2D* rendered = nullptr;
    HANDLE timer = nullptr;
    std::vector<std::pair<ID3D11Texture2D*, uint64_t>> destinationRevisions;

    static double computeMinUpdateIntervalSeconds(const wchar_t* name, int targetFps, DWORD* outRefreshHz = nullptr) noexcept {
        // Запас частоты источника нужен для независимой фазы encoder clock; на быстрых экранах не копируем лишние сотни кадров.
        double interval = 0.001;
        DWORD refreshHz = 0;
        DEVMODEW mode = {};
        mode.dmSize = sizeof(mode);
        if (name && name[0] != L'\0' &&
            EnumDisplaySettingsW(name, ENUM_CURRENT_SETTINGS, &mode) &&
            mode.dmDisplayFrequency > 1 && targetFps > 0) {
            refreshHz = mode.dmDisplayFrequency;
            const UINT periods = (std::max)(1U, (UINT)mode.dmDisplayFrequency / ((UINT)targetFps * 2U));
            interval = (periods - 0.5) / (double)mode.dmDisplayFrequency;
        }
        if (outRefreshHz) *outRefreshHz = refreshHz;
        return interval;
    }

    double applyMinUpdateInterval(UINT frameWidth, UINT frameHeight, bool logChange) {
        DXGI_OUTPUT_DESC currentDisplay = {};
        if (output && SUCCEEDED(output->GetDesc(&currentDisplay)) && currentDisplay.DeviceName[0] != L'\0') {
            std::copy_n(currentDisplay.DeviceName, deviceName.size() - 1, deviceName.begin());
            deviceName.back() = L'\0';
        }
        DWORD refreshHz = 0;
        const double interval = computeMinUpdateIntervalSeconds(deviceName.data(), encodedFps, &refreshHz);
        const long long intervalUs = (std::max)(1LL, (long long)(interval * 1000000.0));
        if (intervalUs != lastIntervalUs) {
            if (session) {
                if (auto options = session.try_as<winrt::Windows::Graphics::Capture::IGraphicsCaptureSession5>()) {
                    options.MinUpdateInterval(std::chrono::microseconds(intervalUs));
                }
            }
            lastIntervalUs = intervalUs;
            if (logChange) {
                std::fprintf(stderr,
                    "{\"capture\":\"interval-updated\",\"refreshHz\":%lu,\"minimumIntervalMs\":%.3f,\"width\":%u,\"height\":%u}\n",
                    (unsigned long)refreshHz, interval * 1000.0, frameWidth, frameHeight);
            }
        }
        lastModeWidth = frameWidth;
        lastModeHeight = frameHeight;
        lastModeCheckTick = tick();
        return interval;
    }

public:
    WindowsCanvas(ID3D11Device* d, ID3D11DeviceContext* c, IDXGIOutput* dxgiOutput, UINT width, UINT height, double hz, std::atomic<bool>& stopFlag, bool nv12, int fps)
        : state(std::make_shared<State>()), output(dxgiOutput), stopping(stopFlag), outputNv12(nv12), outputWidth(width), outputHeight(height), frequency(hz), encodedFps(fps) {
        try {
            if (!state->updated) throw std::runtime_error("WGC notification failed");
            state->device = d;
            state->context = c;
            ComPtr<IDXGIDevice> dxgi;
            dx(d->QueryInterface(IID_PPV_ARGS(&dxgi)));
            winrt::com_ptr<IInspectable> inspectable;
            dx(CreateDirect3D11DeviceFromDXGIDevice(dxgi.Get(), inspectable.put()));
            state->direct = inspectable.as<winrt::Windows::Graphics::DirectX::Direct3D11::IDirect3DDevice>();
            DXGI_OUTPUT_DESC display = {};
            dx(output->GetDesc(&display));
            std::copy_n(display.DeviceName, deviceName.size() - 1, deviceName.begin());
            deviceName.back() = L'\0';
            auto factory = winrt::get_activation_factory<winrt::Windows::Graphics::Capture::GraphicsCaptureItem, IGraphicsCaptureItemInterop>();
            dx(factory->CreateForMonitor(display.Monitor, winrt::guid_of<winrt::Windows::Graphics::Capture::GraphicsCaptureItem>(), winrt::put_abi(item)));
            closedToken = item.Closed([shared = state](auto const&, auto const&) {
                std::lock_guard<std::mutex> lock(shared->mutex);
                if (!shared->closed) shared->failure = std::make_exception_ptr(std::runtime_error("Captured monitor is unavailable"));
                SetEvent(shared->updated);
                shared->ready.notify_all();
            });
            auto size = item.Size();
            if (size.Width <= 0 || size.Height <= 0) throw std::runtime_error("WGC capture item returned zero size");
            state->resize((UINT)size.Width, (UINT)size.Height);
            state->poolSize = size;
            pool = Pool::CreateFreeThreaded(state->direct, winrt::Windows::Graphics::DirectX::DirectXPixelFormat::B8G8R8A8UIntNormalized, 2, size);
            // Обработчик владеет состоянием: уже поставленное событие не обращается к уничтоженному canvas.
            token = pool.FrameArrived([shared = state, hz](Pool const& sender, winrt::Windows::Foundation::IInspectable const&) {
                if (shared->closed) return;
                try {
                    winrt::Windows::Graphics::Capture::Direct3D11CaptureFrame newest{ nullptr };
                    uint64_t count = 0;
                    while (auto frame = sender.TryGetNextFrame()) {
                        if (newest) newest.Close();
                        newest = frame;
                        count++;
                    }
                    if (!newest) return;
                    struct FrameCloser {
                        winrt::Windows::Graphics::Capture::Direct3D11CaptureFrame& value;
                        ~FrameCloser() noexcept {
                            if (value) {
                                try { value.Close(); } catch (...) {}
                            }
                        }
                    } frameGuard{ newest };

                    auto contentSize = newest.ContentSize();
                    if (contentSize.Width <= 0 || contentSize.Height <= 0) return;

                    auto access = newest.Surface().as<Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess>();
                    ComPtr<ID3D11Texture2D> image;
                    dx(access->GetInterface(IID_PPV_ARGS(&image)));
                    D3D11_TEXTURE2D_DESC srcDesc = {};
                    image->GetDesc(&srcDesc);
                    if (srcDesc.Width == 0 || srcDesc.Height == 0) return;

                    const UINT copyWidth = (std::min)((UINT)contentSize.Width, srcDesc.Width);
                    const UINT copyHeight = (std::min)((UINT)contentSize.Height, srcDesc.Height);
                    bool updatedFrame = false;
                    {
                        std::lock_guard<std::mutex> lock(shared->mutex);
                        if (shared->closed) return;
                        if (copyWidth > 0 && copyHeight > 0) {
                            if (!shared->latest || shared->width != copyWidth || shared->height != copyHeight) {
                                shared->resize(copyWidth, copyHeight);
                            }
                            D3D11_TEXTURE2D_DESC dstDesc = {};
                            shared->latest->GetDesc(&dstDesc);
                            const UINT boxWidth = (std::min)(copyWidth, dstDesc.Width);
                            const UINT boxHeight = (std::min)(copyHeight, dstDesc.Height);
                            if (boxWidth > 0 && boxHeight > 0) {
                                D3D11_BOX box = { 0, 0, 0, boxWidth, boxHeight, 1 };
                                long long before = tick();
                                // Общий context отправляет накопленные копии вместе с подготовкой следующего NVENC-кадра.
                                shared->context->CopySubresourceRegion(shared->latest.Get(), 0, 0, 0, 0, image.Get(), 0, &box);
                                shared->pushCopyUs((tick() - before) * 1000000.0 / hz);
                                shared->relativeTime = newest.SystemRelativeTime().count();
                                shared->received100ns = (int64_t)(tick() * 10000000.0 / hz);
                                shared->sequence++;
                                shared->accumulated += count;
                                updatedFrame = true;
                            }
                        }
                    }
                    image.Reset();
                    newest.Close();
                    newest = nullptr;

                    {
                        std::lock_guard<std::mutex> recreateLock(shared->recreateMutex);
                        if (!shared->closed && (contentSize.Width != shared->poolSize.Width || contentSize.Height != shared->poolSize.Height)) {
                            sender.Recreate(shared->direct, winrt::Windows::Graphics::DirectX::DirectXPixelFormat::B8G8R8A8UIntNormalized, 2, contentSize);
                            shared->poolSize = contentSize;
                        }
                    }

                    if (updatedFrame) {
                        SetEvent(shared->updated);
                        shared->ready.notify_all();
                    }
                } catch (...) {
                    std::lock_guard<std::mutex> lock(shared->mutex);
                    if (!shared->closed) shared->failure = std::current_exception();
                    SetEvent(shared->updated);
                    shared->ready.notify_all();
                }
            });
            session = pool.CreateCaptureSession(item);
            session.IsCursorCaptureEnabled(true);
            // Запрос безрамочного режима проходит через системное разрешение Windows.
            bool borderless = false;
            int borderAccess = -1;
            if (auto border = session.try_as<winrt::Windows::Graphics::Capture::IGraphicsCaptureSession3>()) {
                try {
                    auto access = winrt::Windows::Graphics::Capture::GraphicsCaptureAccess::RequestAccessAsync(
                        winrt::Windows::Graphics::Capture::GraphicsCaptureAccessKind::Borderless).get();
                    borderAccess = (int)access;
                    if (access == winrt::Windows::Security::Authorization::AppCapabilityAccess::AppCapabilityAccessStatus::Allowed) {
                        border.IsBorderRequired(false);
                        borderless = !border.IsBorderRequired();
                    }
                } catch (const winrt::hresult_error& error) {
                    std::fprintf(stderr, "{\"capture\":\"border-unavailable\",\"hresult\":%ld}\n", (long)error.code().value);
                }
            }
            std::fprintf(stderr, "{\"capture\":\"border-state\",\"access\":%d,\"borderless\":%s}\n", borderAccess, borderless ? "true" : "false");
            const double interval = applyMinUpdateInterval(state->width, state->height, false);
            timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
            if (!timer) throw std::runtime_error("WGC freshness timer failed");
            session.StartCapture();
            std::fprintf(stderr, "{\"capture\":\"attached\",\"source\":\"wgc-monitor\",\"width\":%u,\"height\":%u,\"minimumIntervalMs\":%.3f,\"encodedFps\":%d,\"pixelFormat\":\"%s\"}\n",
                state->width, state->height, interval * 1000.0, fps, nv12 ? "nv12" : "argb");
        } catch (...) {
            stop();
            throw;
        }
    }

    bool waitForImage() {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        std::unique_lock<std::mutex> lock(state->mutex);
        while (!state->sequence && !state->failure && !state->closed && !stopping) {
            HRESULT removed = state->device->GetDeviceRemovedReason();
            if (FAILED(removed)) dx(removed);
            const auto now = std::chrono::steady_clock::now();
            if (now >= deadline) throw std::runtime_error("WGC first image timeout");
            const auto step = (std::min)(deadline - now, std::chrono::steady_clock::duration(std::chrono::milliseconds(50)));
            state->ready.wait_for(lock, step, [&] {
                return state->sequence != 0 || state->failure || state->closed || stopping.load();
            });
        }
        if (state->failure) std::rethrow_exception(state->failure);
        return state->sequence != 0 && !state->closed && !stopping;
    }

    ImageStamp copyTo(ID3D11Texture2D* destination, bool useLatest) {
        std::unique_lock<std::mutex> lock(state->mutex);
        if (useLatest && rendered && state->sequence == renderedSequence && !state->failure && !state->closed && !stopping) {
            ResetEvent(state->updated);
            lock.unlock();
            LARGE_INTEGER due;
            due.QuadPart = -15000;
            dx(SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE) ? S_OK : HRESULT_FROM_WIN32(GetLastError()));
            HANDLE events[] = { state->updated, timer };
            WaitForMultipleObjects(2, events, FALSE, INFINITE);
            lock.lock();
        }
        if (state->failure) std::rethrow_exception(state->failure);
        HRESULT removed = state->device->GetDeviceRemovedReason();
        if (FAILED(removed)) dx(removed);
        bool didGpuWork = false;
        if (!rendered || (useLatest && state->sequence != renderedSequence)) {
            // WGC уже нормализует ориентацию монитора и рисует системный курсор.
            if (outputWidth == state->width && outputHeight == state->height) {
                if (outputNv12) {
                    if (!conversion) conversion = std::make_unique<GpuVideoConvert>(state->device.Get(), state->context.Get(), outputWidth, outputHeight);
                    rendered = conversion->convert(state->latest.Get());
                } else {
                    // В ARGB-режиме держим собственный кэш: NVENC-слот нельзя читать обратно после отправки.
                    if (!argbCache) {
                        D3D11_TEXTURE2D_DESC desc = {};
                        desc.Width = outputWidth;
                        desc.Height = outputHeight;
                        desc.MipLevels = desc.ArraySize = 1;
                        desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
                        desc.SampleDesc.Count = 1;
                        desc.Usage = D3D11_USAGE_DEFAULT;
                        dx(state->device->CreateTexture2D(&desc, nullptr, &argbCache));
                    }
                    state->context->CopyResource(argbCache.Get(), state->latest.Get());
                    rendered = argbCache.Get();
                }
            } else {
                if (!transform) transform = std::make_unique<GpuTransform>(state->device.Get(), state->context.Get(), outputWidth, outputHeight);
                rendered = outputNv12
                    ? transform->renderNv12(state->view.Get(), state->width, state->height, DXGI_MODE_ROTATION_IDENTITY)
                    : transform->render(state->view.Get(), state->width, state->height, DXGI_MODE_ROTATION_IDENTITY);
            }
            renderedSequence = state->sequence;
            transforms++;
            didGpuWork = true;
            renderedStamp = {
                renderedSequence,
                state->relativeTime,
                state->received100ns,
                (int64_t)(tick() * 10000000.0 / frequency),
                true
            };
        }
        auto cached = std::find_if(destinationRevisions.begin(), destinationRevisions.end(), [&](const auto& value) { return value.first == destination; });
        if (cached == destinationRevisions.end()) {
            destinationRevisions.push_back({ destination, 0 });
            cached = destinationRevisions.end() - 1;
        }
        if (cached->second != renderedSequence) {
            state->context->CopyResource(destination, rendered);
            cached->second = renderedSequence;
            didGpuWork = true;
        }
        const UINT currentWidth = state->width;
        const UINT currentHeight = state->height;
        ImageStamp result = renderedStamp;
        result.gpuDirty = didGpuWork;
        lock.unlock();

        const long long nowTick = tick();
        const bool modeCheckDue =
            currentWidth != lastModeWidth ||
            currentHeight != lastModeHeight ||
            (frequency > 0.0 && (nowTick - lastModeCheckTick) >= (long long)frequency);
        if (modeCheckDue && !stopping) {
            try { applyMinUpdateInterval(currentWidth, currentHeight, true); } catch (...) {}
        }
        return result;
    }

    DesktopCanvas::Snapshot snapshot() {
        std::array<double, 512> samples{};
        size_t count = 0;
        uint64_t seq = 0, acc = 0;
        long long rel = 0;
        {
            std::lock_guard<std::mutex> lock(state->mutex);
            samples = state->copyUs;
            count = state->copyCount;
            seq = state->sequence;
            acc = state->accumulated;
            rel = state->relativeTime;
        }
        double p95 = 0.0;
        if (count) {
            size_t index = (count - 1) * 95 / 100;
            std::nth_element(samples.begin(), samples.begin() + index, samples.begin() + count);
            p95 = samples[index];
        }
        return { seq, acc, transforms, transforms, p95, rel ? (std::max)(0.0, (tick() * 10000000.0 / frequency - rel) / 10000.0) : 0.0 };
    }

    void stop() noexcept {
        if (!state || state->closed.exchange(true)) return;
        {
            // Дожидаемся завершения возможного Recreate() в callback FrameArrived до закрытия пула.
            std::lock_guard<std::mutex> recreateLock(state->recreateMutex);
        }
        if (item && closedToken) {
            try { item.Closed(closedToken); } catch (...) {}
            closedToken = {};
        }
        if (pool && token) {
            try { pool.FrameArrived(token); } catch (...) {}
            token = {};
        }
        if (session) {
            try { session.Close(); } catch (...) {}
            session = nullptr;
        }
        if (pool) {
            try { pool.Close(); } catch (...) {}
            pool = nullptr;
        }
        item = nullptr;
        try { state->ready.notify_all(); } catch (...) {}
        if (state->updated) SetEvent(state->updated);
        if (timer) { CloseHandle(timer); timer = nullptr; }
    }

    ~WindowsCanvas() noexcept { stop(); }
};

class CaptureCanvas {
    std::unique_ptr<DesktopCanvas> desktop;
    std::unique_ptr<WindowsCanvas> windows;

public:
    CaptureCanvas(ID3D11Device* device, ID3D11DeviceContext* context, IDXGIOutput* output, UINT width, UINT height, double hz, std::atomic<bool>& stop, bool nv12, int fps) {
        if (GetEnvironmentVariableW(L"REWIND_CAPTURE_DDA", nullptr, 0) > 0 || !winrt::Windows::Graphics::Capture::GraphicsCaptureSession::IsSupported())
            desktop = std::make_unique<DesktopCanvas>(device, context, output, width, height, hz, stop, nv12, fps);
        else
            windows = std::make_unique<WindowsCanvas>(device, context, output, width, height, hz, stop, nv12, fps);
    }

    bool waitForImage() { return windows ? windows->waitForImage() : desktop->waitForImage(); }
    ImageStamp copyTo(ID3D11Texture2D* destination, bool useLatest) { return windows ? windows->copyTo(destination, useLatest) : desktop->copyTo(destination, useLatest); }
    DesktopCanvas::Snapshot snapshot() { return windows ? windows->snapshot() : desktop->snapshot(); }
    void stop() noexcept { if (windows) windows->stop(); else if (desktop) desktop->stop(); }
};
