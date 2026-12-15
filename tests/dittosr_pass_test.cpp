// Unit and D3D11 WARP GPU smoke tests for DittoSrPass (Phase 16C).
#include "dittosr_pass.h"
#include "upscaler_backend.h"

#include <cmath>
#include <cstdio>
#include <cstdint>
#include <cstdlib>
#include <d3d11.h>
#include <vector>
#include <wrl/client.h>

using Microsoft::WRL::ComPtr;

namespace {

bool approx(float a, float b, float eps = 1e-4f) {
    return std::fabs(a - b) <= eps;
}

int testConstantsMath() {
    edpe::DittoSrSettings s{};
    edpe::TemporalFrameInputs inputs{};
    inputs.renderWidth = 1280;
    inputs.renderHeight = 720;
    inputs.outputWidth = 2560;
    inputs.outputHeight = 1440;
    inputs.jitterX = 0.25f;
    inputs.jitterY = -0.125f;
    inputs.motionScaleX = 1.0f;
    inputs.motionScaleY = 1.0f;
    inputs.motionIsLowRes = true;
    inputs.depthInverted = true;
    inputs.colorIsHdr = false;
    inputs.cameraNow.depthB = 0.025f;

    float prevJit[2]{0.0f, 0.0f};
    edpe::DittoSrConstants k{};

    // 2x Super Resolution, default sharpness 0.60 -> CAS skipped (sharpenMode == 2.0f)
    edpe::fillDittoSrConstants(k, s, inputs, /*reset=*/true, /*hasExpo=*/false,
                               /*autoExpo=*/false, /*hasReac=*/true, /*history10=*/true, prevJit);
    if (!approx(k.ratio, 2.0f)) return 1;
    if (!approx(k.frameWeight, 2.0f)) return 2;
    if (!approx(k.mvScale[0], 1.0f / 1280.0f) || !approx(k.mvScale[1], 1.0f / 720.0f)) return 3;
    if (!approx(k.sharpenMode, 2.0f)) return 4;
    if (!approx(k.fusedSharpen, 0.0f)) return 5;
    if (!approx(k.antiShimmer, 0.6f)) return 6;
    if (!approx(k.autoReactive, 0.0f)) return 7; // game reactive mask wins
    if (!approx(k.historySharpen, 0.03f)) return 8;
    if (!approx(k.upBits, static_cast<float>(1 | 2 | 16 | 128))) return 9;

    // 1x Native AA: frameWeight halved (2.0 -> 1.0), width scaled by 0.875
    inputs.renderWidth = 2560;
    inputs.renderHeight = 1440;
    s.sharpness = 0.85f;
    edpe::fillDittoSrConstants(k, s, inputs, /*reset=*/false, /*hasExpo=*/false,
                               /*autoExpo=*/false, /*hasReac=*/false, /*history10=*/true, prevJit);
    if (!approx(k.ratio, 1.0f)) return 10;
    if (!approx(k.frameWeight, 1.0f)) return 11;
    if (!approx(k.width, 0.8f * 0.875f)) return 12;
    if (!approx(k.sharpenMode, 0.0f)) return 13;
    if (!approx(k.fusedSharpen, 1.0f)) return 14;
    if (!approx(k.autoReactive, 0.5f)) return 15;

    // 3x Ultra Performance: shareFar halved, antiShimmer auto = 0.45, fusedSharpen disabled (> 2.55x)
    inputs.renderWidth = 640;
    inputs.renderHeight = 360;
    inputs.outputWidth = 1920;
    inputs.outputHeight = 1080;
    edpe::fillDittoSrConstants(k, s, inputs, /*reset=*/false, /*hasExpo=*/false,
                               /*autoExpo=*/true, /*hasReac=*/false, /*history10=*/false, prevJit);
    if (!approx(k.ratio, 3.0f)) return 16;
    if (!approx(k.shareFar, 0.1f)) return 17;
    if (!approx(k.antiShimmer, 0.45f)) return 18;
    if (!approx(k.historySharpen, 0.05f)) return 19;
    if (!approx(k.fusedSharpen, 0.0f)) return 20;
    if (!approx(k.autoExposure, 1.0f) || !approx(k.hasExposure, 1.0f)) return 21;

    return 0;
}

int testWarpGpuDispatch() {
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> ctx;
    D3D_FEATURE_LEVEL fl{};
    const D3D_FEATURE_LEVEL levels[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0 };
    HRESULT hr = D3D11CreateDevice(
        nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0,
        levels, 2, D3D11_SDK_VERSION,
        &device, &fl, &ctx);
    if (FAILED(hr) || !device || !ctx) {
        std::printf("dittosr_pass_test: WARP unavailable (0x%08X), skipping GPU check\n", static_cast<unsigned>(hr));
        return 0;
    }

    edpe::DittoSrPass pass;
    if (!pass.initialize(device.Get())) {
        std::printf("dittosr_pass_test: initialize failed: %ls\n", pass.lastError());
        return 30;
    }

    auto makeTex2D = [&](UINT w, UINT h, DXGI_FORMAT fmt, UINT bindFlags, const void* initData, UINT pitch,
                         ComPtr<ID3D11Texture2D>& tex, ComPtr<ID3D11ShaderResourceView>* srv) -> bool {
        D3D11_TEXTURE2D_DESC td{};
        td.Width = w;
        td.Height = h;
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = fmt;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = bindFlags;
        D3D11_SUBRESOURCE_DATA sd{};
        sd.pSysMem = initData;
        sd.SysMemPitch = pitch;
        if (FAILED(device->CreateTexture2D(&td, initData ? &sd : nullptr, &tex))) return false;
        if (srv) {
            if (FAILED(device->CreateShaderResourceView(tex.Get(), nullptr, srv->GetAddressOf()))) return false;
        }
        return true;
    };

    auto runCase = [&](UINT rw, UINT rh, UINT ow, UINT oh, int frames) -> int {
        std::vector<uint32_t> colorPixels(rw * rh, 0xFF804020u); // RGBA8 ~(0.125, 0.25, 0.5, 1.0)
        std::vector<float> depthPixels(rw * rh, 0.5f);
        std::vector<uint32_t> mvPixels(rw * rh, 0u); // RG16F zero motion

        ComPtr<ID3D11Texture2D> colorTex, depthTex, mvTex, outTex, readbackTex;
        ComPtr<ID3D11ShaderResourceView> colorSrv, depthSrv, mvSrv;
        if (!makeTex2D(rw, rh, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_SHADER_RESOURCE,
                       colorPixels.data(), rw * 4, colorTex, &colorSrv)) return 31;
        if (!makeTex2D(rw, rh, DXGI_FORMAT_R32_FLOAT, D3D11_BIND_SHADER_RESOURCE,
                       depthPixels.data(), rw * 4, depthTex, &depthSrv)) return 32;
        if (!makeTex2D(rw, rh, DXGI_FORMAT_R16G16_FLOAT, D3D11_BIND_SHADER_RESOURCE,
                       mvPixels.data(), rw * 4, mvTex, &mvSrv)) return 33;
        if (!makeTex2D(ow, oh, DXGI_FORMAT_R8G8B8A8_UNORM,
                       D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS,
                       nullptr, 0, outTex, nullptr)) return 34;

        D3D11_TEXTURE2D_DESC rbd{};
        outTex->GetDesc(&rbd);
        rbd.Usage = D3D11_USAGE_STAGING;
        rbd.BindFlags = 0;
        rbd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        if (FAILED(device->CreateTexture2D(&rbd, nullptr, &readbackTex))) return 35;

        edpe::TemporalFrameInputs in{};
        in.color = colorTex.Get();
        in.colorSrv = colorSrv.Get();
        in.depth = depthTex.Get();
        in.depthSrv = depthSrv.Get();
        in.motionVectors = mvTex.Get();
        in.motionSrv = mvSrv.Get();
        in.renderWidth = rw;
        in.renderHeight = rh;
        in.outputWidth = ow;
        in.outputHeight = oh;
        in.depthInverted = true;
        in.colorIsHdr = false;
        in.motionIsLowRes = true;
        in.frameTimeMs = 16.6f;

        for (int f = 0; f < frames; ++f) {
            in.reset = (f == 0);
            in.jitterX = (f & 1) ? 0.25f : -0.25f;
            in.jitterY = (f & 2) ? 0.25f : -0.25f;
            if (!pass.evaluate(ctx.Get(), in, outTex.Get())) {
                std::printf("dittosr_pass_test: evaluate failed (%ux%u->%ux%u f=%d): %ls\n",
                            rw, rh, ow, oh, f, pass.lastError());
                return 36;
            }
        }

        ctx->CopyResource(readbackTex.Get(), outTex.Get());
        D3D11_MAPPED_SUBRESOURCE map{};
        if (FAILED(ctx->Map(readbackTex.Get(), 0, D3D11_MAP_READ, 0, &map))) return 37;
        const auto* row = static_cast<const uint8_t*>(map.pData) + (oh / 2) * map.RowPitch;
        const uint8_t r = row[(ow / 2) * 4 + 0];
        const uint8_t g = row[(ow / 2) * 4 + 1];
        const uint8_t b = row[(ow / 2) * 4 + 2];
        ctx->Unmap(readbackTex.Get(), 0);

        // Expect close to (0x20=32, 0x40=64, 0x80=128)
        if (std::abs(static_cast<int>(r) - 32) > 8 ||
            std::abs(static_cast<int>(g) - 64) > 8 ||
            std::abs(static_cast<int>(b) - 128) > 8) {
            std::printf("dittosr_pass_test: unexpected center pixel (%u,%u,%u) for %ux%u->%ux%u\n",
                        r, g, b, rw, rh, ow, oh);
            return 38;
        }
        return 0;
    };

    // Case 1: 1x Native AA (exercises fused-motion upscale path)
    if (int rc = runCase(64, 64, 64, 64, 3); rc != 0) return rc;
    // Case 2: 2x Super Resolution with RCAS sharpening (exercises separate motion + sharpen passes)
    edpe::DittoSrSettings rcasSettings{};
    rcasSettings.sharpenMode = 1;
    rcasSettings.sharpness = 0.80f;
    pass.setSettings(rcasSettings);
    if (int rc = runCase(64, 64, 128, 128, 3); rc != 0) return rc;

    pass.shutdown();
    return 0;
}

} // namespace

int main() {
    if (int rc = testConstantsMath(); rc != 0) {
        std::printf("dittosr_pass_test: testConstantsMath failed (%d)\n", rc);
        return rc;
    }
    if (int rc = testWarpGpuDispatch(); rc != 0) {
        std::printf("dittosr_pass_test: testWarpGpuDispatch failed (%d)\n", rc);
        return rc;
    }
    std::printf("dittosr_pass_test: PASS\n");
    return 0;
}
