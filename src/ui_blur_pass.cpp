#include "ui_blur_pass.h"
#include "d3d_compile_flags.h"
#include "log.h"

#include <d3dcompiler.h>
#include "shader_cache.h"
#include <algorithm>
#include <cstring>

namespace edpe {

namespace {

static constexpr const char kUiBlurVsHlsl[] = R"(
struct VSOut {
    float4 pos : SV_POSITION;
    float2 uv  : TEXCOORD0;
};

VSOut vs_main(uint vid : SV_VertexID) {
    VSOut o;
    float2 uv = float2((vid << 1) & 2, vid & 2);
    o.pos = float4(uv * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
    o.uv  = uv;
    return o;
}
)";

static constexpr const char kUiBlurPsHlsl[] = R"(
cbuffer BlurParams : register(b0) {
    float2 gInvTexSize;
    float  gOffset;
    float  gSatBoost;
};

Texture2D    tInput  : register(t0);
SamplerState sLinear : register(s0);

float4 ps_main(float4 pos : SV_POSITION, float2 uv : TEXCOORD0) : SV_Target {
    float2 d = gInvTexSize * (gOffset + 0.5);
    float3 c = tInput.Sample(sLinear, uv + float2(-d.x, -d.y)).rgb * 0.25
             + tInput.Sample(sLinear, uv + float2( d.x, -d.y)).rgb * 0.25
             + tInput.Sample(sLinear, uv + float2(-d.x,  d.y)).rgb * 0.25
             + tInput.Sample(sLinear, uv + float2( d.x,  d.y)).rgb * 0.25;
    c = saturate(c);
    float luma = dot(c, float3(0.2126, 0.7152, 0.0722));
    c = saturate(lerp(float3(luma, luma, luma), c, gSatBoost));
    return float4(c, 1.0);
}
)";

struct BlurCbData {
    float invTexSize[2];
    float offset;
    float satBoost;
};

DXGI_FORMAT resolveSrvFormat(DXGI_FORMAT fmt) {
    switch (fmt) {
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:
        return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_B8G8R8A8_UNORM:
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:
        return DXGI_FORMAT_B8G8R8A8_UNORM;
    case DXGI_FORMAT_R10G10B10A2_UNORM:
    case DXGI_FORMAT_R10G10B10A2_TYPELESS:
        return DXGI_FORMAT_R10G10B10A2_UNORM;
    case DXGI_FORMAT_R16G16B16A16_FLOAT:
    case DXGI_FORMAT_R16G16B16A16_TYPELESS:
        return DXGI_FORMAT_R16G16B16A16_FLOAT;
    default:
        return DXGI_FORMAT_UNKNOWN;
    }
}

} // namespace

bool UiBlurPass::initialize(ID3D11Device* device) {
    if (initialized_) return true;
    if (failed_ || !device) return false;
    if (!ensureShaders(device)) {
        failed_ = true;
        return false;
    }
    initialized_ = true;
    return true;
}

void UiBlurPass::shutdown() {
    releaseTargets();
    vs_.Reset();
    ps_.Reset();
    cb_.Reset();
    linearClamp_.Reset();
    opaqueBlend_.Reset();
    noDepthState_.Reset();
    noCullState_.Reset();
    initialized_ = false;
    failed_ = false;
}

void UiBlurPass::onResize() {
    releaseTargets();
}

void UiBlurPass::releaseTargets() {
    srcCopySrv_.Reset();
    srcCopyTex_.Reset();
    pingSrv_.Reset();
    pingRtv_.Reset();
    pingTex_.Reset();
    pongSrv_.Reset();
    pongRtv_.Reset();
    pongTex_.Reset();
    srcWidth_ = 0;
    srcHeight_ = 0;
    srcFormat_ = DXGI_FORMAT_UNKNOWN;
}

