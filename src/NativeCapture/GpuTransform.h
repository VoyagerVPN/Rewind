#pragma once
#include <stdexcept>
#include <utility>
#include <vector>
#include "PrecompiledShaders.h"

// Масштабирование, поворот, курсор и (при необходимости) конвертация в NV12 выполняются без промежуточной BGRA-текстуры.
class GpuTransform {
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    ComPtr<ID3D11VertexShader> vertex;
    ComPtr<ID3D11PixelShader> pixel, pixelY, pixelUV;
    ComPtr<ID3D11SamplerState> sampler;
    ComPtr<ID3D11Buffer> constants;
    ComPtr<ID3D11Texture2D> target, nv12Target, cursor;
    ComPtr<ID3D11RenderTargetView> targetView, yView, uvView;
    ComPtr<ID3D11ShaderResourceView> cursorView;
    UINT width, height, cursorWidth = 0, cursorHeight = 0;
    DXGI_OUTDUPL_POINTER_SHAPE_INFO shape = {};
    POINT position = {};
    bool visible = false;
    struct Parameters {
        float output[2], logical[2], cursorPosition[2], cursorSize[2];
        UINT rotation, mode, show, pad;
    };

    void ensureBgraTarget() {
        if (target && targetView) return;
        D3D11_TEXTURE2D_DESC desc = {};
        desc.Width = width;
        desc.Height = height;
        desc.MipLevels = desc.ArraySize = 1;
        desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        desc.SampleDesc.Count = 1;
        desc.Usage = D3D11_USAGE_DEFAULT;
        desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        ComPtr<ID3D11Texture2D> nextTarget;
        ComPtr<ID3D11RenderTargetView> nextView;
        dx(device->CreateTexture2D(&desc, nullptr, &nextTarget));
        dx(device->CreateRenderTargetView(nextTarget.Get(), nullptr, &nextView));
        target = std::move(nextTarget);
        targetView = std::move(nextView);
    }

    void ensureNv12Target() {
        if (nv12Target && yView && uvView) return;
        if (width < 2 || height < 2 || (width & 1U) != 0 || (height & 1U) != 0)
            throw std::runtime_error("NV12 render target requires even dimensions >= 2");
        D3D11_TEXTURE2D_DESC desc = {};
        desc.Width = width;
        desc.Height = height;
        desc.MipLevels = desc.ArraySize = 1;
        desc.Format = DXGI_FORMAT_NV12;
        desc.SampleDesc.Count = 1;
        desc.Usage = D3D11_USAGE_DEFAULT;
        desc.BindFlags = D3D11_BIND_RENDER_TARGET;
        ComPtr<ID3D11Texture2D> nextTarget;
        ComPtr<ID3D11RenderTargetView> nextY, nextUV;
        dx(device->CreateTexture2D(&desc, nullptr, &nextTarget));
        D3D11_RENDER_TARGET_VIEW_DESC view = {};
        view.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
        view.Format = DXGI_FORMAT_R8_UNORM;
        dx(device->CreateRenderTargetView(nextTarget.Get(), &view, &nextY));
        view.Format = DXGI_FORMAT_R8G8_UNORM;
        dx(device->CreateRenderTargetView(nextTarget.Get(), &view, &nextUV));
        nv12Target = std::move(nextTarget);
        yView = std::move(nextY);
        uvView = std::move(nextUV);
    }

    void preparePass(ID3D11ShaderResourceView* desktop, UINT logicalWidth, UINT logicalHeight, DXGI_MODE_ROTATION rotation) {
        Parameters p = {
            { (float)width, (float)height },
            { (float)logicalWidth, (float)logicalHeight },
            { (float)position.x, (float)position.y },
            { (float)cursorWidth, (float)cursorHeight },
            (UINT)rotation,
            shape.Type == DXGI_OUTDUPL_POINTER_SHAPE_TYPE_COLOR ? 1U : shape.Type == DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MASKED_COLOR ? 2U : 3U,
            visible && cursorView ? 1U : 0U,
            0U
        };
        context->UpdateSubresource(constants.Get(), 0, nullptr, &p, 0, 0);
        // Отвязываем прежний RTV до привязки входного SRV, чтобы D3D11 не обнулил ресурс при пересечении.
        context->OMSetRenderTargets(0, nullptr, nullptr);
        context->OMSetBlendState(nullptr, nullptr, 0xffffffff);
        context->OMSetDepthStencilState(nullptr, 0);
        context->IASetInputLayout(nullptr);
        context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        context->VSSetShader(vertex.Get(), nullptr, 0);
        ID3D11Buffer* buffer = constants.Get();
        context->PSSetConstantBuffers(0, 1, &buffer);
        ID3D11ShaderResourceView* views[] = { desktop, cursorView.Get() };
        context->PSSetShaderResources(0, 2, views);
        ID3D11SamplerState* sampling = sampler.Get();
        context->PSSetSamplers(0, 1, &sampling);
    }

public:
    GpuTransform(ID3D11Device* d, ID3D11DeviceContext* c, UINT w, UINT h) : device(d), context(c), width(w), height(h) {
        dx(device->CreateVertexShader(g_transformVsShader, sizeof(g_transformVsShader), nullptr, &vertex));
        dx(device->CreatePixelShader(g_transformPsShader, sizeof(g_transformPsShader), nullptr, &pixel));
        dx(device->CreatePixelShader(g_transformPsYShader, sizeof(g_transformPsYShader), nullptr, &pixelY));
        dx(device->CreatePixelShader(g_transformPsUVShader, sizeof(g_transformPsUVShader), nullptr, &pixelUV));
        D3D11_SAMPLER_DESC sample = {};
        sample.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
        sample.AddressU = sample.AddressV = sample.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        sample.MaxLOD = D3D11_FLOAT32_MAX;
        dx(device->CreateSamplerState(&sample, &sampler));
        D3D11_BUFFER_DESC buffer = {};
        buffer.ByteWidth = sizeof(Parameters);
        buffer.Usage = D3D11_USAGE_DEFAULT;
        buffer.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        dx(device->CreateBuffer(&buffer, nullptr, &constants));
    }

