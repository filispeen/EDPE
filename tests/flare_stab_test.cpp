#include "flare_stab.h"
#include "d3d_compile_flags.h"

#include <d3d11.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace {

constexpr UINT kW = 16;
constexpr UINT kH = 16;

struct FlareDepthParamsCpu {
    UINT texSize[2];
    float jitterPx[2];
    UINT hasHistory;
    float historyWeight;
    UINT useReproj;
    float camMoveDist;
    float rel[12];
    float scales[4];
};
static_assert(sizeof(FlareDepthParamsCpu) == 96, "FlareDepthParamsCpu must be 96 bytes");

struct FlareColorStabParamsCpu {
    UINT texSize[2];
    UINT hasHistory;
    float blendAlpha;
    UINT useReproj;
    float camMoveDist;
    float pad[2];
    float rel[12];
    float scales[4];
};
static_assert(sizeof(FlareColorStabParamsCpu) == 96, "FlareColorStabParamsCpu must be 96 bytes");

bool createTex2D(ID3D11Device* dev, UINT w, UINT h, DXGI_FORMAT fmt, UINT bindFlags,
                 const void* initData, UINT rowPitch,
                 ComPtr<ID3D11Texture2D>& outTex,
                 ComPtr<ID3D11ShaderResourceView>* outSrv = nullptr,
                 ComPtr<ID3D11UnorderedAccessView>* outUav = nullptr) {
    D3D11_TEXTURE2D_DESC td{};
    td.Width = w;
    td.Height = h;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = fmt;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = bindFlags;
    D3D11_SUBRESOURCE_DATA srd{};
    srd.pSysMem = initData;
    srd.SysMemPitch = rowPitch;
    if (FAILED(dev->CreateTexture2D(&td, initData ? &srd : nullptr, &outTex))) return false;
    if (outSrv && FAILED(dev->CreateShaderResourceView(outTex.Get(), nullptr, outSrv->GetAddressOf()))) return false;
    if (outUav && FAILED(dev->CreateUnorderedAccessView(outTex.Get(), nullptr, outUav->GetAddressOf()))) return false;
    return true;
}

template <typename T>
bool readbackTex2D(ID3D11Device* dev, ID3D11DeviceContext* ctx, ID3D11Texture2D* tex,
                   DXGI_FORMAT fmt, UINT w, UINT h, std::vector<T>& out) {
    D3D11_TEXTURE2D_DESC sd{};
    sd.Width = w;
    sd.Height = h;
    sd.MipLevels = 1;
    sd.ArraySize = 1;
    sd.Format = fmt;
    sd.SampleDesc.Count = 1;
    sd.Usage = D3D11_USAGE_STAGING;
    sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ComPtr<ID3D11Texture2D> staging;
    if (FAILED(dev->CreateTexture2D(&sd, nullptr, &staging))) return false;
    ctx->CopyResource(staging.Get(), tex);
    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (FAILED(ctx->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped))) return false;
    out.resize(static_cast<size_t>(w) * h);
    const auto* base = static_cast<const uint8_t*>(mapped.pData);
    for (UINT y = 0; y < h; ++y) {
        std::memcpy(&out[static_cast<size_t>(y) * w], base + static_cast<size_t>(y) * mapped.RowPitch,
                    sizeof(T) * w);
    }
    ctx->Unmap(staging.Get(), 0);
    return true;
}