bool UiBlurPass::ensureShaders(ID3D11Device* device) {
    if (vs_ && ps_ && cb_ && linearClamp_ && opaqueBlend_ && noDepthState_ && noCullState_) {
        return true;
    }

    const UINT flags = edpe::d3dCompileOptFlags();
    Microsoft::WRL::ComPtr<ID3DBlob> vsBlob;
    Microsoft::WRL::ComPtr<ID3DBlob> psBlob;
    if (FAILED(edpe::compileShaderCached(kUiBlurVsHlsl, sizeof(kUiBlurVsHlsl) - 1, nullptr, nullptr, nullptr,
                          "vs_main", "vs_4_0", flags, 0, &vsBlob, nullptr)) ||
        FAILED(device->CreateVertexShader(vsBlob->GetBufferPointer(), vsBlob->GetBufferSize(), nullptr, &vs_))) {
        EdpeLog(L"EDPE: UiBlurPass VS compilation failed; frost disabled");
        return false;
    }

    if (FAILED(edpe::compileShaderCached(kUiBlurPsHlsl, sizeof(kUiBlurPsHlsl) - 1, nullptr, nullptr, nullptr,
                          "ps_main", "ps_4_0", flags, 0, &psBlob, nullptr)) ||
        FAILED(device->CreatePixelShader(psBlob->GetBufferPointer(), psBlob->GetBufferSize(), nullptr, &ps_))) {
        EdpeLog(L"EDPE: UiBlurPass PS compilation failed; frost disabled");
        return false;
    }

    D3D11_BUFFER_DESC cbDesc{};
    cbDesc.ByteWidth = sizeof(BlurCbData);
    cbDesc.Usage = D3D11_USAGE_DYNAMIC;
    cbDesc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    cbDesc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    if (FAILED(device->CreateBuffer(&cbDesc, nullptr, &cb_))) return false;

    D3D11_SAMPLER_DESC sampDesc{};
    sampDesc.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sampDesc.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
    sampDesc.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
    sampDesc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sampDesc.ComparisonFunc = D3D11_COMPARISON_NEVER;
    sampDesc.MaxLOD = D3D11_FLOAT32_MAX;
    if (FAILED(device->CreateSamplerState(&sampDesc, &linearClamp_))) return false;

    D3D11_BLEND_DESC blendDesc{};
    blendDesc.RenderTarget[0].BlendEnable = FALSE;
    blendDesc.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    if (FAILED(device->CreateBlendState(&blendDesc, &opaqueBlend_))) return false;

    D3D11_DEPTH_STENCIL_DESC dsDesc{};
    dsDesc.DepthEnable = FALSE;
    dsDesc.StencilEnable = FALSE;
    if (FAILED(device->CreateDepthStencilState(&dsDesc, &noDepthState_))) return false;

    D3D11_RASTERIZER_DESC rsDesc{};
    rsDesc.FillMode = D3D11_FILL_SOLID;
    rsDesc.CullMode = D3D11_CULL_NONE;
    rsDesc.DepthClipEnable = TRUE;
    if (FAILED(device->CreateRasterizerState(&rsDesc, &noCullState_))) return false;

    return true;
}

bool UiBlurPass::ensureTargets(ID3D11Device* device, UINT width, UINT height, DXGI_FORMAT srcFormat) {
    if (srcWidth_ == width && srcHeight_ == height && srcFormat_ == srcFormat &&
        srcCopySrv_ && pingRtv_ && pingSrv_ && pongRtv_ && pongSrv_) {
        return true;
    }

    releaseTargets();
    const DXGI_FORMAT srvFmt = resolveSrvFormat(srcFormat);
    if (srvFmt == DXGI_FORMAT_UNKNOWN) return false;

    D3D11_TEXTURE2D_DESC srcDesc{};
    srcDesc.Width = width;
    srcDesc.Height = height;
    srcDesc.MipLevels = 1;
    srcDesc.ArraySize = 1;
    srcDesc.Format = srvFmt;
    srcDesc.SampleDesc.Count = 1;
    srcDesc.Usage = D3D11_USAGE_DEFAULT;
    srcDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    if (FAILED(device->CreateTexture2D(&srcDesc, nullptr, &srcCopyTex_))) {
        releaseTargets();
        return false;
    }
    if (FAILED(device->CreateShaderResourceView(srcCopyTex_.Get(), nullptr, &srcCopySrv_))) {
        releaseTargets();
        return false;
    }

    const UINT qw = (std::max)(1u, width / 4u);
    const UINT qh = (std::max)(1u, height / 4u);
    D3D11_TEXTURE2D_DESC qDesc{};
    qDesc.Width = qw;
    qDesc.Height = qh;
    qDesc.MipLevels = 1;
    qDesc.ArraySize = 1;
    qDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    qDesc.SampleDesc.Count = 1;
    qDesc.Usage = D3D11_USAGE_DEFAULT;
    qDesc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;

    if (FAILED(device->CreateTexture2D(&qDesc, nullptr, &pingTex_)) ||
        FAILED(device->CreateRenderTargetView(pingTex_.Get(), nullptr, &pingRtv_)) ||
        FAILED(device->CreateShaderResourceView(pingTex_.Get(), nullptr, &pingSrv_)) ||
        FAILED(device->CreateTexture2D(&qDesc, nullptr, &pongTex_)) ||
        FAILED(device->CreateRenderTargetView(pongTex_.Get(), nullptr, &pongRtv_)) ||
        FAILED(device->CreateShaderResourceView(pongTex_.Get(), nullptr, &pongSrv_))) {
        releaseTargets();
        return false;
    }

    srcWidth_ = width;
    srcHeight_ = height;
    srcFormat_ = srcFormat;
    return true;
}

