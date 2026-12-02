#include "linear_blit_pass.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <d3d11.h>
#include <vector>
#include <wrl/client.h>

using Microsoft::WRL::ComPtr;

namespace {

constexpr uint32_t packRgba(uint8_t r, uint8_t g, uint8_t b, uint8_t a = 255u) {
    return static_cast<uint32_t>(r) |
           (static_cast<uint32_t>(g) << 8) |
           (static_cast<uint32_t>(b) << 16) |
           (static_cast<uint32_t>(a) << 24);
}

uint16_t floatToHalf(float value) {
    uint32_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    const uint32_t sign = (bits >> 16) & 0x8000u;
    int exp = static_cast<int>((bits >> 23) & 0xFFu) - 127 + 15;
    uint32_t mant = bits & 0x7FFFFFu;
    if (exp <= 0) {
        return static_cast<uint16_t>(sign);
    }
    if (exp >= 31) {
        return static_cast<uint16_t>(sign | 0x7C00u);
    }
    return static_cast<uint16_t>(sign | (static_cast<uint32_t>(exp) << 10) | (mant >> 13));
}

bool readRgba8Texture(ID3D11Device* device,
                      ID3D11DeviceContext* context,
                      ID3D11Texture2D* tex,
                      UINT width,
                      UINT height,
                      std::vector<uint32_t>& outPixels) {
    D3D11_TEXTURE2D_DESC desc{};
    tex->GetDesc(&desc);
    if (desc.Width != width || desc.Height != height) return false;

    D3D11_TEXTURE2D_DESC stagingDesc = desc;
    stagingDesc.Usage = D3D11_USAGE_STAGING;
    stagingDesc.BindFlags = 0;
    stagingDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    stagingDesc.MiscFlags = 0;

    ComPtr<ID3D11Texture2D> staging;
    if (FAILED(device->CreateTexture2D(&stagingDesc, nullptr, &staging)) || !staging) {
        return false;
    }
    context->CopyResource(staging.Get(), tex);

    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (FAILED(context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped)) || !mapped.pData) {
        return false;
    }
    outPixels.resize(static_cast<size_t>(width) * height);
    const auto* base = static_cast<const uint8_t*>(mapped.pData);
    for (UINT y = 0; y < height; ++y) {
        const auto* row = reinterpret_cast<const uint32_t*>(base + y * mapped.RowPitch);
        std::copy(row, row + width, outPixels.data() + static_cast<size_t>(y) * width);
    }
    context->Unmap(staging.Get(), 0);
    return true;
}

} // namespace

