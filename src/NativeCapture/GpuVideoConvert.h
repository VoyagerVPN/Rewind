#pragma once
#include <cstdlib>
#include <cstdio>
#include <stdexcept>
#include <vector>
#include "PrecompiledShaders.h"

// Два коротких shader-прохода записывают плоскости NV12 непосредственно на GPU.
class GpuVideoConvert {
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    ComPtr<ID3D11VertexShader> vertex;
    ComPtr<ID3D11PixelShader> luminance, chrominance;
    ComPtr<ID3D11SamplerState> sampler;
    ComPtr<ID3D11Texture2D> target;
    ComPtr<ID3D11ShaderResourceView> inputView;
    ComPtr<ID3D11RenderTargetView> yView, uvView;
    ID3D11Texture2D* inputTexture = nullptr;
    UINT width, height;

public:
    GpuVideoConvert(ID3D11Device* d, ID3D11DeviceContext* c, UINT w, UINT h) : device(d), context(c), width(w), height(h) {
        dx(device->CreateVertexShader(g_videoConvertVsShader, sizeof(g_videoConvertVsShader), nullptr, &vertex));
        dx(device->CreatePixelShader(g_videoConvertPsYShader, sizeof(g_videoConvertPsYShader), nullptr, &luminance));
        dx(device->CreatePixelShader(g_videoConvertPsUVShader, sizeof(g_videoConvertPsUVShader), nullptr, &chrominance));
        D3D11_TEXTURE2D_DESC desc = {};
        desc.Width = width;
        desc.Height = height;
        desc.MipLevels = desc.ArraySize = 1;
        desc.Format = DXGI_FORMAT_NV12;
        desc.SampleDesc.Count = 1;
        desc.Usage = D3D11_USAGE_DEFAULT;
        desc.BindFlags = D3D11_BIND_RENDER_TARGET;
        dx(device->CreateTexture2D(&desc, nullptr, &target));
        D3D11_RENDER_TARGET_VIEW_DESC view = {};
        view.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
        view.Format = DXGI_FORMAT_R8_UNORM;
        dx(device->CreateRenderTargetView(target.Get(), &view, &yView));
        view.Format = DXGI_FORMAT_R8G8_UNORM;
        dx(device->CreateRenderTargetView(target.Get(), &view, &uvView));
        D3D11_SAMPLER_DESC sample = {};
        sample.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
        sample.AddressU = sample.AddressV = sample.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        sample.MaxLOD = D3D11_FLOAT32_MAX;
        dx(device->CreateSamplerState(&sample, &sampler));
    }

    ID3D11Texture2D* convert(ID3D11Texture2D* source) {
        if (inputTexture != source) {
            inputView.Reset();
            inputTexture = nullptr;
            dx(device->CreateShaderResourceView(source, nullptr, &inputView));
            inputTexture = source;
        }
        // Результат предыдущего GPU-прохода ещё привязан на запись; иначе D3D11 обнулит входной SRV.
        context->OMSetRenderTargets(0, nullptr, nullptr);
        context->IASetInputLayout(nullptr);
        context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        context->VSSetShader(vertex.Get(), nullptr, 0);
        context->OMSetBlendState(nullptr, nullptr, 0xffffffff);
        context->OMSetDepthStencilState(nullptr, 0);
        ID3D11ShaderResourceView* input = inputView.Get();
        ID3D11SamplerState* sampling = sampler.Get();
        context->PSSetShaderResources(0, 1, &input);
        context->PSSetSamplers(0, 1, &sampling);
        ID3D11RenderTargetView* views[] = { yView.Get(), uvView.Get() };
        ID3D11PixelShader* shaders[] = { luminance.Get(), chrominance.Get() };
        for (UINT plane = 0; plane < 2; plane++) {
            D3D11_VIEWPORT viewport = { 0, 0, (float)(width >> plane), (float)(height >> plane), 0, 1 };
            context->RSSetViewports(1, &viewport);
            context->OMSetRenderTargets(1, &views[plane], nullptr);
            context->PSSetShader(shaders[plane], nullptr, 0);
            context->Draw(3, 0);
        }
        ID3D11ShaderResourceView* empty = nullptr;
        context->PSSetShaderResources(0, 1, &empty);
        context->OMSetRenderTargets(0, nullptr, nullptr);
        return target.Get();
    }
};