    void pointer(IDXGIOutputDuplication* duplication, const DXGI_OUTDUPL_FRAME_INFO& frame) {
        if (frame.LastMouseUpdateTime.QuadPart) {
            position = frame.PointerPosition.Position;
            visible = frame.PointerPosition.Visible != FALSE;
        }
        if (!frame.PointerShapeBufferSize) return;
        std::vector<unsigned char> bytes(frame.PointerShapeBufferSize);
        UINT required = 0;
        DXGI_OUTDUPL_POINTER_SHAPE_INFO received = {};
        dx(duplication->GetFramePointerShape((UINT)bytes.size(), bytes.data(), &required, &received));
        pointerPixels(received, bytes, position, visible);
    }

    void pointerPixels(DXGI_OUTDUPL_POINTER_SHAPE_INFO received, const std::vector<unsigned char>& bytes, POINT point, bool showing) {
        const bool monochrome = received.Type == DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MONOCHROME;
        const UINT newWidth = received.Width;
        const UINT newHeight = monochrome ? received.Height / 2 : received.Height;
        if (!newWidth || !newHeight || newWidth > 1024 || newHeight > 1024)
            throw std::runtime_error("Invalid cursor shape");
        const UINT minPitch = monochrome ? (newWidth + 7) / 8 : newWidth * 4;
        if (received.Pitch < minPitch || bytes.size() < (size_t)received.Pitch * received.Height)
            throw std::runtime_error("Truncated cursor shape");
        std::vector<unsigned char> rgba((size_t)newWidth * newHeight * 4);
        for (UINT y = 0; y < newHeight; y++) {
            for (UINT x = 0; x < newWidth; x++) {
                unsigned char* p = rgba.data() + ((size_t)y * newWidth + x) * 4;
                if (monochrome) {
                    bool a = (bytes[(size_t)y * received.Pitch + x / 8] & (0x80 >> (x % 8))) != 0;
                    bool b = (bytes[(size_t)(y + newHeight) * received.Pitch + x / 8] & (0x80 >> (x % 8))) != 0;
                    p[0] = p[1] = p[2] = b ? 255 : 0;
                    p[3] = a ? 255 : 0;
                } else {
                    const unsigned char* source = bytes.data() + (size_t)y * received.Pitch + x * 4;
                    p[0] = source[2];
                    p[1] = source[1];
                    p[2] = source[0];
                    p[3] = source[3];
                }
            }
        }
        D3D11_TEXTURE2D_DESC desc = {};
        desc.Width = newWidth;
        desc.Height = newHeight;
        desc.MipLevels = desc.ArraySize = 1;
        desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        desc.SampleDesc.Count = 1;
        desc.Usage = D3D11_USAGE_IMMUTABLE;
        desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        D3D11_SUBRESOURCE_DATA data = { rgba.data(), newWidth * 4, 0 };
        ComPtr<ID3D11Texture2D> newCursor;
        ComPtr<ID3D11ShaderResourceView> newCursorView;
        dx(device->CreateTexture2D(&desc, &data, &newCursor));
        dx(device->CreateShaderResourceView(newCursor.Get(), nullptr, &newCursorView));
        cursor = std::move(newCursor);
        cursorView = std::move(newCursorView);
        shape = received;
        position = point;
        visible = showing;
        cursorWidth = newWidth;
        cursorHeight = newHeight;
    }

    ID3D11Texture2D* render(ID3D11ShaderResourceView* desktop, UINT logicalWidth, UINT logicalHeight, DXGI_MODE_ROTATION rotation) {
        ensureBgraTarget();
        preparePass(desktop, logicalWidth, logicalHeight, rotation);
        ID3D11RenderTargetView* destination = targetView.Get();
        context->OMSetRenderTargets(1, &destination, nullptr);
        D3D11_VIEWPORT viewport = { 0, 0, (float)width, (float)height, 0, 1 };
        context->RSSetViewports(1, &viewport);
        context->PSSetShader(pixel.Get(), nullptr, 0);
        context->Draw(3, 0);
        ID3D11ShaderResourceView* empty[2] = {};
        context->PSSetShaderResources(0, 2, empty);
        context->OMSetRenderTargets(0, nullptr, nullptr);
        return target.Get();
    }

    ID3D11Texture2D* renderNv12(ID3D11ShaderResourceView* desktop, UINT logicalWidth, UINT logicalHeight, DXGI_MODE_ROTATION rotation) {
        ensureNv12Target();
        preparePass(desktop, logicalWidth, logicalHeight, rotation);
        ID3D11RenderTargetView* views[] = { yView.Get(), uvView.Get() };
        ID3D11PixelShader* shaders[] = { pixelY.Get(), pixelUV.Get() };
        for (UINT plane = 0; plane < 2; plane++) {
            D3D11_VIEWPORT viewport = { 0, 0, (float)(width >> plane), (float)(height >> plane), 0, 1 };
            context->RSSetViewports(1, &viewport);
            context->OMSetRenderTargets(1, &views[plane], nullptr);
            context->PSSetShader(shaders[plane], nullptr, 0);
            context->Draw(3, 0);
        }
        ID3D11ShaderResourceView* empty[2] = {};
        context->PSSetShaderResources(0, 2, empty);
        context->OMSetRenderTargets(0, nullptr, nullptr);
        return nv12Target.Get();
    }
};
