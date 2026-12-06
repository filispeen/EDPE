#include "ui_blur_pass.h"
#include "d3d_compile_flags.h"
#include "log.h"

#include <d3dcompiler.h>
#include "shader_cache.h"
#include <algorithm>
#include <cmath>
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
    cbPass1_.Reset();
    cbPass2_.Reset();
    linearClamp_.Reset();
    opaqueBlend_.Reset();
    noDepthState_.Reset();
    noCullState_.Reset();
    cb1Width_ = 0;
    cb1Height_ = 0;
    cb1Radius_ = -1.0f;
    cb2Width_ = 0;
    cb2Height_ = 0;
    cb2Radius_ = -1.0f;
    initialized_ = false;
    failed_ = false;
}

void UiBlurPass::onResize() {
    releaseTargets();
}

void UiBlurPass::releaseTargets() {
    cachedDirectBbTex_ = nullptr;
    cachedDirectBbFmt_ = DXGI_FORMAT_UNKNOWN;
    cachedDirectBbSrv_.Reset();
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
    if (vs_ && ps_ && cbPass1_ && cbPass2_ && linearClamp_ && opaqueBlend_ && noDepthState_ && noCullState_) {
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
    if (FAILED(device->CreateBuffer(&cbDesc, nullptr, &cbPass1_)) ||
        FAILED(device->CreateBuffer(&cbDesc, nullptr, &cbPass2_))) {
        return false;
    }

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
    rsDesc.ScissorEnable = TRUE;
    rsDesc.DepthClipEnable = TRUE;
    if (FAILED(device->CreateRasterizerState(&rsDesc, &noCullState_))) return false;

    return true;
}

bool UiBlurPass::ensureTargets(ID3D11Device* device, UINT width, UINT height, DXGI_FORMAT srcFormat, bool needSrcCopy) {
    const bool dimsMatch = (srcWidth_ == width && srcHeight_ == height && srcFormat_ == srcFormat &&
                            pingRtv_ && pingSrv_ && pongRtv_ && pongSrv_);
    if (!dimsMatch) {
        releaseTargets();
    } else if (!needSrcCopy) {
        srcCopySrv_.Reset();
        srcCopyTex_.Reset();
        return true;
    } else if (srcCopySrv_) {
        return true;
    }

    const DXGI_FORMAT srvFmt = resolveSrvFormat(srcFormat);
    if (srvFmt == DXGI_FORMAT_UNKNOWN) return false;

    if (needSrcCopy && !srcCopySrv_) {
        D3D11_TEXTURE2D_DESC srcDesc{};
        srcDesc.Width = width;
        srcDesc.Height = height;
        srcDesc.MipLevels = 1;
        srcDesc.ArraySize = 1;
        srcDesc.Format = srvFmt;
        srcDesc.SampleDesc.Count = 1;
        srcDesc.Usage = D3D11_USAGE_DEFAULT;
        srcDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        if (FAILED(device->CreateTexture2D(&srcDesc, nullptr, &srcCopyTex_)) ||
            FAILED(device->CreateShaderResourceView(srcCopyTex_.Get(), nullptr, &srcCopySrv_))) {
            releaseTargets();
            return false;
        }
    }

    if (!dimsMatch) {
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
    }
    return true;
}

ID3D11ShaderResourceView* UiBlurPass::prepare(ID3D11Device* device, ID3D11Texture2D* backbuffer, float radiusPx) {
    if (!device || !backbuffer || radiusPx <= 0.5f) return nullptr;
    if (!initialize(device)) return nullptr;

    D3D11_TEXTURE2D_DESC bbDesc{};
    backbuffer->GetDesc(&bbDesc);
    if (bbDesc.SampleDesc.Count > 1 || bbDesc.Width < 16 || bbDesc.Height < 16) {
        return nullptr;
    }
    const DXGI_FORMAT srvFmt = resolveSrvFormat(bbDesc.Format);
    if (srvFmt == DXGI_FORMAT_UNKNOWN) {
        return nullptr;
    }

    bool canDirectSrv = (bbDesc.BindFlags & D3D11_BIND_SHADER_RESOURCE) != 0;
    if (!ensureTargets(device, bbDesc.Width, bbDesc.Height, bbDesc.Format, /*needSrcCopy=*/!canDirectSrv)) {
        return nullptr;
    }

    if (canDirectSrv) {
        if (cachedDirectBbTex_ != backbuffer || cachedDirectBbFmt_ != srvFmt || !cachedDirectBbSrv_) {
            cachedDirectBbSrv_.Reset();
            cachedDirectBbTex_ = nullptr;
            cachedDirectBbFmt_ = DXGI_FORMAT_UNKNOWN;
            D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
            srvDesc.Format = srvFmt;
            srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
            srvDesc.Texture2D.MostDetailedMip = 0;
            srvDesc.Texture2D.MipLevels = 1;
            if (SUCCEEDED(device->CreateShaderResourceView(backbuffer, &srvDesc, &cachedDirectBbSrv_))) {
                cachedDirectBbTex_ = backbuffer;
                cachedDirectBbFmt_ = srvFmt;
            } else {
                canDirectSrv = false;
                if (!ensureTargets(device, bbDesc.Width, bbDesc.Height, bbDesc.Format, /*needSrcCopy=*/true)) {
                    return nullptr;
                }
            }
        }
    } else {
        cachedDirectBbTex_ = nullptr;
        cachedDirectBbFmt_ = DXGI_FORMAT_UNKNOWN;
        cachedDirectBbSrv_.Reset();
    }

    return pongSrv_.Get();
}

bool UiBlurPass::executeBlur(ID3D11DeviceContext* ctx, ID3D11Texture2D* backbuffer, float radiusPx,
                             const D3D11_RECT* dirtyRect, bool preserveState) {
    if (!ctx || !backbuffer || !initialized_ || radiusPx <= 0.5f ||
        !pingRtv_ || !pingSrv_ || !pongRtv_ || !pongSrv_ || srcWidth_ < 16 || srcHeight_ < 16) {
        return false;
    }

    ID3D11ShaderResourceView* srcSrv = nullptr;
    const bool useDirectSrv = (cachedDirectBbTex_ == backbuffer && cachedDirectBbSrv_ != nullptr);
    if (useDirectSrv) {
        srcSrv = cachedDirectBbSrv_.Get();
    } else if (srcCopyTex_ && srcCopySrv_) {
        srcSrv = srcCopySrv_.Get();
    } else {
        return false;
    }

    const float clampedRad = std::clamp(radiusPx, 1.0f, 28.0f);
    const bool hasValidDirtyRect =
        dirtyRect && dirtyRect->left < dirtyRect->right && dirtyRect->top < dirtyRect->bottom;

    // Save D3D11 pipeline state before blur passes (when called inside ImGui's BackgroundDrawList
    // callback followed by ImDrawCallback_ResetRenderState, only PS CB0 needs backup/restore).
    ID3D11RenderTargetView* prevRtvs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT]{};
    ID3D11DepthStencilView* prevDsv = nullptr;
    D3D11_VIEWPORT prevVps[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE]{};
    UINT prevNumVps = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
    D3D11_RECT prevScissors[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE]{};
    UINT prevNumScissors = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
    ID3D11VertexShader* prevVs = nullptr;
    ID3D11PixelShader* prevPs = nullptr;
    ID3D11InputLayout* prevLayout = nullptr;
    D3D11_PRIMITIVE_TOPOLOGY prevTopo = D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;
    ID3D11BlendState* prevBlend = nullptr;
    FLOAT prevBlendFactor[4]{};
    UINT prevSampleMask = 0xFFFFFFFFu;
    ID3D11DepthStencilState* prevDsState = nullptr;
    UINT prevStencilRef = 0;
    ID3D11RasterizerState* prevRs = nullptr;
    ID3D11ShaderResourceView* prevSrv = nullptr;
    ID3D11SamplerState* prevSamp = nullptr;
    ID3D11Buffer* prevCb = nullptr;

    ctx->PSGetConstantBuffers(0, 1, &prevCb);
    if (preserveState) {
        ctx->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, prevRtvs, &prevDsv);
        ctx->RSGetViewports(&prevNumVps, prevVps);
        ctx->RSGetScissorRects(&prevNumScissors, prevScissors);
        ctx->VSGetShader(&prevVs, nullptr, nullptr);
        ctx->PSGetShader(&prevPs, nullptr, nullptr);
        ctx->IAGetInputLayout(&prevLayout);
        ctx->IAGetPrimitiveTopology(&prevTopo);
        ctx->OMGetBlendState(&prevBlend, prevBlendFactor, &prevSampleMask);
        ctx->OMGetDepthStencilState(&prevDsState, &prevStencilRef);
        ctx->RSGetState(&prevRs);
        ctx->PSGetShaderResources(0, 1, &prevSrv);
        ctx->PSGetSamplers(0, 1, &prevSamp);
    }

    if (!useDirectSrv) {
        if (hasValidDirtyRect) {
            const LONG pad = static_cast<LONG>(std::ceil(clampedRad * 2.25f)) + 20L;
            const LONG l = (std::max)(0L, dirtyRect->left - pad);
            const LONG t = (std::max)(0L, dirtyRect->top - pad);
            const LONG r = (std::min)(static_cast<LONG>(srcWidth_), dirtyRect->right + pad);
            const LONG b = (std::min)(static_cast<LONG>(srcHeight_), dirtyRect->bottom + pad);
            if (l < r && t < b) {
                if (l == 0 && t == 0 && r == static_cast<LONG>(srcWidth_) && b == static_cast<LONG>(srcHeight_)) {
                    ctx->CopyResource(srcCopyTex_.Get(), backbuffer);
                } else {
                    const D3D11_BOX box{
                        static_cast<UINT>(l), static_cast<UINT>(t), 0u,
                        static_cast<UINT>(r), static_cast<UINT>(b), 1u
                    };
                    ctx->CopySubresourceRegion(srcCopyTex_.Get(), 0,
                                               static_cast<UINT>(l), static_cast<UINT>(t), 0,
                                               backbuffer, 0, &box);
                }
            }
        } else {
            ctx->CopyResource(srcCopyTex_.Get(), backbuffer);
        }
    }

    const UINT qw = (std::max)(1u, srcWidth_ / 4u);
    const UINT qh = (std::max)(1u, srcHeight_ / 4u);
    D3D11_VIEWPORT vp{};
    vp.TopLeftX = 0.0f;
    vp.TopLeftY = 0.0f;
    vp.Width = static_cast<float>(qw);
    vp.Height = static_cast<float>(qh);
    vp.MinDepth = 0.0f;
    vp.MaxDepth = 1.0f;

    D3D11_RECT qScissor1{0, 0, static_cast<LONG>(qw), static_cast<LONG>(qh)};
    D3D11_RECT qScissor2 = qScissor1;
    if (hasValidDirtyRect) {
        const LONG pad2 = 2L;
        const LONG qL2 = (std::max)(0L, (dirtyRect->left / 4L) - pad2);
        const LONG qT2 = (std::max)(0L, (dirtyRect->top / 4L) - pad2);
        const LONG qR2 = (std::min)(static_cast<LONG>(qw), ((dirtyRect->right + 3L) / 4L) + pad2);
        const LONG qB2 = (std::min)(static_cast<LONG>(qh), ((dirtyRect->bottom + 3L) / 4L) + pad2);
        if (qL2 < qR2 && qT2 < qB2) {
            qScissor2 = {qL2, qT2, qR2, qB2};
            const LONG pad1 = static_cast<LONG>(std::ceil(clampedRad * 0.50f)) + 2L;
            qScissor1 = {
                (std::max)(0L, qL2 - pad1),
                (std::max)(0L, qT2 - pad1),
                (std::min)(static_cast<LONG>(qw), qR2 + pad1),
                (std::min)(static_cast<LONG>(qh), qB2 + pad1)
            };
        }
    }

    auto updateCbIfChanged = [&](ID3D11Buffer* cb,
                                 UINT& cachedW, UINT& cachedH, float& cachedRad,
                                 UINT texW, UINT texH, float offsetMult, float satBoost) {
        if (cachedW == texW && cachedH == texH && cachedRad == clampedRad) return;
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (SUCCEEDED(ctx->Map(cb, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped)) && mapped.pData) {
            BlurCbData data{};
            data.invTexSize[0] = 1.0f / static_cast<float>(texW);
            data.invTexSize[1] = 1.0f / static_cast<float>(texH);
            data.offset = clampedRad * offsetMult;
            data.satBoost = satBoost;
            std::memcpy(mapped.pData, &data, sizeof(data));
            ctx->Unmap(cb, 0);
            cachedW = texW;
            cachedH = texH;
            cachedRad = clampedRad;
        }
    };

    updateCbIfChanged(cbPass1_.Get(), cb1Width_, cb1Height_, cb1Radius_, srcWidth_, srcHeight_, 0.25f, 1.08f);
    updateCbIfChanged(cbPass2_.Get(), cb2Width_, cb2Height_, cb2Radius_, qw, qh, 0.50f, 1.15f);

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

    // Pass 1: full-res backbuffer (or padded region copy) -> quarter-res ping
    // Bind pingRtv_ before srcSrv so backbuffer is unbound from OM before reading as PS SRV.
    ctx->PSSetShaderResources(0, 1, &nullSrv);
    ctx->OMSetRenderTargets(1, pingRtv_.GetAddressOf(), nullptr);
    ctx->RSSetScissorRects(1, &qScissor1);
    ctx->PSSetConstantBuffers(0, 1, cbPass1_.GetAddressOf());
    ctx->PSSetShaderResources(0, 1, &srcSrv);
    ctx->Draw(3, 0);

    // Pass 2: quarter-res ping -> quarter-res pong
    ctx->PSSetShaderResources(0, 1, &nullSrv);
    ctx->OMSetRenderTargets(1, pongRtv_.GetAddressOf(), nullptr);
    ctx->RSSetScissorRects(1, &qScissor2);
    ctx->PSSetConstantBuffers(0, 1, cbPass2_.GetAddressOf());
    ctx->PSSetShaderResources(0, 1, pingSrv_.GetAddressOf());
    ctx->Draw(3, 0);

    // Unbind our RTV/SRV cleanly before restoring caller state
    ctx->PSSetShaderResources(0, 1, &nullSrv);
    ctx->OMSetRenderTargets(1, &nullRtv, nullptr);

    ctx->PSSetConstantBuffers(0, 1, &prevCb);
    if (prevCb) prevCb->Release();

    if (preserveState) {
        ctx->OMSetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, prevRtvs, prevDsv);
        for (auto*& rtv : prevRtvs) {
            if (rtv) { rtv->Release(); rtv = nullptr; }
        }
        if (prevDsv) prevDsv->Release();

        ctx->RSSetViewports(prevNumVps, prevVps);
        ctx->RSSetScissorRects(prevNumScissors, prevScissors);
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
    }

    return true;
}

ID3D11ShaderResourceView* UiBlurPass::captureAndBlur(ID3D11Device* device, ID3D11DeviceContext* ctx,
                                                     ID3D11Texture2D* backbuffer, float radiusPx,
                                                     const D3D11_RECT* dirtyRect) {
    ID3D11ShaderResourceView* srv = prepare(device, backbuffer, radiusPx);
    if (!srv) return nullptr;
    if (!executeBlur(ctx, backbuffer, radiusPx, dirtyRect, /*preserveState=*/true)) {
        return nullptr;
    }
    return srv;
}

} // namespace edpe