static int videoConvertCheck() {
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    dx(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0, D3D11_SDK_VERSION, &device, nullptr, &context));
    const unsigned char colors[4][3] = { { 0, 0, 0 }, { 255, 255, 255 }, { 0, 0, 255 }, { 28, 28, 28 } };
    const int expectedY[] = { 16, 235, 81, 40 }, expectedU[] = { 128, 128, 90, 128 }, expectedV[] = { 128, 128, 240, 128 };

    auto createBgra = [&](UINT w, UINT h, const std::vector<unsigned char>& pixels, ComPtr<ID3D11Texture2D>& tex, ComPtr<ID3D11ShaderResourceView>& view) {
        D3D11_TEXTURE2D_DESC desc = {};
        desc.Width = w;
        desc.Height = h;
        desc.ArraySize = desc.MipLevels = 1;
        desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        desc.SampleDesc.Count = 1;
        desc.Usage = D3D11_USAGE_DEFAULT;
        desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
        D3D11_SUBRESOURCE_DATA data = { pixels.data(), w * 4, 0 };
        dx(device->CreateTexture2D(&desc, &data, &tex));
        dx(device->CreateShaderResourceView(tex.Get(), nullptr, &view));
    };

    auto verifyNv12 = [&](ID3D11Texture2D* nv12Texture, UINT w, UINT h, const auto& check) {
        D3D11_TEXTURE2D_DESC desc = {};
        nv12Texture->GetDesc(&desc);
        if (desc.Format != DXGI_FORMAT_NV12 || desc.Width != w || desc.Height != h)
            throw std::runtime_error("Unexpected NV12 texture descriptor");
        desc.Usage = D3D11_USAGE_STAGING;
        desc.BindFlags = 0;
        desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        ComPtr<ID3D11Texture2D> staging;
        dx(device->CreateTexture2D(&desc, nullptr, &staging));
        context->CopyResource(staging.Get(), nv12Texture);
        D3D11_MAPPED_SUBRESOURCE mapped = {};
        dx(context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped));
        bool ok = false;
        try {
            ok = check((const unsigned char*)mapped.pData, mapped.RowPitch);
        } catch (...) {
            context->Unmap(staging.Get(), 0);
            throw;
        }
        context->Unmap(staging.Get(), 0);
        return ok;
    };

    auto checkBlock = [](const unsigned char* bytes, UINT pitch, UINT h, UINT bx, UINT by, int yRef, int uRef, int vRef) {
        bool ok = true;
        for (UINT row = 0; row < 2; row++)
            for (UINT col = 0; col < 2; col++)
                ok = ok && std::abs((int)bytes[(by * 2 + row) * pitch + bx * 2 + col] - yRef) <= 2;
        const UINT uvRow = h + by;
        ok = ok && std::abs((int)bytes[uvRow * pitch + bx * 2] - uRef) <= 2;
        ok = ok && std::abs((int)bytes[uvRow * pitch + bx * 2 + 1] - vRef) <= 2;
        return ok;
    };

    auto checkFourStripes = [&](const unsigned char* bytes, UINT pitch) {
        bool ok = true;
        for (UINT block = 0; block < 4; block++)
            ok = ok && checkBlock(bytes, pitch, 2, block, 0, expectedY[block], expectedU[block], expectedV[block]);
        return ok;
    };

    std::vector<unsigned char> pixels(8 * 2 * 4);
    for (UINT y = 0; y < 2; y++) {
        for (UINT x = 0; x < 8; x++) {
            auto offset = (y * 8 + x) * 4;
            for (int c = 0; c < 3; c++) pixels[offset + c] = colors[x / 2][c];
            pixels[offset + 3] = 255;
        }
    }
    ComPtr<ID3D11Texture2D> input;
    ComPtr<ID3D11ShaderResourceView> sourceView;
    createBgra(8, 2, pixels, input, sourceView);

    // Прямой 1:1 путь GpuVideoConvert (немасштабированный WGC).
    GpuVideoConvert converter(device.Get(), context.Get(), 8, 2);
    if (!verifyNv12(converter.convert(input.Get()), 8, 2, checkFourStripes))
        throw std::runtime_error("NV12 limited-range BT.601 colors changed");

    // Совместимость двухпроходного BGRA-пути GpuTransform::render -> GpuVideoConvert.
    GpuTransform transform(device.Get(), context.Get(), 8, 2);
    if (!verifyNv12(converter.convert(transform.render(sourceView.Get(), 8, 2, DXGI_MODE_ROTATION_IDENTITY)), 8, 2, checkFourStripes))
        throw std::runtime_error("NV12 conversion after GPU transform produced incorrect colors");

    // Совмещённый путь GpuTransform::renderNv12 1:1 на чёрном, белом, красном и #1c1c1c.
    if (!verifyNv12(transform.renderNv12(sourceView.Get(), 8, 2, DXGI_MODE_ROTATION_IDENTITY), 8, 2, checkFourStripes))
        throw std::runtime_error("Fused Transform+NV12 produced incorrect BT.601 colors");

    // Совмещённое уменьшение 12x6 -> 8x4 (коэффициент 1.5x, как 1080p -> 720p).
    const UINT downBlocks[2][4] = { { 0, 1, 2, 3 }, { 2, 3, 0, 1 } };
    std::vector<unsigned char> downPixels(12 * 6 * 4);
    for (UINT y = 0; y < 6; y++) {
        for (UINT x = 0; x < 12; x++) {
            const UINT colorIdx = downBlocks[y / 3][x / 3];
            const size_t offset = ((size_t)y * 12 + x) * 4;
            for (int c = 0; c < 3; c++) downPixels[offset + c] = colors[colorIdx][c];
            downPixels[offset + 3] = 255;
        }
    }
    ComPtr<ID3D11Texture2D> downInput;
    ComPtr<ID3D11ShaderResourceView> downView;
    createBgra(12, 6, downPixels, downInput, downView);
    GpuTransform downscale(device.Get(), context.Get(), 8, 4);
    if (!verifyNv12(downscale.renderNv12(downView.Get(), 12, 6, DXGI_MODE_ROTATION_IDENTITY), 8, 4,
            [&](const unsigned char* bytes, UINT pitch) {
                bool ok = true;
                for (UINT by = 0; by < 2; by++)
                    for (UINT bx = 0; bx < 4; bx++) {
                        const UINT idx = downBlocks[by][bx];
                        ok = ok && checkBlock(bytes, pitch, 4, bx, by, expectedY[idx], expectedU[idx], expectedV[idx]);
                    }
                return ok;
            }))
        throw std::runtime_error("Fused Transform+NV12 downscaling produced incorrect colors");

    // Совмещённый поворот на 90 градусов 8x4 -> 4x8; асимметричные строки ловят неверную ориентацию.
    std::vector<unsigned char> rotPixels(8 * 4 * 4);
    for (UINT y = 0; y < 4; y++) {
        for (UINT x = 0; x < 8; x++) {
            const UINT colorIdx = downBlocks[y / 2][x / 2];
            const size_t offset = ((size_t)y * 8 + x) * 4;
            for (int c = 0; c < 3; c++) rotPixels[offset + c] = colors[colorIdx][c];
            rotPixels[offset + 3] = 255;
        }
    }
    ComPtr<ID3D11Texture2D> rotInput;
    ComPtr<ID3D11ShaderResourceView> rotView;
    createBgra(8, 4, rotPixels, rotInput, rotView);
    GpuTransform rotated(device.Get(), context.Get(), 4, 8);
    if (!verifyNv12(rotated.renderNv12(rotView.Get(), 4, 8, DXGI_MODE_ROTATION_ROTATE90), 4, 8,
            [&](const unsigned char* bytes, UINT pitch) {
                bool ok = true;
                for (UINT by = 0; by < 4; by++)
                    for (UINT bx = 0; bx < 2; bx++) {
                        // При rotation==2 выход (u, v) читает источник (v, 1 - u): bx=0 берёт нижнюю строку, bx=1 — верхнюю.
                        const UINT idx = downBlocks[1 - bx][by];
                        ok = ok && checkBlock(bytes, pitch, 8, bx, by, expectedY[idx], expectedU[idx], expectedV[idx]);
                    }
                return ok;
            }))
        throw std::runtime_error("Fused Transform+NV12 90-degree rotation produced incorrect output");

    // Совмещённое наложение курсора DDA: color, masked XOR, monochrome XOR и субблочная chroma 1x1.
    GpuTransform cursorTransform(device.Get(), context.Get(), 8, 2);
    auto checkCursorOverRed = [&](DXGI_OUTDUPL_POINTER_SHAPE_INFO shape, const std::vector<unsigned char>& shapeBytes, int yRef, int uRef, int vRef) {
        cursorTransform.pointerPixels(shape, shapeBytes, { 4, 0 }, true);
        return verifyNv12(cursorTransform.renderNv12(sourceView.Get(), 8, 2, DXGI_MODE_ROTATION_IDENTITY), 8, 2,
            [&](const unsigned char* bytes, UINT pitch) {
                bool ok = true;
                for (UINT block = 0; block < 4; block++) {
                    if (block == 2) ok = ok && checkBlock(bytes, pitch, 2, block, 0, yRef, uRef, vRef);
                    else ok = ok && checkBlock(bytes, pitch, 2, block, 0, expectedY[block], expectedU[block], expectedV[block]);
                }
                return ok;
            });
    };
    DXGI_OUTDUPL_POINTER_SHAPE_INFO cursorShape = {};
    cursorShape.Width = 2;
    cursorShape.Height = 2;
    cursorShape.Pitch = 8;
    cursorShape.Type = DXGI_OUTDUPL_POINTER_SHAPE_TYPE_COLOR;
    const std::vector<unsigned char> white2x2(16, 255);
    if (!checkCursorOverRed(cursorShape, white2x2, 235, 128, 128))
        throw std::runtime_error("Fused Transform+NV12 color cursor blending failed");
    cursorShape.Type = DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MASKED_COLOR;
    // Белый XOR поверх красного (255,0,0) даёт голубой (0,255,255): limited-range BT.601 Y=170, U=166, V=16.
    if (!checkCursorOverRed(cursorShape, white2x2, 170, 166, 16))
        throw std::runtime_error("Fused Transform+NV12 masked XOR cursor blending failed");
    cursorShape.Type = DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MONOCHROME;
    cursorShape.Height = 4;
    cursorShape.Pitch = 1;
    if (!checkCursorOverRed(cursorShape, { 0xC0, 0xC0, 0xC0, 0xC0 }, 170, 166, 16))
        throw std::runtime_error("Fused Transform+NV12 monochrome XOR cursor blending failed");
    // Красный курсор 1x1 в (0,0) поверх чёрного блока 2x2 проверяет 4-точечное усреднение chroma (средний RGB=(0.25,0,0) -> U=119, V=156).
    cursorShape = {};
    cursorShape.Width = 1;
    cursorShape.Height = 1;
    cursorShape.Pitch = 4;
    cursorShape.Type = DXGI_OUTDUPL_POINTER_SHAPE_TYPE_COLOR;
    cursorTransform.pointerPixels(cursorShape, { 0, 0, 255, 255 }, { 0, 0 }, true);
    if (!verifyNv12(cursorTransform.renderNv12(sourceView.Get(), 8, 2, DXGI_MODE_ROTATION_IDENTITY), 8, 2,
            [&](const unsigned char* bytes, UINT pitch) {
                bool ok = std::abs((int)bytes[0] - 81) <= 2 &&
                    std::abs((int)bytes[1] - 16) <= 2 &&
                    std::abs((int)bytes[pitch] - 16) <= 2 &&
                    std::abs((int)bytes[pitch + 1] - 16) <= 2 &&
                    std::abs((int)bytes[pitch * 2] - 119) <= 2 &&
                    std::abs((int)bytes[pitch * 2 + 1] - 156) <= 2;
                return ok;
            }))
        throw std::runtime_error("Fused Transform+NV12 sub-block cursor chroma failed");

    std::printf("{\"nv12Color\":true,\"afterGpuTransform\":true,\"fusedTransformNv12\":true,\"fusedDownscale\":true,\"fusedRotation90\":true,\"fusedCursor\":true,\"tinyReadbackOnly\":true}\n");
    return 0;
}