int testCpuHelpers() {
    if (!edpe::isKnownFlareVsHash(0xEA9C5A11E64E94F0ull) ||
        !edpe::isKnownFlareVsHash(0x94D5C556DFD6D705ull) ||
        !edpe::isKnownFlareVsHash(0x65A104DD004F56B8ull) ||
        !edpe::isKnownFlareVsHash(0x3D05E7CF11AC9BEEull) ||
        !edpe::isKnownFlareVsHash(0x7C7D221D48456CFEull) ||
        !edpe::isKnownFlareVsHash(0xB75A6FF2CA9FA5D6ull) ||
        !edpe::isKnownFlareVsHash(0xDBF16A9F9B1E37C7ull) ||
        edpe::isKnownFlareVsHash(0ull) ||
        edpe::isKnownFlareVsHash(0x123456789ABCDEF0ull)) {
        std::fprintf(stderr, "isKnownFlareVsHash mismatch\n");
        return 1;
    }

    if (!edpe::isKnownFlarePsHash(0x912477AEF6958379ull) ||
        !edpe::isKnownFlarePsHash(0xC514FE6EFBDDBB57ull) ||
        !edpe::isKnownFlarePsHash(0xD56F859BE4781431ull) ||
        !edpe::isKnownFlarePsHash(0xCFABD28247E7DA9Eull) ||
        edpe::isKnownFlarePsHash(0ull) ||
        edpe::isKnownFlarePsHash(0xDEADBEEFCAFEBABEull)) {
        std::fprintf(stderr, "isKnownFlarePsHash mismatch\n");
        return 2;
    }

    if (!edpe::isFlareArtSheetDesc(2048u, 1024u, 97u) ||
        !edpe::isFlareArtSheetDesc(2048u, 1024u, 98u) ||
        !edpe::isFlareArtSheetDesc(2048u, 1024u, 99u) ||
        edpe::isFlareArtSheetDesc(1024u, 1024u, 98u) ||
        edpe::isFlareArtSheetDesc(2048u, 1024u, 28u)) {
        std::fprintf(stderr, "isFlareArtSheetDesc mismatch\n");
        return 3;
    }

    if (!edpe::isFlareDrawShape(6u, 1u) ||
        !edpe::isFlareDrawShape(6u, 15u) ||
        !edpe::isFlareDrawShape(4u, 8u) ||
        edpe::isFlareDrawShape(4u, 1u) ||
        edpe::isFlareDrawShape(3u, 1u) ||
        edpe::isFlareDrawShape(36u, 1u)) {
        std::fprintf(stderr, "isFlareDrawShape mismatch\n");
        return 4;
    }

    edpe::CleanCb0Cache cache;
    cache.record(0x1000u, 10ull, 208u, nullptr);
    const edpe::CleanCb0Entry* e1 = cache.find(0x1000u, 10ull);
    if (!e1 || e1->hasFullBytes || e1->byteWidth != 208u) {
        std::fprintf(stderr, "CleanCb0Cache metadata-only record failed\n");
        return 5;
    }
    if (cache.find(0x1000u, 11ull) != nullptr || cache.find(0x2000u, 10ull) != nullptr) {
        std::fprintf(stderr, "CleanCb0Cache frame/key mismatch\n");
        return 6;
    }

    std::array<float, 52> payload{};
    for (size_t i = 0; i < payload.size(); ++i) payload[i] = static_cast<float>(i) * 0.25f + 1.0f;
    cache.record(0x1000u, 11ull, 208u, payload.data());
    e1 = cache.find(0x1000u, 11ull);
    if (!e1 || !e1->hasFullBytes || std::memcmp(e1->cleanBytes, payload.data(), 208u) != 0) {
        std::fprintf(stderr, "CleanCb0Cache full-bytes record failed\n");
        return 7;
    }

    // Fill remaining 7 slots + 1 extra to verify LRU eviction of oldest key (0x1000u).
    for (uintptr_t k = 1u; k <= 8u; ++k) {
        cache.record(0x2000u + k * 16u, 11ull, 192u, payload.data());
    }
    if (cache.find(0x1000u, 11ull) != nullptr) {
        std::fprintf(stderr, "CleanCb0Cache should have evicted oldest slot\n");
        return 8;
    }
    if (cache.find(0x2000u + 8u * 16u, 11ull) == nullptr) {
        std::fprintf(stderr, "CleanCb0Cache newest slot missing\n");
        return 9;
    }
    cache.invalidate(0x2000u + 8u * 16u);
    if (cache.find(0x2000u + 8u * 16u, 11ull) != nullptr) {
        std::fprintf(stderr, "CleanCb0Cache invalidate failed\n");
        return 10;
    }
    cache.reset();
    if (cache.find(0x2000u + 16u, 11ull) != nullptr) {
        std::fprintf(stderr, "CleanCb0Cache reset failed\n");
        return 11;
    }
    return 0;
}

