#include "dxbc_skin_clone.h"

#include <d3d11.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace {

struct alignas(16) BoneMatrix3x4 {
    float row0[4];
    float row1[4];
    float row2[4];
};
static_assert(sizeof(BoneMatrix3x4) == 48u, "float3x4 must be 48 bytes");

struct SkinnedVertex {
    float pos[3];
    uint32_t indices[4];
    float weights[4];
};

struct alignas(16) PerFrameCb {
    float viewProj[16];
};

BoneMatrix3x4 makeBone(float angleRad, float tx, float ty, float tz) {
    const float c = std::cos(angleRad);
    const float s = std::sin(angleRad);
    BoneMatrix3x4 m{};
    m.row0[0] =  c; m.row0[1] = -s; m.row0[2] = 0.0f; m.row0[3] = tx;
    m.row1[0] =  s; m.row1[1] =  c; m.row1[2] = 0.0f; m.row1[3] = ty;
    m.row2[0] = 0.0f; m.row2[1] = 0.0f; m.row2[2] = 1.0f; m.row2[3] = tz;
    return m;
}

bool createBoneBuffer(ID3D11Device* device,
                      const std::vector<BoneMatrix3x4>& bones,
                      ComPtr<ID3D11Buffer>& outBuf,
                      ComPtr<ID3D11ShaderResourceView>& outSrv) {
    D3D11_BUFFER_DESC bd{};
    bd.ByteWidth = static_cast<UINT>(bones.size() * sizeof(BoneMatrix3x4));
    bd.Usage = D3D11_USAGE_IMMUTABLE;
    bd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
    bd.StructureByteStride = sizeof(BoneMatrix3x4);

    D3D11_SUBRESOURCE_DATA init{};
    init.pSysMem = bones.data();
    if (FAILED(device->CreateBuffer(&bd, &init, &outBuf))) return false;

    D3D11_SHADER_RESOURCE_VIEW_DESC srvd{};
    srvd.Format = DXGI_FORMAT_UNKNOWN;
    srvd.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
    srvd.Buffer.FirstElement = 0u;
    srvd.Buffer.NumElements = static_cast<UINT>(bones.size());
    return SUCCEEDED(device->CreateShaderResourceView(outBuf.Get(), &srvd, &outSrv));
}

} // namespace