int main() {
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_0;
    HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, &fl, 1,
                                   D3D11_SDK_VERSION, &device, nullptr, &context);
    if (FAILED(hr)) {
        hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, &fl, 1,
                               D3D11_SDK_VERSION, &device, nullptr, &context);
    }
    if (FAILED(hr) || !device || !context) {
        return 1;
    }

    edpe::LinearBlitPass pass;
    if (!pass.initialize(device.Get()) || !pass.isInitialized()) {
        return 2;
    }

    // Test 1: Upscale blit 4x4 -> 8x8 + quadrant colors + caller context restoration
    {
        std::vector<uint32_t> srcPixels(4u * 4u, 0);
        for (UINT y = 0; y < 4; ++y) {
            for (UINT x = 0; x < 4; ++x) {
                uint32_t c = packRgba(255, 255, 255);
                if (y < 2 && x < 2) c = packRgba(255, 0, 0);       // Top-left: Red
                else if (y < 2 && x >= 2) c = packRgba(0, 255, 0); // Top-right: Green
                else if (y >= 2 && x < 2) c = packRgba(0, 0, 255); // Bottom-left: Blue
                srcPixels[y * 4 + x] = c;
            }
        }

        D3D11_TEXTURE2D_DESC srcDesc{};
        srcDesc.Width = 4;
        srcDesc.Height = 4;
        srcDesc.MipLevels = 1;
        srcDesc.ArraySize = 1;
        srcDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        srcDesc.SampleDesc.Count = 1;
        srcDesc.Usage = D3D11_USAGE_DEFAULT;
        srcDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        D3D11_SUBRESOURCE_DATA init{srcPixels.data(), 4 * 4, 0};

        D3D11_TEXTURE2D_DESC dstDesc = srcDesc;
        dstDesc.Width = 8;
        dstDesc.Height = 8;
        dstDesc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;

        ComPtr<ID3D11Texture2D> srcTex, dstTex;
        ComPtr<ID3D11ShaderResourceView> srcSrv;
        ComPtr<ID3D11RenderTargetView> dstRtv;
        if (FAILED(device->CreateTexture2D(&srcDesc, &init, &srcTex)) ||
            FAILED(device->CreateShaderResourceView(srcTex.Get(), nullptr, &srcSrv)) ||
            FAILED(device->CreateTexture2D(&dstDesc, nullptr, &dstTex)) ||
            FAILED(device->CreateRenderTargetView(dstTex.Get(), nullptr, &dstRtv))) {
            return 3;
        }

        const D3D11_VIEWPORT priorVp{1.0f, 2.0f, 3.0f, 4.0f, 0.0f, 1.0f};
        context->RSSetViewports(1, &priorVp);
        context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_LINELIST);

        if (!pass.blit(context.Get(), srcSrv.Get(), dstRtv.Get(), 8, 8, /*callerRestoresState=*/false)) {
            return 4;
        }

        D3D11_PRIMITIVE_TOPOLOGY topo = D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;
        context->IAGetPrimitiveTopology(&topo);
        UINT vpCount = 1;
        D3D11_VIEWPORT gotVp{};
        context->RSGetViewports(&vpCount, &gotVp);
        if (topo != D3D11_PRIMITIVE_TOPOLOGY_LINELIST ||
            vpCount != 1 || std::fabs(gotVp.Width - 3.0f) > 1e-4f || std::fabs(gotVp.TopLeftX - 1.0f) > 1e-4f) {
            return 5;
        }

        std::vector<uint32_t> outPixels;
        if (!readRgba8Texture(device.Get(), context.Get(), dstTex.Get(), 8, 8, outPixels)) {
            return 6;
        }
        // Check interior corners of each 4x4 quadrant (no bilinear bleed at outer corners)
        if (outPixels[0 * 8 + 0] != packRgba(255, 0, 0)) return 7;
        if (outPixels[0 * 8 + 7] != packRgba(0, 255, 0)) return 8;
        if (outPixels[7 * 8 + 0] != packRgba(0, 0, 255)) return 9;
        if (outPixels[7 * 8 + 7] != packRgba(255, 255, 255)) return 10;
    }

    // Test 2: Downscale blit 8x8 -> 4x4 (DSR case)
    {
        std::vector<uint32_t> srcPixels(8u * 8u, packRgba(40, 120, 200));
        D3D11_TEXTURE2D_DESC srcDesc{};
        srcDesc.Width = 8;
        srcDesc.Height = 8;
        srcDesc.MipLevels = 1;
        srcDesc.ArraySize = 1;
        srcDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        srcDesc.SampleDesc.Count = 1;
        srcDesc.Usage = D3D11_USAGE_DEFAULT;
        srcDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        D3D11_SUBRESOURCE_DATA init{srcPixels.data(), 8 * 4, 0};

        D3D11_TEXTURE2D_DESC dstDesc = srcDesc;
        dstDesc.Width = 4;
        dstDesc.Height = 4;
        dstDesc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;

        ComPtr<ID3D11Texture2D> srcTex, dstTex;
        ComPtr<ID3D11ShaderResourceView> srcSrv;
        ComPtr<ID3D11RenderTargetView> dstRtv;
        if (FAILED(device->CreateTexture2D(&srcDesc, &init, &srcTex)) ||
            FAILED(device->CreateShaderResourceView(srcTex.Get(), nullptr, &srcSrv)) ||
            FAILED(device->CreateTexture2D(&dstDesc, nullptr, &dstTex)) ||
            FAILED(device->CreateRenderTargetView(dstTex.Get(), nullptr, &dstRtv))) {
            return 11;
        }
        if (!pass.blit(context.Get(), srcSrv.Get(), dstRtv.Get(), 4, 4, true)) {
            return 12;
        }
        std::vector<uint32_t> outPixels;
        if (!readRgba8Texture(device.Get(), context.Get(), dstTex.Get(), 4, 4, outPixels)) {
            return 13;
        }
        for (uint32_t px : outPixels) {
            if (px != packRgba(40, 120, 200)) return 14;
        }
    }

    // Test 3: R16G16B16A16_FLOAT source -> R8G8B8A8_UNORM destination (TAA zero-copy case)
    {
        const uint16_t r = floatToHalf(0.5f);
        const uint16_t g = floatToHalf(0.25f);
        const uint16_t b = floatToHalf(0.75f);
        const uint16_t a = floatToHalf(1.0f);
        std::vector<uint16_t> srcHalf(4u * 4u * 4u);
        for (size_t i = 0; i < 4u * 4u; ++i) {
            srcHalf[i * 4 + 0] = r;
            srcHalf[i * 4 + 1] = g;
            srcHalf[i * 4 + 2] = b;
            srcHalf[i * 4 + 3] = a;
        }

        D3D11_TEXTURE2D_DESC srcDesc{};
        srcDesc.Width = 4;
        srcDesc.Height = 4;
        srcDesc.MipLevels = 1;
        srcDesc.ArraySize = 1;
        srcDesc.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
        srcDesc.SampleDesc.Count = 1;
        srcDesc.Usage = D3D11_USAGE_DEFAULT;
        srcDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        D3D11_SUBRESOURCE_DATA init{srcHalf.data(), 4 * 8, 0};

        D3D11_TEXTURE2D_DESC dstDesc = srcDesc;
        dstDesc.Width = 8;
        dstDesc.Height = 8;
        dstDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        dstDesc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;

        ComPtr<ID3D11Texture2D> srcTex, dstTex;
        ComPtr<ID3D11ShaderResourceView> srcSrv;
        ComPtr<ID3D11RenderTargetView> dstRtv;
        if (FAILED(device->CreateTexture2D(&srcDesc, &init, &srcTex)) ||
            FAILED(device->CreateShaderResourceView(srcTex.Get(), nullptr, &srcSrv)) ||
            FAILED(device->CreateTexture2D(&dstDesc, nullptr, &dstTex)) ||
            FAILED(device->CreateRenderTargetView(dstTex.Get(), nullptr, &dstRtv))) {
            return 15;
        }
        if (!pass.blit(context.Get(), srcSrv.Get(), dstRtv.Get(), 8, 8, true)) {
            return 16;
        }
        std::vector<uint32_t> outPixels;
        if (!readRgba8Texture(device.Get(), context.Get(), dstTex.Get(), 8, 8, outPixels)) {
            return 17;
        }
        const uint32_t sample = outPixels[0];
        const int dr = std::abs(static_cast<int>(sample & 0xFFu) - 128);
        const int dg = std::abs(static_cast<int>((sample >> 8) & 0xFFu) - 64);
        const int db = std::abs(static_cast<int>((sample >> 16) & 0xFFu) - 191);
        if (dr > 2 || dg > 2 || db > 2) {
            return 18;
        }
    }

    return 0;
}