int testGpuShaders() {
    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ctx;
    D3D_FEATURE_LEVEL fl{};
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0,
                                 D3D11_SDK_VERSION, &dev, &fl, &ctx)) ||
        !dev || !ctx) {
        std::fprintf(stderr, "D3D11CreateDevice WARP failed\n");
        return 20;
    }

    ComPtr<ID3DBlob> depthCsBlob, colorCsBlob, addPsBlob, errBlob;
    if (FAILED(D3DCompile(edpe::kFlareStabilizeDepthCsHlsl, sizeof(edpe::kFlareStabilizeDepthCsHlsl) - 1,
                          nullptr, nullptr, nullptr, "cs_main", "cs_5_0",
                          edpe::d3dCompileOptFlags(), 0, &depthCsBlob, &errBlob)) ||
        FAILED(D3DCompile(edpe::kFlareColorStabCsHlsl, sizeof(edpe::kFlareColorStabCsHlsl) - 1,
                          nullptr, nullptr, nullptr, "cs_main", "cs_5_0",
                          edpe::d3dCompileOptFlags(), 0, &colorCsBlob, &errBlob)) ||
        FAILED(D3DCompile(edpe::kFlareAddCompositePsHlsl, sizeof(edpe::kFlareAddCompositePsHlsl) - 1,
                          nullptr, nullptr, nullptr, "ps_main", "ps_5_0",
                          0, 0, &addPsBlob, &errBlob))) {
        std::fprintf(stderr, "flare HLSL compile failed: %s\n",
                     errBlob ? static_cast<const char*>(errBlob->GetBufferPointer()) : "");
        return 21;
    }

    ComPtr<ID3D11ComputeShader> depthCs, colorCs;
    ComPtr<ID3D11PixelShader> addPs;
    if (FAILED(dev->CreateComputeShader(depthCsBlob->GetBufferPointer(), depthCsBlob->GetBufferSize(), nullptr, &depthCs)) ||
        FAILED(dev->CreateComputeShader(colorCsBlob->GetBufferPointer(), colorCsBlob->GetBufferSize(), nullptr, &colorCs)) ||
        FAILED(dev->CreatePixelShader(addPsBlob->GetBufferPointer(), addPsBlob->GetBufferSize(), nullptr, &addPs))) {
        std::fprintf(stderr, "CreateShader failed\n");
        return 22;
    }

    D3D11_BUFFER_DESC cbd{};
    cbd.ByteWidth = 96;
    cbd.Usage = D3D11_USAGE_DEFAULT;
    cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    ComPtr<ID3D11Buffer> depthCb, colorCb;
    if (FAILED(dev->CreateBuffer(&cbd, nullptr, &depthCb)) ||
        FAILED(dev->CreateBuffer(&cbd, nullptr, &colorCb))) {
        return 23;
    }

    D3D11_SAMPLER_DESC sd{};
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sd.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.MaxLOD = D3D11_FLOAT32_MAX;
    ComPtr<ID3D11SamplerState> smp;
    if (FAILED(dev->CreateSamplerState(&sd, &smp))) return 24;

    // 1) Depth stabilization across a static silhouette edge (20.0 left, 40.0 right).
    std::vector<float> rawDepthData(kW * kH, 40.0f);
    for (UINT y = 0; y < kH; ++y) {
        for (UINT x = 0; x < 8; ++x) {
            rawDepthData[y * kW + x] = 20.0f;
        }
    }
    ComPtr<ID3D11Texture2D> rawDepthTex, occDepthTex, depthHistTex[2];
    ComPtr<ID3D11ShaderResourceView> rawDepthSrv, occDepthSrv, depthHistSrv[2];
    ComPtr<ID3D11UnorderedAccessView> depthHistUav[2];
    if (!createTex2D(dev.Get(), kW, kH, DXGI_FORMAT_R32_FLOAT, D3D11_BIND_SHADER_RESOURCE,
                     rawDepthData.data(), kW * sizeof(float), rawDepthTex, &rawDepthSrv) ||
        !createTex2D(dev.Get(), kW, kH, DXGI_FORMAT_R32_FLOAT,
                     D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS,
                     nullptr, 0, depthHistTex[0], &depthHistSrv[0], &depthHistUav[0]) ||
        !createTex2D(dev.Get(), kW, kH, DXGI_FORMAT_R32_FLOAT,
                     D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS,
                     nullptr, 0, depthHistTex[1], &depthHistSrv[1], &depthHistUav[1])) {
        return 25;
    }

    auto dispatchDepth = [&](ID3D11ShaderResourceView* currSrv, int prevIdx, int curIdx,
                             float jx, bool hasHistory, float weight) {
        FlareDepthParamsCpu p{};
        p.texSize[0] = kW;
        p.texSize[1] = kH;
        p.jitterPx[0] = jx;
        p.jitterPx[1] = 0.0f;
        p.hasHistory = hasHistory ? 1u : 0u;
        p.historyWeight = weight;
        p.useReproj = 0u;
        ctx->UpdateSubresource(depthCb.Get(), 0, nullptr, &p, 0, 0);
        ID3D11ShaderResourceView* srvs[2] = {currSrv, depthHistSrv[prevIdx].Get()};
        ID3D11UnorderedAccessView* uav = depthHistUav[curIdx].Get();
        ID3D11Buffer* cb = depthCb.Get();
        ID3D11SamplerState* smps = smp.Get();
        ctx->CSSetShader(depthCs.Get(), nullptr, 0);
        ctx->CSSetConstantBuffers(0, 1, &cb);
        ctx->CSSetSamplers(0, 1, &smps);
        ctx->CSSetShaderResources(0, 2, srvs);
        ctx->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
        ctx->Dispatch(1, 1, 1);
        ID3D11ShaderResourceView* nullSrvs[2]{};
        ID3D11UnorderedAccessView* nullUav = nullptr;
        ctx->CSSetShaderResources(0, 2, nullSrvs);
        ctx->CSSetUnorderedAccessViews(0, 1, &nullUav, nullptr);
    };

    int dIdx = 0;
    std::vector<float> edgeSamples;
    for (int frame = 0; frame < 12; ++frame) {
        const int prevIdx = dIdx;
        const int curIdx = prevIdx ^ 1;
        dIdx = curIdx;
        // On pixel x=7, jx=+0.55 rounds to x=8 (40.0) and jx=-0.45 rounds to x=7 (20.0).
        const float jx = (frame % 2 == 0) ? 0.55f : -0.45f;
        dispatchDepth(rawDepthSrv.Get(), prevIdx, curIdx, jx, frame > 0, 0.90f);
        if (frame >= 8) {
            std::vector<float> rb;
            if (!readbackTex2D(dev.Get(), ctx.Get(), depthHistTex[curIdx].Get(), DXGI_FORMAT_R32_FLOAT, kW, kH, rb)) {
                return 26;
            }
            edgeSamples.push_back(rb[8 * kW + 7]);
        }
    }
    const auto [minIt, maxIt] = std::minmax_element(edgeSamples.begin(), edgeSamples.end());
    const float edgeSwing = *maxIt - *minIt;
    if (edgeSwing >= 3.0f) {
        std::fprintf(stderr, "silhouette depth edge strobed too much: swing=%.3f\n", edgeSwing);
        return 27;
    }

    // Moving occluder: whole 3x3 neighborhood drops to 5.0 -> must snap immediately.
    std::vector<float> occData(kW * kH, 5.0f);
    if (!createTex2D(dev.Get(), kW, kH, DXGI_FORMAT_R32_FLOAT, D3D11_BIND_SHADER_RESOURCE,
                     occData.data(), kW * sizeof(float), occDepthTex, &occDepthSrv)) {
        return 28;
    }
    {
        const int prevIdx = dIdx;
        const int curIdx = prevIdx ^ 1;
        dIdx = curIdx;
        dispatchDepth(occDepthSrv.Get(), prevIdx, curIdx, 0.0f, true, 0.90f);
        std::vector<float> rb;
        if (!readbackTex2D(dev.Get(), ctx.Get(), depthHistTex[curIdx].Get(), DXGI_FORMAT_R32_FLOAT, kW, kH, rb)) {
            return 29;
        }
        if (std::fabs(rb[8 * kW + 7] - 5.0f) > 0.05f) {
            std::fprintf(stderr, "moving occluder failed to snap: got=%.3f\n", rb[8 * kW + 7]);
            return 30;
        }
    }

    // 2) Color stabilization: uniform on/off flare pulse with steady depth must damp smoothly.
    struct Half4 { uint16_t x, y, z, w; };
    auto floatToHalf = [](float f) -> uint16_t {
        uint32_t u = 0;
        std::memcpy(&u, &f, sizeof(u));
        const uint32_t sign = (u >> 16) & 0x8000u;
        const int exp = static_cast<int>((u >> 23) & 0xFFu) - 127 + 15;
        const uint32_t mant = u & 0x7FFFFFu;
        if (exp <= 0) return static_cast<uint16_t>(sign);
        if (exp >= 31) return static_cast<uint16_t>(sign | 0x7C00u);
        return static_cast<uint16_t>(sign | (static_cast<uint32_t>(exp) << 10) | (mant >> 13));
    };
    auto halfToFloat = [](uint16_t h) -> float {
        const uint32_t sign = static_cast<uint32_t>(h & 0x8000u) << 16;
        const uint32_t exp = (h >> 10) & 0x1Fu;
        const uint32_t mant = h & 0x3FFu;
        uint32_t u = 0;
        if (exp == 0) {
            u = sign;
        } else if (exp == 31) {
            u = sign | 0x7F800000u | (mant << 13);
        } else {
            u = sign | ((exp + 112u) << 23) | (mant << 13);
        }
        float f = 0.0f;
        std::memcpy(&f, &u, sizeof(f));
        return f;
    };
    auto makeRgba16f = [&](float r, float g, float b, float a) {
        std::vector<Half4> data(kW * kH, Half4{floatToHalf(r), floatToHalf(g), floatToHalf(b), floatToHalf(a)});
        return data;
    };

    std::vector<float> steadyDepth(kW * kH, 30.0f);
    std::vector<float> jumpDepth(kW * kH, 5.0f);
    ComPtr<ID3D11Texture2D> cSteadyDepthTex, cJumpDepthTex, flareOnTex, flareOffTex, flareMidTex, colorHistTex[2];
    ComPtr<ID3D11ShaderResourceView> cSteadyDepthSrv, cJumpDepthSrv, flareOnSrv, flareOffSrv, flareMidSrv, colorHistSrv[2];
    ComPtr<ID3D11UnorderedAccessView> colorHistUav[2];

    const auto onPixels = makeRgba16f(1.0f, 1.0f, 1.0f, 1.0f);
    const auto offPixels = makeRgba16f(0.0f, 0.0f, 0.0f, 1.0f);
    const auto midPixels = makeRgba16f(0.75f, 0.50f, 0.25f, 1.0f);
    if (!createTex2D(dev.Get(), kW, kH, DXGI_FORMAT_R32_FLOAT, D3D11_BIND_SHADER_RESOURCE,
                     steadyDepth.data(), kW * sizeof(float), cSteadyDepthTex, &cSteadyDepthSrv) ||
        !createTex2D(dev.Get(), kW, kH, DXGI_FORMAT_R32_FLOAT, D3D11_BIND_SHADER_RESOURCE,
                     jumpDepth.data(), kW * sizeof(float), cJumpDepthTex, &cJumpDepthSrv) ||
        !createTex2D(dev.Get(), kW, kH, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D11_BIND_SHADER_RESOURCE,
                     onPixels.data(), kW * sizeof(Half4), flareOnTex, &flareOnSrv) ||
        !createTex2D(dev.Get(), kW, kH, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D11_BIND_SHADER_RESOURCE,
                     offPixels.data(), kW * sizeof(Half4), flareOffTex, &flareOffSrv) ||
        !createTex2D(dev.Get(), kW, kH, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D11_BIND_SHADER_RESOURCE,
                     midPixels.data(), kW * sizeof(Half4), flareMidTex, &flareMidSrv) ||
        !createTex2D(dev.Get(), kW, kH, DXGI_FORMAT_R16G16B16A16_FLOAT,
                     D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS,
                     nullptr, 0, colorHistTex[0], &colorHistSrv[0], &colorHistUav[0]) ||
        !createTex2D(dev.Get(), kW, kH, DXGI_FORMAT_R16G16B16A16_FLOAT,
                     D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS,
                     nullptr, 0, colorHistTex[1], &colorHistSrv[1], &colorHistUav[1])) {
        return 31;
    }

    auto dispatchColor = [&](ID3D11ShaderResourceView* currFlare, int prevIdx, int curIdx,
                             ID3D11ShaderResourceView* currDepth, ID3D11ShaderResourceView* prevDepth,
                             bool hasHistory, float blendAlpha) {
        FlareColorStabParamsCpu p{};
        p.texSize[0] = kW;
        p.texSize[1] = kH;
        p.hasHistory = hasHistory ? 1u : 0u;
        p.blendAlpha = blendAlpha;
        p.useReproj = 0u;
        ctx->UpdateSubresource(colorCb.Get(), 0, nullptr, &p, 0, 0);
        ID3D11ShaderResourceView* srvs[4] = {currFlare, colorHistSrv[prevIdx].Get(), currDepth, prevDepth};
        ID3D11UnorderedAccessView* uav = colorHistUav[curIdx].Get();
        ID3D11Buffer* cb = colorCb.Get();
        ID3D11SamplerState* smps = smp.Get();
        ctx->CSSetShader(colorCs.Get(), nullptr, 0);
        ctx->CSSetConstantBuffers(0, 1, &cb);
        ctx->CSSetSamplers(0, 1, &smps);
        ctx->CSSetShaderResources(0, 4, srvs);
        ctx->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
        ctx->Dispatch(1, 1, 1);
        ID3D11ShaderResourceView* nullSrvs[4]{};
        ID3D11UnorderedAccessView* nullUav = nullptr;
        ctx->CSSetShaderResources(0, 4, nullSrvs);
        ctx->CSSetUnorderedAccessViews(0, 1, &nullUav, nullptr);
    };

    int cIdx = 0;
    float f10 = 0.0f;
    float f11 = 0.0f;
    for (int frame = 0; frame < 12; ++frame) {
        const int prevIdx = cIdx;
        const int curIdx = prevIdx ^ 1;
        cIdx = curIdx;
        ID3D11ShaderResourceView* currSrv = (frame % 2 == 0) ? flareOnSrv.Get() : flareOffSrv.Get();
        dispatchColor(currSrv, prevIdx, curIdx, cSteadyDepthSrv.Get(), cSteadyDepthSrv.Get(),
                      frame > 0, (frame > 0) ? 0.20f : 1.0f);
        if (frame == 10 || frame == 11) {
            std::vector<Half4> rb;
            if (!readbackTex2D(dev.Get(), ctx.Get(), colorHistTex[curIdx].Get(), DXGI_FORMAT_R16G16B16A16_FLOAT, kW, kH, rb)) {
                return 32;
            }
            const float val = halfToFloat(rb[8 * kW + 8].x);
            if (frame == 10) f10 = val;
            else f11 = val;
        }
    }
    if (f11 <= 0.30f || std::fabs(f10 - f11) >= 0.25f) {
        std::fprintf(stderr, "color stabilization did not damp uniform strobe: f10=%.3f f11=%.3f\n", f10, f11);
        return 33;
    }

    // Depth discontinuity must snap immediately to curr (0.0).
    {
        const int prevIdx = cIdx;
        const int curIdx = prevIdx ^ 1;
        cIdx = curIdx;
        dispatchColor(flareOffSrv.Get(), prevIdx, curIdx, cJumpDepthSrv.Get(), cSteadyDepthSrv.Get(), true, 0.20f);
        std::vector<Half4> rb;
        if (!readbackTex2D(dev.Get(), ctx.Get(), colorHistTex[curIdx].Get(), DXGI_FORMAT_R16G16B16A16_FLOAT, kW, kH, rb)) {
            return 34;
        }
        const float val = halfToFloat(rb[8 * kW + 8].x);
        if (std::fabs(val) > 0.01f) {
            std::fprintf(stderr, "color depth discontinuity did not snap: got=%.3f\n", val);
            return 35;
        }
    }

    // Camera motion (hasHistory = 0, blendAlpha = 1.0) must pass through curr verbatim.
    {
        const int prevIdx = cIdx;
        const int curIdx = prevIdx ^ 1;
        cIdx = curIdx;
        dispatchColor(flareMidSrv.Get(), prevIdx, curIdx, cSteadyDepthSrv.Get(), cSteadyDepthSrv.Get(), false, 1.0f);
        std::vector<Half4> rb;
        if (!readbackTex2D(dev.Get(), ctx.Get(), colorHistTex[curIdx].Get(), DXGI_FORMAT_R16G16B16A16_FLOAT, kW, kH, rb)) {
            return 36;
        }
        const float r = halfToFloat(rb[8 * kW + 8].x);
        const float g = halfToFloat(rb[8 * kW + 8].y);
        const float b = halfToFloat(rb[8 * kW + 8].z);
        if (std::fabs(r - 0.75f) > 0.01f || std::fabs(g - 0.50f) > 0.01f || std::fabs(b - 0.25f) > 0.01f) {
            std::fprintf(stderr, "color passthrough mismatch: (%.3f, %.3f, %.3f)\n", r, g, b);
            return 37;
        }
    }

    return 0;
}

} // namespace

int main() {
    if (const int cpuRc = testCpuHelpers(); cpuRc != 0) {
        return cpuRc;
    }
    if (const int gpuRc = testGpuShaders(); gpuRc != 0) {
        return gpuRc;
    }
    std::printf("flare_stab_test: PASS\n");
    return 0;
}