int main() {
    const char* vsSource = R"HLSL(
        struct BoneMat {
            float4 r0;
            float4 r1;
            float4 r2;
        };
        StructuredBuffer<BoneMat> g_Bones : register(t38);
        cbuffer PerFrame : register(b0) {
            row_major float4x4 g_ViewProj;
        };
        struct VSIn {
            float3 pos : POSITION;
            uint4  idx : BLENDINDICES;
            float4 wgt : BLENDWEIGHT;
        };
        struct VSOut {
            float4 svPos : SV_Position;
        };
        VSOut main(VSIn v) {
            float3 skinned = float3(0.0, 0.0, 0.0);
            [unroll]
            for (int i = 0; i < 4; ++i) {
                BoneMat m = g_Bones[v.idx[i]];
                float4 p4 = float4(v.pos, 1.0);
                float3 p = float3(dot(m.r0, p4), dot(m.r1, p4), dot(m.r2, p4));
                skinned += p * v.wgt[i];
            }
            VSOut o;
            o.svPos = mul(float4(skinned, 1.0), g_ViewProj);
            return o;
        }
    )HLSL";

    const char* psSource = R"HLSL(
        struct PSIn {
            float4 svPos     : SV_Position;
            float4 skinDelta : EDPE_SKIN_DELTA;
        };
        float4 main(PSIn i) : SV_Target {
            return float4(i.skinDelta.xyz, 1.0);
        }
    )HLSL";

    ComPtr<ID3DBlob> vsBlob, psBlob, errBlob;
    if (FAILED(D3DCompile(vsSource, std::strlen(vsSource), nullptr, nullptr, nullptr,
                          "main", "vs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &vsBlob, &errBlob))) {
        std::fprintf(stderr, "FAIL: D3DCompile VS failed\n");
        return 1;
    }
    if (FAILED(D3DCompile(psSource, std::strlen(psSource), nullptr, nullptr, nullptr,
                          "main", "ps_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &psBlob, &errBlob))) {
        std::fprintf(stderr, "FAIL: D3DCompile PS failed\n");
        return 2;
    }

    edpe::SkinCloneConfig cfg{};
    edpe::SkinCloneResult cloned{};
    const std::span<const uint8_t> vsSpan(
        static_cast<const uint8_t*>(vsBlob->GetBufferPointer()),
        vsBlob->GetBufferSize());
    if (edpe::cloneSkinningVertexShader(vsSpan, cfg, cloned) != edpe::CloneStatus::Ok) {
        std::fprintf(stderr, "FAIL: cloneSkinningVertexShader failed: %s (%s)\n",
                     edpe::cloneStatusName(cloned.status), cloned.diagnostic.c_str());
        return 3;
    }

    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    D3D_FEATURE_LEVEL level{};
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0,
                                 nullptr, 0, D3D11_SDK_VERSION, &device, &level, &context))) {
        std::fprintf(stderr, "FAIL: D3D11CreateDevice(WARP) failed\n");
        return 4;
    }

    ComPtr<ID3D11VertexShader> clonedVs;
    ComPtr<ID3D11PixelShader> ps;
    if (FAILED(device->CreateVertexShader(cloned.clonedDxbc.data(), cloned.clonedDxbc.size(), nullptr, &clonedVs))) {
        std::fprintf(stderr, "FAIL: CreateVertexShader rejected cloned DXBC\n");
        return 5;
    }
    if (FAILED(device->CreatePixelShader(psBlob->GetBufferPointer(), psBlob->GetBufferSize(), nullptr, &ps))) {
        std::fprintf(stderr, "FAIL: CreatePixelShader failed\n");
        return 6;
    }

    const D3D11_INPUT_ELEMENT_DESC layoutDesc[] = {
        {"POSITION",     0, DXGI_FORMAT_R32G32B32_FLOAT,    0,  0, D3D11_INPUT_PER_VERTEX_DATA, 0},
        {"BLENDINDICES", 0, DXGI_FORMAT_R32G32B32A32_UINT,  0, 12, D3D11_INPUT_PER_VERTEX_DATA, 0},
        {"BLENDWEIGHT",  0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 28, D3D11_INPUT_PER_VERTEX_DATA, 0},
    };
    ComPtr<ID3D11InputLayout> inputLayout;
    if (FAILED(device->CreateInputLayout(layoutDesc, 3u,
                                         cloned.clonedDxbc.data(), cloned.clonedDxbc.size(),
                                         &inputLayout))) {
        std::fprintf(stderr, "FAIL: CreateInputLayout failed\n");
        return 7;
    }

    // Large quad guaranteed to cover the entire 16x16 render target even under bone rotation.
    const SkinnedVertex verts[6] = {
        {{-4.0f, -4.0f, 0.25f}, {0, 1, 2, 3}, {0.40f, 0.30f, 0.20f, 0.10f}},
        {{-4.0f,  4.0f, 0.25f}, {0, 1, 2, 3}, {0.25f, 0.25f, 0.25f, 0.25f}},
        {{ 4.0f,  4.0f, 0.25f}, {0, 1, 2, 3}, {0.10f, 0.20f, 0.30f, 0.40f}},
        {{-4.0f, -4.0f, 0.25f}, {0, 1, 2, 3}, {0.40f, 0.30f, 0.20f, 0.10f}},
        {{ 4.0f,  4.0f, 0.25f}, {0, 1, 2, 3}, {0.10f, 0.20f, 0.30f, 0.40f}},
        {{ 4.0f, -4.0f, 0.25f}, {0, 1, 2, 3}, {0.35f, 0.15f, 0.35f, 0.15f}},
    };
    D3D11_BUFFER_DESC vbd{};
    vbd.ByteWidth = sizeof(verts);
    vbd.Usage = D3D11_USAGE_IMMUTABLE;
    vbd.BindFlags = D3D11_BIND_VERTEX_BUFFER;
    D3D11_SUBRESOURCE_DATA vbInit{verts, 0, 0};
    ComPtr<ID3D11Buffer> vb;
    if (FAILED(device->CreateBuffer(&vbd, &vbInit, &vb))) return 8;

    // Non-identity ViewProj (scales Z by 0.5 and offsets Z by 0.25) to confirm delta is pre-ViewProj.
    PerFrameCb cbData{};
    cbData.viewProj[0]  = 1.0f;
    cbData.viewProj[5]  = 1.0f;
    cbData.viewProj[10] = 0.5f;
    cbData.viewProj[14] = 0.25f;
    cbData.viewProj[15] = 1.0f;
    D3D11_BUFFER_DESC cbd{};
    cbd.ByteWidth = sizeof(cbData);
    cbd.Usage = D3D11_USAGE_IMMUTABLE;
    cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    D3D11_SUBRESOURCE_DATA cbInit{&cbData, 0, 0};
    ComPtr<ID3D11Buffer> cb;
    if (FAILED(device->CreateBuffer(&cbd, &cbInit, &cb))) return 9;

    // Bone palettes
    const std::vector<BoneMatrix3x4> curBones = {
        makeBone(0.15f,  0.10f, -0.05f, 0.02f),
        makeBone(-0.20f, -0.08f,  0.12f, -0.03f),
        makeBone(0.05f,  0.04f,  0.03f, 0.01f),
        makeBone(-0.10f, -0.02f, -0.04f, 0.05f),
    };
    const float kDx =  0.375f;
    const float kDy = -0.625f;
    const float kDz =  1.250f;
    std::vector<BoneMatrix3x4> shiftedBones = curBones;
    for (auto& b : shiftedBones) {
        b.row0[3] += kDx;
        b.row1[3] += kDy;
        b.row2[3] += kDz;
    }

    ComPtr<ID3D11Buffer> curBoneBuf, shiftedBoneBuf;
    ComPtr<ID3D11ShaderResourceView> curBoneSrv, shiftedBoneSrv;
    if (!createBoneBuffer(device.Get(), curBones, curBoneBuf, curBoneSrv) ||
        !createBoneBuffer(device.Get(), shiftedBones, shiftedBoneBuf, shiftedBoneSrv)) {
        return 10;
    }

    constexpr UINT kWidth = 16u;
    constexpr UINT kHeight = 16u;
    D3D11_TEXTURE2D_DESC rtd{};
    rtd.Width = kWidth;
    rtd.Height = kHeight;
    rtd.MipLevels = 1u;
    rtd.ArraySize = 1u;
    rtd.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
    rtd.SampleDesc.Count = 1u;
    rtd.Usage = D3D11_USAGE_DEFAULT;
    rtd.BindFlags = D3D11_BIND_RENDER_TARGET;
    ComPtr<ID3D11Texture2D> rtTex;
    ComPtr<ID3D11RenderTargetView> rtv;
    if (FAILED(device->CreateTexture2D(&rtd, nullptr, &rtTex)) ||
        FAILED(device->CreateRenderTargetView(rtTex.Get(), nullptr, &rtv))) {
        return 11;
    }

    D3D11_TEXTURE2D_DESC stgDesc = rtd;
    stgDesc.Usage = D3D11_USAGE_STAGING;
    stgDesc.BindFlags = 0u;
    stgDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ComPtr<ID3D11Texture2D> staging;
    if (FAILED(device->CreateTexture2D(&stgDesc, nullptr, &staging))) return 12;

    D3D11_RASTERIZER_DESC rsd{};
    rsd.FillMode = D3D11_FILL_SOLID;
    rsd.CullMode = D3D11_CULL_NONE;
    ComPtr<ID3D11RasterizerState> rs;
    if (FAILED(device->CreateRasterizerState(&rsd, &rs))) return 13;

    auto renderAndReadback = [&](ID3D11ShaderResourceView* prevSrv,
                                 std::vector<float>& outPixels) -> bool {
        const float clearColor[4] = {-99.0f, -99.0f, -99.0f, 0.0f};
        context->ClearRenderTargetView(rtv.Get(), clearColor);

        const D3D11_VIEWPORT vp{0.0f, 0.0f, static_cast<float>(kWidth), static_cast<float>(kHeight), 0.0f, 1.0f};
        context->RSSetViewports(1u, &vp);
        context->RSSetState(rs.Get());
        ID3D11RenderTargetView* rtvs[1] = {rtv.Get()};
        context->OMSetRenderTargets(1u, rtvs, nullptr);

        const UINT stride = sizeof(SkinnedVertex);
        const UINT offset = 0u;
        ID3D11Buffer* vbs[1] = {vb.Get()};
        context->IASetInputLayout(inputLayout.Get());
        context->IASetVertexBuffers(0u, 1u, vbs, &stride, &offset);
        context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

        ID3D11Buffer* cbs[1] = {cb.Get()};
        context->VSSetConstantBuffers(0u, 1u, cbs);
        ID3D11ShaderResourceView* curS[1] = {curBoneSrv.Get()};
        ID3D11ShaderResourceView* prevS[1] = {prevSrv};
        context->VSSetShaderResources(cfg.curPaletteSlot, 1u, curS);
        context->VSSetShaderResources(cfg.prevPaletteSlot, 1u, prevS);
        context->VSSetShader(clonedVs.Get(), nullptr, 0u);
        context->PSSetShader(ps.Get(), nullptr, 0u);

        context->Draw(6u, 0u);
        context->OMSetRenderTargets(0u, nullptr, nullptr);

        context->CopyResource(staging.Get(), rtTex.Get());
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (FAILED(context->Map(staging.Get(), 0u, D3D11_MAP_READ, 0u, &mapped))) return false;
        outPixels.resize(static_cast<size_t>(kWidth) * kHeight * 4u);
        for (UINT y = 0u; y < kHeight; ++y) {
            const auto* srcRow = static_cast<const uint8_t*>(mapped.pData) + static_cast<size_t>(y) * mapped.RowPitch;
            std::memcpy(outPixels.data() + static_cast<size_t>(y) * kWidth * 4u, srcRow, kWidth * 4u * sizeof(float));
        }
        context->Unmap(staging.Get(), 0u);
        return true;
    };

    // Test 1: Bitwise Identity (prev == cur => max(|delta.xyz|) == 0.0f)
    {
        std::vector<float> pixels;
        if (!renderAndReadback(curBoneSrv.Get(), pixels)) return 14;
        float maxAbs = 0.0f;
        uint32_t covered = 0u;
        for (size_t i = 0u; i < static_cast<size_t>(kWidth) * kHeight; ++i) {
            const float dx = pixels[i * 4u + 0u];
            const float dy = pixels[i * 4u + 1u];
            const float dz = pixels[i * 4u + 2u];
            const float a  = pixels[i * 4u + 3u];
            if (a != 1.0f) {
                std::fprintf(stderr, "FAIL: identity pixel %zu not covered (a=%f)\n", i, a);
                return 15;
            }
            ++covered;
            maxAbs = std::max({maxAbs, std::fabs(dx), std::fabs(dy), std::fabs(dz)});
        }
        if (covered != kWidth * kHeight || maxAbs != 0.0f) {
            std::fprintf(stderr, "FAIL: identity invariant violated: covered=%u max(|delta|)=%.9g\n",
                         covered, maxAbs);
            return 16;
        }
    }

    // Test 2: Translation (prev = cur + (kDx, kDy, kDz) => delta.xyz == (kDx, kDy, kDz) within 1e-5)
    {
        std::vector<float> pixels;
        if (!renderAndReadback(shiftedBoneSrv.Get(), pixels)) return 17;
        float maxErr = 0.0f;
        for (size_t i = 0u; i < static_cast<size_t>(kWidth) * kHeight; ++i) {
            const float dx = pixels[i * 4u + 0u];
            const float dy = pixels[i * 4u + 1u];
            const float dz = pixels[i * 4u + 2u];
            const float a  = pixels[i * 4u + 3u];
            if (a != 1.0f) {
                std::fprintf(stderr, "FAIL: translation pixel %zu not covered\n", i);
                return 18;
            }
            maxErr = std::max({maxErr, std::fabs(dx - kDx), std::fabs(dy - kDy), std::fabs(dz - kDz)});
        }
        if (maxErr > 1e-5f) {
            std::fprintf(stderr, "FAIL: translation delta error too large: maxErr=%.9g\n", maxErr);
            return 19;
        }
    }

    std::printf("PASS: dxbc_skin_clone_warp_test (identity maxAbs=0.0, translation err<=1e-5)\n");
    return 0;
}