ID3D11ShaderResourceView* UiBlurPass::captureAndBlur(ID3D11Device* device, ID3D11DeviceContext* ctx,
                                                     ID3D11Texture2D* backbuffer, float radiusPx) {
    if (!device || !ctx || !backbuffer || radiusPx <= 0.5f) return nullptr;
    if (!initialize(device)) return nullptr;

    D3D11_TEXTURE2D_DESC bbDesc{};
    backbuffer->GetDesc(&bbDesc);
    if (bbDesc.SampleDesc.Count > 1 || bbDesc.Width < 16 || bbDesc.Height < 16) {
        return nullptr;
    }
    if (resolveSrvFormat(bbDesc.Format) == DXGI_FORMAT_UNKNOWN) {
        return nullptr;
    }
    if (!ensureTargets(device, bbDesc.Width, bbDesc.Height, bbDesc.Format)) {
        return nullptr;
    }

    // Save D3D11 pipeline state before blur passes
    ID3D11RenderTargetView* prevRtvs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT]{};
    ID3D11DepthStencilView* prevDsv = nullptr;
    ctx->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, prevRtvs, &prevDsv);

    D3D11_VIEWPORT prevVps[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE]{};
    UINT prevNumVps = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
    ctx->RSGetViewports(&prevNumVps, prevVps);

    ID3D11VertexShader* prevVs = nullptr;
    ctx->VSGetShader(&prevVs, nullptr, nullptr);
    ID3D11PixelShader* prevPs = nullptr;
    ctx->PSGetShader(&prevPs, nullptr, nullptr);
    ID3D11InputLayout* prevLayout = nullptr;
    ctx->IAGetInputLayout(&prevLayout);
    D3D11_PRIMITIVE_TOPOLOGY prevTopo = D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;
    ctx->IAGetPrimitiveTopology(&prevTopo);
    ID3D11BlendState* prevBlend = nullptr;
    FLOAT prevBlendFactor[4]{};
    UINT prevSampleMask = 0xFFFFFFFFu;
    ctx->OMGetBlendState(&prevBlend, prevBlendFactor, &prevSampleMask);
    ID3D11DepthStencilState* prevDsState = nullptr;
    UINT prevStencilRef = 0;
    ctx->OMGetDepthStencilState(&prevDsState, &prevStencilRef);
    ID3D11RasterizerState* prevRs = nullptr;
    ctx->RSGetState(&prevRs);
    ID3D11ShaderResourceView* prevSrv = nullptr;
    ctx->PSGetShaderResources(0, 1, &prevSrv);
    ID3D11SamplerState* prevSamp = nullptr;
    ctx->PSGetSamplers(0, 1, &prevSamp);
    ID3D11Buffer* prevCb = nullptr;
    ctx->PSGetConstantBuffers(0, 1, &prevCb);

    // Copy current backbuffer into SRV-capable texture
    ctx->CopyResource(srcCopyTex_.Get(), backbuffer);

    const UINT qw = (std::max)(1u, bbDesc.Width / 4u);
    const UINT qh = (std::max)(1u, bbDesc.Height / 4u);
    D3D11_VIEWPORT vp{};
    vp.TopLeftX = 0.0f;
    vp.TopLeftY = 0.0f;
    vp.Width = static_cast<float>(qw);
    vp.Height = static_cast<float>(qh);
    vp.MinDepth = 0.0f;
    vp.MaxDepth = 1.0f;

    auto updateCb = [&](UINT texW, UINT texH, float offset, float satBoost) {
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (SUCCEEDED(ctx->Map(cb_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped)) && mapped.pData) {
            BlurCbData data{};
            data.invTexSize[0] = 1.0f / static_cast<float>(texW);
            data.invTexSize[1] = 1.0f / static_cast<float>(texH);
            data.offset = offset;
            data.satBoost = satBoost;
            std::memcpy(mapped.pData, &data, sizeof(data));
            ctx->Unmap(cb_.Get(), 0);
        }
    };

    const float clampedRad = std::clamp(radiusPx, 1.0f, 28.0f);
    ID3D11ShaderResourceView* nullSrv = nullptr;
    ID3D11RenderTargetView* nullRtv = nullptr;

    ctx->IASetInputLayout(nullptr);
    ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ctx->VSSetShader(vs_.Get(), nullptr, 0);
    ctx->PSSetShader(ps_.Get(), nullptr, 0);
    ctx->RSSetViewports(1, &vp);
    ctx->RSSetState(noCullState_.Get());
    ctx->OMSetBlendState(opaqueBlend_.Get(), nullptr, 0xFFFFFFFFu);
    ctx->OMSetDepthStencilState(noDepthState_.Get(), 0);
    ctx->PSSetSamplers(0, 1, linearClamp_.GetAddressOf());
    ctx->PSSetConstantBuffers(0, 1, cb_.GetAddressOf());

    // Pass 1: full-res srcCopy -> quarter-res ping
    ctx->PSSetShaderResources(0, 1, &nullSrv);
    ctx->OMSetRenderTargets(1, pingRtv_.GetAddressOf(), nullptr);
    updateCb(bbDesc.Width, bbDesc.Height, clampedRad * 0.25f, 1.08f);
    ctx->PSSetShaderResources(0, 1, srcCopySrv_.GetAddressOf());
    ctx->Draw(3, 0);

    // Pass 2: quarter-res ping -> quarter-res pong
    ctx->PSSetShaderResources(0, 1, &nullSrv);
    ctx->OMSetRenderTargets(1, pongRtv_.GetAddressOf(), nullptr);
    updateCb(qw, qh, clampedRad * 0.50f, 1.15f);
    ctx->PSSetShaderResources(0, 1, pingSrv_.GetAddressOf());
    ctx->Draw(3, 0);

    // Unbind our RTV/SRV cleanly before restoring caller state
    ctx->PSSetShaderResources(0, 1, &nullSrv);
    ctx->OMSetRenderTargets(1, &nullRtv, nullptr);

    // Restore D3D11 state
    ctx->OMSetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, prevRtvs, prevDsv);
    for (auto*& rtv : prevRtvs) {
        if (rtv) { rtv->Release(); rtv = nullptr; }
    }
    if (prevDsv) prevDsv->Release();

    ctx->RSSetViewports(prevNumVps, prevVps);
    ctx->VSSetShader(prevVs, nullptr, 0);
    if (prevVs) prevVs->Release();
    ctx->PSSetShader(prevPs, nullptr, 0);
    if (prevPs) prevPs->Release();
    ctx->IASetInputLayout(prevLayout);
    if (prevLayout) prevLayout->Release();
    ctx->IASetPrimitiveTopology(prevTopo);
    ctx->OMSetBlendState(prevBlend, prevBlendFactor, prevSampleMask);
    if (prevBlend) prevBlend->Release();
    ctx->OMSetDepthStencilState(prevDsState, prevStencilRef);
    if (prevDsState) prevDsState->Release();
    ctx->RSSetState(prevRs);
    if (prevRs) prevRs->Release();
    ctx->PSSetShaderResources(0, 1, &prevSrv);
    if (prevSrv) prevSrv->Release();
    ctx->PSSetSamplers(0, 1, &prevSamp);
    if (prevSamp) prevSamp->Release();
    ctx->PSSetConstantBuffers(0, 1, &prevCb);
    if (prevCb) prevCb->Release();

    return pongSrv_.Get();
}

} // namespace edpe
