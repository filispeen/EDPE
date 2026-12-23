#include "taa_pass.h"
#include "taa_shader.h"
#include "log.h"
#include "profiler.h"
#include "renderdoc_support.h"

#include <d3dcompiler.h>
#include "shader_cache.h"
#include <algorithm>
#include <cmath>
#include <cstring>

namespace edpe {

namespace {

struct TaaPrepassCB {
    float renderRes[4];
    float jitterParams[4];
    float depthParams[4];
    float camRelRow2[4];
    uint32_t flags[4];
};

struct TaaPatchDivCB {
    float renderRes[4];
    float patchRes[4];
    float flags[4];
};

struct TaaResolveCB {
    float outputRes[4];
    float renderRes[4];
    float jitterAndAlpha[4];
    float gammaAndReset[4];
    float extraParams[4];
};

struct TaaPostRcasCB {
    float resolution[2];
    float sharpness;
    float effectiveHdr;
};

struct TaaBlitCB {
    float outputRes[4];
    uint32_t debugInfo[4];
    float rcasParams[4]; // x: rcasSharpness, y: effectiveHdr, z/w: unused
};

struct BasicTaaCB {
    float outputRes[4];
    float renderRes[4];
    float params[4]; // x: jitterX, y: jitterY, z: resetFlag, w: hasMotion
};

bool isFloatColorFormat(DXGI_FORMAT fmt) {
    switch (fmt) {
    case DXGI_FORMAT_R11G11B10_FLOAT:
    case DXGI_FORMAT_R16G16B16A16_FLOAT:
    case DXGI_FORMAT_R16G16B16A16_TYPELESS:
    case DXGI_FORMAT_R32G32B32A32_FLOAT:
    case DXGI_FORMAT_R32G32B32A32_TYPELESS:
        return true;
    default:
        return false;
    }
}

bool isWineRuntimeTaa() {
    static const bool s_wine = []() {
        const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
        return ntdll && GetProcAddress(ntdll, "wine_get_version") != nullptr;
    }();
    return s_wine;
}

bool compileTaaShaderBlob(const char* source, size_t sourceLen,
                          const char* entryPoint, const char* profile,
                          Microsoft::WRL::ComPtr<ID3DBlob>& outBlob,
                          bool sdrFast = false,
                          bool inlineMv = false) {
    Microsoft::WRL::ComPtr<ID3DBlob> errBlob;
    // Compile with -O1 on Wine/Proton for d3dcompiler_47 (vkd3d-shader) safety, -O3 on native Windows.
    const UINT compileFlags = isWineRuntimeTaa()
        ? D3DCOMPILE_OPTIMIZATION_LEVEL1
        : D3DCOMPILE_OPTIMIZATION_LEVEL3;
    // vkd3d-shader 1.19 (Wine/Proton) does not yet implement indexed TGSM (groupshared) stores
    // (E5017); disable LDS tile caches under Wine while keeping them active on native Windows (Issue #33).
    D3D_SHADER_MACRO macros[4]{};
    int mc = 0;
    if (isWineRuntimeTaa()) {
        macros[mc++] = {"EDPE_NO_LDS", "1"};
    }
    if (sdrFast) {
        macros[mc++] = {"EDPE_TAA_SDR", "1"};
    }
    if (inlineMv) {
        macros[mc++] = {"EDPE_BASIC_TAA_INLINE_MV", "1"};
    }
    macros[mc] = {nullptr, nullptr};
    const HRESULT hr = edpe::compileShaderCached(source, sourceLen, nullptr,
        (mc > 0) ? macros : nullptr, nullptr,
        entryPoint, profile, compileFlags, 0, &outBlob, &errBlob);
    if (FAILED(hr) || !outBlob) {
        wchar_t errWide[256]{};
        if (errBlob && errBlob->GetBufferPointer() && errBlob->GetBufferSize() > 0) {
            const char* raw = static_cast<const char*>(errBlob->GetBufferPointer());
            const int len = static_cast<int>((std::min<size_t>)(errBlob->GetBufferSize(), 240u));
            MultiByteToWideChar(CP_UTF8, 0, raw, len, errWide, 255);
            for (wchar_t& ch : errWide) {
                if (ch == L'\r' || ch == L'\n') ch = L' ';
            }
        }
        wchar_t msg[512]{};
        swprintf_s(msg, L"EDPE: TaaPass D3DCompile(%hs/%hs) failed hr=0x%08X%ls%ls",
            entryPoint, profile, static_cast<unsigned>(hr),
            errWide[0] ? L" err=" : L"", errWide);
        EdpeLog(msg);
        return false;
    }
    return true;
}

struct ScopedTaaPipelineState {
    ID3D11DeviceContext* ctx = nullptr;
    ID3D11RenderTargetView* rtvs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT]{};
    ID3D11DepthStencilView* dsv = nullptr;
    ID3D11VertexShader* vs = nullptr;
    ID3D11PixelShader* ps = nullptr;
    ID3D11GeometryShader* gs = nullptr;
    ID3D11HullShader* hs = nullptr;
    ID3D11DomainShader* dsShader = nullptr;
    ID3D11ComputeShader* cs = nullptr;
    ID3D11Buffer* psCbs[1]{};
    ID3D11Buffer* csCbs[1]{};
    ID3D11ShaderResourceView* psSrvs[3]{};
    ID3D11ShaderResourceView* csSrvs[8]{};
    ID3D11UnorderedAccessView* csUavs[2]{};
    ID3D11SamplerState* psSamps[1]{};
    ID3D11SamplerState* csSamps[2]{};
    ID3D11InputLayout* inputLayout = nullptr;
    D3D11_PRIMITIVE_TOPOLOGY topo = D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;
    ID3D11RasterizerState* rs = nullptr;
    UINT numVps = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
    D3D11_VIEWPORT vps[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE]{};
    UINT numScissors = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
    D3D11_RECT scissors[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE]{};
    ID3D11BlendState* blend = nullptr;
    FLOAT blendFactor[4]{};
    UINT sampleMask = 0xFFFFFFFF;
    ID3D11DepthStencilState* ds = nullptr;
    UINT stencilRef = 0;

    explicit ScopedTaaPipelineState(ID3D11DeviceContext* c) : ctx(c) {
        if (!ctx) return;
        ctx->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, rtvs, &dsv);
        ctx->VSGetShader(&vs, nullptr, nullptr);
        ctx->PSGetShader(&ps, nullptr, nullptr);
        ctx->GSGetShader(&gs, nullptr, nullptr);
        ctx->HSGetShader(&hs, nullptr, nullptr);
        ctx->DSGetShader(&dsShader, nullptr, nullptr);
        ctx->CSGetShader(&cs, nullptr, nullptr);
        ctx->PSGetConstantBuffers(0, 1, psCbs);
        ctx->CSGetConstantBuffers(0, 1, csCbs);
        ctx->PSGetShaderResources(0, 3, psSrvs);
        ctx->CSGetShaderResources(0, 8, csSrvs);
        ctx->CSGetUnorderedAccessViews(0, 2, csUavs);
        ctx->PSGetSamplers(0, 1, psSamps);
        ctx->CSGetSamplers(0, 2, csSamps);
        ctx->IAGetInputLayout(&inputLayout);
        ctx->IAGetPrimitiveTopology(&topo);
        ctx->RSGetState(&rs);
        ctx->RSGetViewports(&numVps, vps);
        ctx->RSGetScissorRects(&numScissors, scissors);
        ctx->OMGetBlendState(&blend, blendFactor, &sampleMask);
        ctx->OMGetDepthStencilState(&ds, &stencilRef);

        ID3D11RenderTargetView* nullRtvs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT]{};
        ctx->OMSetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, nullRtvs, nullptr);
        if (hs) ctx->HSSetShader(nullptr, nullptr, 0);
        if (dsShader) ctx->DSSetShader(nullptr, nullptr, 0);
    }

    ~ScopedTaaPipelineState() {
        if (!ctx) return;
        ID3D11ShaderResourceView* nullPsSrvs[3]{};
        ID3D11ShaderResourceView* nullCsSrvs[8]{};
        ID3D11UnorderedAccessView* nullCsUavs[2]{};
        ctx->PSSetShaderResources(0, 3, nullPsSrvs);
        ctx->CSSetShaderResources(0, 8, nullCsSrvs);
        ctx->CSSetUnorderedAccessViews(0, 2, nullCsUavs, nullptr);
        ctx->OMSetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, rtvs, dsv);
        ctx->VSSetShader(vs, nullptr, 0);
        ctx->PSSetShader(ps, nullptr, 0);
        ctx->GSSetShader(gs, nullptr, 0);
        if (hs) ctx->HSSetShader(hs, nullptr, 0);
        if (dsShader) ctx->DSSetShader(dsShader, nullptr, 0);
        ctx->CSSetShader(cs, nullptr, 0);
        ctx->PSSetConstantBuffers(0, 1, psCbs);
        ctx->CSSetConstantBuffers(0, 1, csCbs);
        ctx->PSSetShaderResources(0, 3, psSrvs);
        ctx->CSSetShaderResources(0, 8, csSrvs);
        ctx->CSSetUnorderedAccessViews(0, 2, csUavs, nullptr);
        ctx->PSSetSamplers(0, 1, psSamps);
        ctx->CSSetSamplers(0, 2, csSamps);
        ctx->IASetInputLayout(inputLayout);
        ctx->IASetPrimitiveTopology(topo);
        ctx->RSSetState(rs);
        ctx->RSSetViewports(numVps, numVps > 0 ? vps : nullptr);
        if (numScissors > 0) ctx->RSSetScissorRects(numScissors, scissors);
        ctx->OMSetBlendState(blend, blendFactor, sampleMask);
        ctx->OMSetDepthStencilState(ds, stencilRef);

        for (auto* p : rtvs) if (p) p->Release();
        if (dsv) dsv->Release();
        if (vs) vs->Release();
        if (ps) ps->Release();
        if (gs) gs->Release();
        if (hs) hs->Release();
        if (dsShader) dsShader->Release();
        if (cs) cs->Release();
        for (auto* p : psCbs) if (p) p->Release();
        for (auto* p : csCbs) if (p) p->Release();
        for (auto* p : psSrvs) if (p) p->Release();
        for (auto* p : csSrvs) if (p) p->Release();
        for (auto* p : csUavs) if (p) p->Release();
        for (auto* p : psSamps) if (p) p->Release();
        for (auto* p : csSamps) if (p) p->Release();
        if (inputLayout) inputLayout->Release();
        if (rs) rs->Release();
        if (blend) blend->Release();
        if (ds) ds->Release();
    }

    ScopedTaaPipelineState(const ScopedTaaPipelineState&) = delete;
    ScopedTaaPipelineState& operator=(const ScopedTaaPipelineState&) = delete;
};

} // namespace

bool TaaPass::initialize(ID3D11Device* device, ID3D11DeviceContext* context, bool basicOnly) {
    if (!device || !context || device_ ||
        device->GetFeatureLevel() < D3D_FEATURE_LEVEL_11_0 ||
        context->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE) {
        return false;
    }

    Microsoft::WRL::ComPtr<ID3DBlob> basicBlob, vsBlob, psBlob;
    if (!compileTaaShaderBlob(kBasicTaaResolveShader, sizeof(kBasicTaaResolveShader) - 1, "cs_basic_taa_resolve", "cs_5_0", basicBlob) ||
        !compileTaaShaderBlob(kTaaBlitShader, sizeof(kTaaBlitShader) - 1, "vs_taa_blit", "vs_5_0", vsBlob) ||
        !compileTaaShaderBlob(kTaaBlitShader, sizeof(kTaaBlitShader) - 1, "ps_taa_blit", "ps_5_0", psBlob) ||
        FAILED(device->CreateComputeShader(basicBlob->GetBufferPointer(), basicBlob->GetBufferSize(), nullptr, &basicResolveCs_)) ||
        FAILED(device->CreateVertexShader(vsBlob->GetBufferPointer(), vsBlob->GetBufferSize(), nullptr, &blitVs_)) ||
        FAILED(device->CreatePixelShader(psBlob->GetBufferPointer(), psBlob->GetBufferSize(), nullptr, &blitPs_))) {
        return false;
    }

    if (!basicOnly) {
        Microsoft::WRL::ComPtr<ID3DBlob> preBlob, divBlob, resBlob, rcasBlob, dbgBlob;
        if (!compileTaaShaderBlob(kTaaPrepassShader, sizeof(kTaaPrepassShader) - 1, "cs_taa_prepass", "cs_5_0", preBlob) ||
            !compileTaaShaderBlob(kTaaPatchDivShader, sizeof(kTaaPatchDivShader) - 1, "cs_taa_patch_div", "cs_5_0", divBlob) ||
            !compileTaaShaderBlob(kTaaResolveShader, sizeof(kTaaResolveShader) - 1, "cs_taa_resolve", "cs_5_0", resBlob) ||
            !compileTaaShaderBlob(kTaaPostRcasShader, sizeof(kTaaPostRcasShader) - 1, "cs_taa_post_rcas", "cs_5_0", rcasBlob) ||
            !compileTaaShaderBlob(kTaaBlitShader, sizeof(kTaaBlitShader) - 1, "cs_taa_debug", "cs_5_0", dbgBlob) ||
            FAILED(device->CreateComputeShader(preBlob->GetBufferPointer(), preBlob->GetBufferSize(), nullptr, &prepassCs_)) ||
            FAILED(device->CreateComputeShader(divBlob->GetBufferPointer(), divBlob->GetBufferSize(), nullptr, &patchDivCs_)) ||
            FAILED(device->CreateComputeShader(resBlob->GetBufferPointer(), resBlob->GetBufferSize(), nullptr, &resolveCs_)) ||
            FAILED(device->CreateComputeShader(rcasBlob->GetBufferPointer(), rcasBlob->GetBufferSize(), nullptr, &postRcasCs_)) ||
            FAILED(device->CreateComputeShader(dbgBlob->GetBufferPointer(), dbgBlob->GetBufferSize(), nullptr, &debugCs_))) {
            return false;
        }
    }

    // Optional fast SDR and inline-MV shader variants (fail open if compile fails).
    {
        Microsoft::WRL::ComPtr<ID3DBlob> bSdr, bInline, bInlineSdr, psSdr;
        if (compileTaaShaderBlob(kBasicTaaResolveShader, sizeof(kBasicTaaResolveShader) - 1, "cs_basic_taa_resolve", "cs_5_0", bSdr, true)) {
            if (FAILED(device->CreateComputeShader(bSdr->GetBufferPointer(), bSdr->GetBufferSize(), nullptr, &basicResolveSdrCs_))) {
                basicResolveSdrCs_.Reset();
            }
        }
        if (compileTaaShaderBlob(kBasicTaaResolveShader, sizeof(kBasicTaaResolveShader) - 1, "cs_basic_taa_resolve", "cs_5_0", bInline, false, true)) {
            if (FAILED(device->CreateComputeShader(bInline->GetBufferPointer(), bInline->GetBufferSize(), nullptr, &basicResolveInlineMvCs_))) {
                basicResolveInlineMvCs_.Reset();
            }
        }
        if (compileTaaShaderBlob(kBasicTaaResolveShader, sizeof(kBasicTaaResolveShader) - 1, "cs_basic_taa_resolve", "cs_5_0", bInlineSdr, true, true)) {
            if (FAILED(device->CreateComputeShader(bInlineSdr->GetBufferPointer(), bInlineSdr->GetBufferSize(), nullptr, &basicResolveInlineMvSdrCs_))) {
                basicResolveInlineMvSdrCs_.Reset();
            }
        }
        if (compileTaaShaderBlob(kTaaBlitShader, sizeof(kTaaBlitShader) - 1, "ps_taa_blit", "ps_5_0", psSdr, true)) {
            if (FAILED(device->CreatePixelShader(psSdr->GetBufferPointer(), psSdr->GetBufferSize(), nullptr, &blitSdrPs_))) {
                blitSdrPs_.Reset();
            }
        }
        if (!basicOnly) {
            Microsoft::WRL::ComPtr<ID3DBlob> preSdr, divSdr, resSdr, rcasSdr;
            if (compileTaaShaderBlob(kTaaPrepassShader, sizeof(kTaaPrepassShader) - 1, "cs_taa_prepass", "cs_5_0", preSdr, true)) {
                if (FAILED(device->CreateComputeShader(preSdr->GetBufferPointer(), preSdr->GetBufferSize(), nullptr, &prepassSdrCs_))) {
                    prepassSdrCs_.Reset();
                }
            }
            if (compileTaaShaderBlob(kTaaPatchDivShader, sizeof(kTaaPatchDivShader) - 1, "cs_taa_patch_div", "cs_5_0", divSdr, true)) {
                if (FAILED(device->CreateComputeShader(divSdr->GetBufferPointer(), divSdr->GetBufferSize(), nullptr, &patchDivSdrCs_))) {
                    patchDivSdrCs_.Reset();
                }
            }
            if (compileTaaShaderBlob(kTaaResolveShader, sizeof(kTaaResolveShader) - 1, "cs_taa_resolve", "cs_5_0", resSdr, true)) {
                if (FAILED(device->CreateComputeShader(resSdr->GetBufferPointer(), resSdr->GetBufferSize(), nullptr, &resolveSdrCs_))) {
                    resolveSdrCs_.Reset();
                }
            }
            if (compileTaaShaderBlob(kTaaPostRcasShader, sizeof(kTaaPostRcasShader) - 1, "cs_taa_post_rcas", "cs_5_0", rcasSdr, true)) {
                if (FAILED(device->CreateComputeShader(rcasSdr->GetBufferPointer(), rcasSdr->GetBufferSize(), nullptr, &postRcasSdrCs_))) {
                    postRcasSdrCs_.Reset();
                }
            }
        }
    }

    D3D11_SAMPLER_DESC sampDesc{};
    sampDesc.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sampDesc.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
    sampDesc.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
    sampDesc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sampDesc.ComparisonFunc = D3D11_COMPARISON_NEVER;
    sampDesc.MinLOD = 0.0f;
    sampDesc.MaxLOD = D3D11_FLOAT32_MAX;
    if (FAILED(device->CreateSamplerState(&sampDesc, &linearSampler_))) {
        return false;
    }

    sampDesc.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
    if (FAILED(device->CreateSamplerState(&sampDesc, &pointSampler_))) {
        return false;
    }

    auto makeCb = [&](UINT byteWidth, Microsoft::WRL::ComPtr<ID3D11Buffer>& outBuf) {
        D3D11_BUFFER_DESC bd{};
        bd.ByteWidth = byteWidth;
        bd.Usage = D3D11_USAGE_DYNAMIC;
        bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        return SUCCEEDED(device->CreateBuffer(&bd, nullptr, &outBuf));
    };

    if (!makeCb(sizeof(TaaBlitCB), blitCb_) ||
        !makeCb(sizeof(BasicTaaCB), basicResolveCb_)) {
        return false;
    }
    if (!makeCb(sizeof(InlineMotionConstants), basicInlineMotionCb_)) {
        basicInlineMotionCb_.Reset();
    }
    if (!basicOnly &&
        (!makeCb(sizeof(TaaPrepassCB), prepassCb_) ||
         !makeCb(sizeof(TaaPatchDivCB), patchDivCb_) ||
         !makeCb(sizeof(TaaResolveCB), resolveCb_) ||
         !makeCb(sizeof(TaaPostRcasCB), postRcasCb_))) {
        return false;
    }

    UINT r10Sup = 0;
    supportsR10G10B10A2Uav_ =
        SUCCEEDED(device->CheckFormatSupport(DXGI_FORMAT_R10G10B10A2_UNORM, &r10Sup)) &&
        ((r10Sup & (D3D11_FORMAT_SUPPORT_TYPED_UNORDERED_ACCESS_VIEW |
                    D3D11_FORMAT_SUPPORT_SHADER_SAMPLE |
                    D3D11_FORMAT_SUPPORT_TEXTURE2D)) ==
         (D3D11_FORMAT_SUPPORT_TYPED_UNORDERED_ACCESS_VIEW |
          D3D11_FORMAT_SUPPORT_SHADER_SAMPLE |
          D3D11_FORMAT_SUPPORT_TEXTURE2D));

    device_ = device;
    resetRequested_ = true;
    hasPrevDepthCopy_ = false;
    hasPrevPrepass_ = false;
    prepassReadIdx_ = 0;
    framesSinceReset_ = 0;
    return true;
}

void TaaPass::releaseResources() {
    for (int i = 0; i < 2; ++i) {
        prepassMvTex_[i].Reset();
        prepassMvSrv_[i].Reset();
        prepassMvUav_[i].Reset();
    }
    prepassMetaTex_.Reset();
    prepassMetaSrv_.Reset();
    prepassMetaUav_.Reset();
    patchDivTex_.Reset();
    patchDivSrv_.Reset();
    patchDivUav_.Reset();
    prevDepthTex_.Reset();
    prevDepthSrv_.Reset();

    for (int i = 0; i < 2; ++i) {
        historyTexture_[i].Reset();
        historySrv_[i].Reset();
        historyUav_[i].Reset();
        historyAuxTex_[i].Reset();
        historyAuxSrv_[i].Reset();
        historyAuxUav_[i].Reset();
    }
    postTex_.Reset();
    postSrv_.Reset();
    postUav_.Reset();

    displayTexture_ = nullptr;
    displaySrv_ = nullptr;
    historyReadIdx_ = 0;
    prepassReadIdx_ = 0;
    hasPrevPrepass_ = false;
    cachedDestRtv_.Reset();
    cachedDestTexture_ = nullptr;
    for (int i = 0; i < 2; ++i) {
        cachedInlineStencilSrv_[i].Reset();
        cachedInlineStencilRes_[i] = nullptr;
    }
    cachedInlineStencilNext_ = 0;
    cachedColorDescSrv_ = nullptr;
    cachedColorDescW_ = 0;
    cachedColorDescH_ = 0;
    cachedColorIsFloat_ = false;
    renderWidth_ = 0;
    renderHeight_ = 0;
    patchWidth_ = 0;
    patchHeight_ = 0;
    prevDepthWidth_ = 0;
    prevDepthHeight_ = 0;
    hasPrevDepthCopy_ = false;
    historyWidth_ = 0;
    historyHeight_ = 0;
    historyFormat_ = DXGI_FORMAT_UNKNOWN;
    resetRequested_ = true;
    framesSinceReset_ = 0;
}

void TaaPass::shutdown() {
    prepassCs_.Reset();
    prepassSdrCs_.Reset();
    patchDivCs_.Reset();
    patchDivSdrCs_.Reset();
    resolveCs_.Reset();
    resolveSdrCs_.Reset();
    postRcasCs_.Reset();
    postRcasSdrCs_.Reset();
    debugCs_.Reset();
    basicResolveCs_.Reset();
    basicResolveSdrCs_.Reset();
    basicResolveInlineMvCs_.Reset();
    basicResolveInlineMvSdrCs_.Reset();
    blitVs_.Reset();
    blitPs_.Reset();
    blitSdrPs_.Reset();
    linearSampler_.Reset();
    pointSampler_.Reset();
    prepassCb_.Reset();
    patchDivCb_.Reset();
    resolveCb_.Reset();
    postRcasCb_.Reset();
    blitCb_.Reset();
    basicResolveCb_.Reset();
    basicInlineMotionCb_.Reset();

    releaseResources();
    device_ = nullptr;
}

bool TaaPass::ensureRenderResources(uint32_t renderWidth, uint32_t renderHeight) {
    if (!device_ || renderWidth == 0 || renderHeight == 0) return false;
    const uint32_t pW = (renderWidth + 3u) / 4u;
    const uint32_t pH = (renderHeight + 3u) / 4u;
    if (prepassMvTex_[0] && prepassMvTex_[1] && prepassMetaTex_ && patchDivTex_ &&
        renderWidth_ == renderWidth && renderHeight_ == renderHeight &&
        patchWidth_ == pW && patchHeight_ == pH) {
        return true;
    }
    const bool hadPrevRenderSize = (renderWidth_ != 0 || renderHeight_ != 0);
    auto releaseAllRenderResources = [&]() {
        for (int i = 0; i < 2; ++i) {
            prepassMvTex_[i].Reset();
            prepassMvSrv_[i].Reset();
            prepassMvUav_[i].Reset();
        }
        prepassMetaTex_.Reset();
        prepassMetaSrv_.Reset();
        prepassMetaUav_.Reset();
        patchDivTex_.Reset();
        patchDivSrv_.Reset();
        patchDivUav_.Reset();
        renderWidth_ = 0;
        renderHeight_ = 0;
        patchWidth_ = 0;
        patchHeight_ = 0;
        prepassReadIdx_ = 0;
        hasPrevPrepass_ = false;
    };
    releaseAllRenderResources();
    if (hadPrevRenderSize) {
        resetRequested_ = true;
        framesSinceReset_ = 0;
        hasPrevDepthCopy_ = false;
    }

    D3D11_TEXTURE2D_DESC td{};
    td.Width = renderWidth;
    td.Height = renderHeight;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R16G16_FLOAT;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;

    for (int i = 0; i < 2; ++i) {
        if (FAILED(device_->CreateTexture2D(&td, nullptr, &prepassMvTex_[i])) ||
            FAILED(device_->CreateShaderResourceView(prepassMvTex_[i].Get(), nullptr, &prepassMvSrv_[i])) ||
            FAILED(device_->CreateUnorderedAccessView(prepassMvTex_[i].Get(), nullptr, &prepassMvUav_[i]))) {
            releaseAllRenderResources();
            return false;
        }
        SetD3D11DebugName(prepassMvTex_[i].Get(), i == 0 ? "EDPE_TaaPrepassMv0" : "EDPE_TaaPrepassMv1");
    }

    D3D11_TEXTURE2D_DESC md = td;
    md.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    if (FAILED(device_->CreateTexture2D(&md, nullptr, &prepassMetaTex_)) ||
        FAILED(device_->CreateShaderResourceView(prepassMetaTex_.Get(), nullptr, &prepassMetaSrv_)) ||
        FAILED(device_->CreateUnorderedAccessView(prepassMetaTex_.Get(), nullptr, &prepassMetaUav_))) {
        releaseAllRenderResources();
        return false;
    }
    SetD3D11DebugName(prepassMetaTex_.Get(), "EDPE_TaaPrepassMeta");

    D3D11_TEXTURE2D_DESC pd{};
    pd.Width = pW;
    pd.Height = pH;
    pd.MipLevels = 1;
    pd.ArraySize = 1;
    pd.Format = DXGI_FORMAT_R16_FLOAT;
    pd.SampleDesc.Count = 1;
    pd.Usage = D3D11_USAGE_DEFAULT;
    pd.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
    if (FAILED(device_->CreateTexture2D(&pd, nullptr, &patchDivTex_)) ||
        FAILED(device_->CreateShaderResourceView(patchDivTex_.Get(), nullptr, &patchDivSrv_)) ||
        FAILED(device_->CreateUnorderedAccessView(patchDivTex_.Get(), nullptr, &patchDivUav_))) {
        releaseAllRenderResources();
        return false;
    }
    SetD3D11DebugName(patchDivTex_.Get(), "EDPE_TaaPatchDiv");

    renderWidth_ = renderWidth;
    renderHeight_ = renderHeight;
    patchWidth_ = pW;
    patchHeight_ = pH;
    return true;
}

bool TaaPass::ensurePrevDepthTexture(uint32_t renderWidth, uint32_t renderHeight) {
    if (!device_ || renderWidth == 0 || renderHeight == 0) return false;
    if (prevDepthTex_ && prevDepthSrv_ && prevDepthWidth_ == renderWidth && prevDepthHeight_ == renderHeight) {
        return true;
    }
    prevDepthTex_.Reset();
    prevDepthSrv_.Reset();
    prevDepthWidth_ = 0;
    prevDepthHeight_ = 0;
    hasPrevDepthCopy_ = false;

    D3D11_TEXTURE2D_DESC td{};
    td.Width = renderWidth;
    td.Height = renderHeight;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R32_FLOAT;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;

    if (FAILED(device_->CreateTexture2D(&td, nullptr, &prevDepthTex_)) ||
        FAILED(device_->CreateShaderResourceView(prevDepthTex_.Get(), nullptr, &prevDepthSrv_))) {
        prevDepthTex_.Reset();
        prevDepthSrv_.Reset();
        return false;
    }
    SetD3D11DebugName(prevDepthTex_.Get(), "EDPE_TaaPrevDepth");
    prevDepthWidth_ = renderWidth;
    prevDepthHeight_ = renderHeight;
    return true;
}

bool TaaPass::ensureOutputResources(uint32_t width, uint32_t height, DXGI_FORMAT format, bool needAux) {
    if (!device_ || width == 0 || height == 0 || format == DXGI_FORMAT_UNKNOWN) return false;

    if (historyTexture_[0] || historyTexture_[1]) {
        if (historyWidth_ != width || historyHeight_ != height || historyFormat_ != format) {
            for (int i = 0; i < 2; ++i) {
                historyTexture_[i].Reset();
                historySrv_[i].Reset();
                historyUav_[i].Reset();
                historyAuxTex_[i].Reset();
                historyAuxSrv_[i].Reset();
                historyAuxUav_[i].Reset();
            }
            postTex_.Reset();
            postSrv_.Reset();
            postUav_.Reset();
            displayTexture_ = nullptr;
            displaySrv_ = nullptr;
            historyReadIdx_ = 0;
            historyWidth_ = 0;
            historyHeight_ = 0;
            historyFormat_ = DXGI_FORMAT_UNKNOWN;
            resetRequested_ = true;
            hasPrevDepthCopy_ = false;
            hasPrevPrepass_ = false;
            framesSinceReset_ = 0;
        }
    }

    const bool needHistoryAlloc = (!historyTexture_[0] || !historyTexture_[1]);
    const bool needAuxAlloc = needAux && (!historyAuxTex_[0] || !historyAuxTex_[1]);

    if (needHistoryAlloc || needAuxAlloc) {
        D3D11_TEXTURE2D_DESC td{};
        td.Width = width;
        td.Height = height;
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = format;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;

        D3D11_TEXTURE2D_DESC auxDesc = td;
        auxDesc.Format = kAuxFormat;

        for (int i = 0; i < 2; ++i) {
            if (needHistoryAlloc) {
                if (FAILED(device_->CreateTexture2D(&td, nullptr, &historyTexture_[i])) ||
                    FAILED(device_->CreateShaderResourceView(historyTexture_[i].Get(), nullptr, &historySrv_[i])) ||
                    FAILED(device_->CreateUnorderedAccessView(historyTexture_[i].Get(), nullptr, &historyUav_[i]))) {
                    for (int j = 0; j < 2; ++j) {
                        historyTexture_[j].Reset();
                        historySrv_[j].Reset();
                        historyUav_[j].Reset();
                        historyAuxTex_[j].Reset();
                        historyAuxSrv_[j].Reset();
                        historyAuxUav_[j].Reset();
                    }
                    return false;
                }
                SetD3D11DebugName(historyTexture_[i].Get(), i == 0 ? "EDPE_TaaHistory0" : "EDPE_TaaHistory1");
            }
            if (needAuxAlloc) {
                if (FAILED(device_->CreateTexture2D(&auxDesc, nullptr, &historyAuxTex_[i])) ||
                    FAILED(device_->CreateShaderResourceView(historyAuxTex_[i].Get(), nullptr, &historyAuxSrv_[i])) ||
                    FAILED(device_->CreateUnorderedAccessView(historyAuxTex_[i].Get(), nullptr, &historyAuxUav_[i]))) {
                    for (int j = 0; j < 2; ++j) {
                        historyAuxTex_[j].Reset();
                        historyAuxSrv_[j].Reset();
                        historyAuxUav_[j].Reset();
                    }
                    return false;
                }
                SetD3D11DebugName(historyAuxTex_[i].Get(), i == 0 ? "EDPE_TaaHistoryAux0" : "EDPE_TaaHistoryAux1");
            }
        }

        if (needHistoryAlloc) {
            historyReadIdx_ = 0;
            historyWidth_ = width;
            historyHeight_ = height;
            historyFormat_ = format;
            hasPrevDepthCopy_ = false;
            hasPrevPrepass_ = false;
        }
        resetRequested_ = true;
        framesSinceReset_ = 0;
    }

    return true;
}

bool TaaPass::ensurePostTexture(bool needPost) {
    if (!needPost) return true;
    if (postTex_ && postSrv_ && postUav_) return true;
    if (!device_ || historyWidth_ == 0 || historyHeight_ == 0) return false;

    D3D11_TEXTURE2D_DESC td{};
    td.Width = historyWidth_;
    td.Height = historyHeight_;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = (historyFormat_ != DXGI_FORMAT_UNKNOWN) ? historyFormat_ : kHistoryFormat;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;

    if (FAILED(device_->CreateTexture2D(&td, nullptr, &postTex_)) ||
        FAILED(device_->CreateShaderResourceView(postTex_.Get(), nullptr, &postSrv_)) ||
        FAILED(device_->CreateUnorderedAccessView(postTex_.Get(), nullptr, &postUav_))) {
        postTex_.Reset();
        postSrv_.Reset();
        postUav_.Reset();
        return false;
    }
    SetD3D11DebugName(postTex_.Get(), "EDPE_TaaPostOut");
    return true;
}

bool TaaPass::render(ID3D11DeviceContext* context,
    ID3D11ShaderResourceView* currentFrameSrv,
    ID3D11ShaderResourceView* motionVectorsSrv,
    ID3D11ShaderResourceView* depthSrv,
    ID3D11RenderTargetView* destinationRtv,
    ID3D11Texture2D* destinationTexture,
    uint32_t width,
    uint32_t height,
    float jitterX,
    float jitterY,
    bool reset,
    uint32_t renderWidth,
    uint32_t renderHeight,
    float prevJitterX,
    float prevJitterY,
    float depthB,
    ID3D11ShaderResourceView* prevDepthSrv,
    DXGI_FORMAT preferredFormat,
    ID3D11ShaderResourceView* reactiveMaskSrv,
    ID3D11ShaderResourceView* motionClassSrv,
    const TaaSettings* settings,
    bool colorIsHdr,
    const CameraProjection* cameraNow,
    const CameraProjection* cameraPrev,
    bool callerRestoresState) {
    if (!device_ || !context || !currentFrameSrv || !prepassCs_ || !resolveCs_ || width == 0 || height == 0) {
        return false;
    }

    const uint32_t rW = (renderWidth > 0) ? renderWidth : width;
    const uint32_t rH = (renderHeight > 0) ? renderHeight : height;

    bool effectiveHdr = colorIsHdr;
    if (!effectiveHdr) {
        if (currentFrameSrv != cachedColorDescSrv_ || rW != cachedColorDescW_ || rH != cachedColorDescH_) {
            cachedColorIsFloat_ = false;
            Microsoft::WRL::ComPtr<ID3D11Resource> colorRes;
            currentFrameSrv->GetResource(&colorRes);
            Microsoft::WRL::ComPtr<ID3D11Texture2D> colorTex;
            if (colorRes && SUCCEEDED(colorRes.As(&colorTex))) {
                D3D11_TEXTURE2D_DESC cd{};
                colorTex->GetDesc(&cd);
                cachedColorIsFloat_ = isFloatColorFormat(cd.Format);
            }
            cachedColorDescSrv_ = currentFrameSrv;
            cachedColorDescW_ = rW;
            cachedColorDescH_ = rH;
        }
        effectiveHdr = cachedColorIsFloat_;
    }

    const DXGI_FORMAT desiredHistoryFmt =
        (!effectiveHdr && preferredFormat != DXGI_FORMAT_UNKNOWN &&
         !isFloatColorFormat(preferredFormat) && supportsR10G10B10A2Uav_)
            ? DXGI_FORMAT_R10G10B10A2_UNORM
            : kHistoryFormat;

    if (!ensureRenderResources(rW, rH) ||
        !ensureOutputResources(width, height, desiredHistoryFmt, /*needAux=*/true)) {
        return false;
    }

    const TaaSettings cfg = settings ? *settings : TaaSettings{};
    const float minAlpha = std::clamp(cfg.minAlpha, 0.01f, 0.25f);
    const float maxAlpha = std::clamp(cfg.maxAlpha, minAlpha, 0.60f);
    const float baseGamma = std::clamp(cfg.baseGamma, 0.50f, 2.50f);
    const float lockMaxGamma = std::clamp(cfg.lockMaxGamma, baseGamma, 3.50f);
    const float rcasSharpness = std::clamp(cfg.rcasSharpness, 0.0f, 1.0f);
    const int debugView = (cfg.debugView >= 0 && cfg.debugView <= 4) ? cfg.debugView : 0;

    const bool zeroCopyPingPong = (destinationTexture == nullptr && destinationRtv == nullptr);
    ID3D11RenderTargetView* targetRtv = destinationRtv;
    if (!zeroCopyPingPong && !targetRtv && destinationTexture) {
        if (cachedDestTexture_ != destinationTexture || !cachedDestRtv_) {
            cachedDestRtv_.Reset();
            cachedDestTexture_ = nullptr;
            if (FAILED(device_->CreateRenderTargetView(destinationTexture, nullptr, &cachedDestRtv_))) {
                return false;
            }
            cachedDestTexture_ = destinationTexture;
        }
        targetRtv = cachedDestRtv_.Get();
    }
    if (!zeroCopyPingPong && !targetRtv) return false;

    const bool performReset = reset || resetRequested_;
    resetRequested_ = false;
    if (performReset) {
        framesSinceReset_ = 0;
        hasPrevDepthCopy_ = false;
        hasPrevPrepass_ = false;
    }

    const uint32_t readIdx = historyReadIdx_;
    const uint32_t writeIdx = readIdx ^ 1u;
    const uint32_t preReadIdx = prepassReadIdx_;
    const uint32_t preWriteIdx = preReadIdx ^ 1u;

    ID3D11ShaderResourceView* activePrevDepthSrv =
        (!performReset)
            ? ((hasPrevDepthCopy_ && prevDepthSrv_) ? prevDepthSrv_.Get() : prevDepthSrv)
            : nullptr;

    const bool useSdrShaders = (!effectiveHdr && historyFormat_ == DXGI_FORMAT_R10G10B10A2_UNORM);
    ScopedTaaPipelineState stateGuard(callerRestoresState ? nullptr : context);

    // -------------------------------------------------------------------------
    // Pass 1: cs_taa_prepass (renderWidth x renderHeight)
    // -------------------------------------------------------------------------
    {
        ScopedGpuProfileZone gpuZone(context, device_, GpuProfileZone::TaaPrepass);
        TaaPrepassCB pcb{};
        pcb.renderRes[0] = static_cast<float>(rW);
        pcb.renderRes[1] = static_cast<float>(rH);
        pcb.renderRes[2] = 1.0f / static_cast<float>(rW);
        pcb.renderRes[3] = 1.0f / static_cast<float>(rH);
        pcb.jitterParams[0] = jitterX;
        pcb.jitterParams[1] = jitterY;
        pcb.jitterParams[2] = prevJitterX;
        pcb.jitterParams[3] = prevJitterY;
        pcb.depthParams[0] = (depthB > 0.0f) ? depthB : 0.025f;
        pcb.depthParams[1] = 1.0f;
        pcb.depthParams[2] = 1.0f;
        pcb.depthParams[3] = effectiveHdr ? 1.0f : 0.0f;

        bool hasRelCamZ = false;
        if (!performReset && cameraNow && cameraPrev &&
            cameraNow->scaleX > 0.0f && cameraNow->scaleY > 0.0f &&
            std::isfinite(cameraNow->scaleX) && std::isfinite(cameraNow->scaleY)) {
            bool allFinite = true;
            for (float v : cameraNow->worldFromView) if (!std::isfinite(v)) allFinite = false;
            for (float v : cameraPrev->worldFromView) if (!std::isfinite(v)) allFinite = false;
            const double curFwdLen2 =
                static_cast<double>(cameraNow->worldFromView[2]) * cameraNow->worldFromView[2] +
                static_cast<double>(cameraNow->worldFromView[6]) * cameraNow->worldFromView[6] +
                static_cast<double>(cameraNow->worldFromView[10]) * cameraNow->worldFromView[10];
            const double prevFwdLen2 =
                static_cast<double>(cameraPrev->worldFromView[2]) * cameraPrev->worldFromView[2] +
                static_cast<double>(cameraPrev->worldFromView[6]) * cameraPrev->worldFromView[6] +
                static_cast<double>(cameraPrev->worldFromView[10]) * cameraPrev->worldFromView[10];
            if (allFinite && curFwdLen2 > 0.5 && prevFwdLen2 > 0.5) {
                const double dx = static_cast<double>(cameraNow->worldFromView[3]) - static_cast<double>(cameraPrev->worldFromView[3]);
                const double dy = static_cast<double>(cameraNow->worldFromView[7]) - static_cast<double>(cameraPrev->worldFromView[7]);
                const double dz = static_cast<double>(cameraNow->worldFromView[11]) - static_cast<double>(cameraPrev->worldFromView[11]);
                const double p0 = static_cast<double>(cameraPrev->worldFromView[2]);
                const double p1 = static_cast<double>(cameraPrev->worldFromView[6]);
                const double p2 = static_cast<double>(cameraPrev->worldFromView[10]);
                const double r20 = p0 * cameraNow->worldFromView[0] + p1 * cameraNow->worldFromView[4] + p2 * cameraNow->worldFromView[8];
                const double r21 = p0 * cameraNow->worldFromView[1] + p1 * cameraNow->worldFromView[5] + p2 * cameraNow->worldFromView[9];
                const double r22 = p0 * cameraNow->worldFromView[2] + p1 * cameraNow->worldFromView[6] + p2 * cameraNow->worldFromView[10];
                const double tz = p0 * dx + p1 * dy + p2 * dz;
                if (std::isfinite(r20) && std::isfinite(r21) && std::isfinite(r22) && std::isfinite(tz)) {
                    pcb.depthParams[1] = 1.0f / cameraNow->scaleX;
                    pcb.depthParams[2] = 1.0f / cameraNow->scaleY;
                    pcb.camRelRow2[0] = static_cast<float>(r20);
                    pcb.camRelRow2[1] = static_cast<float>(r21);
                    pcb.camRelRow2[2] = static_cast<float>(r22);
                    pcb.camRelRow2[3] = static_cast<float>(tz);
                    hasRelCamZ = true;
                }
            }
        }

        uint32_t pFlags = 0u;
        if (!performReset && activePrevDepthSrv && depthSrv) pFlags |= 1u;
        if (motionClassSrv) pFlags |= 2u;
        if (!performReset && reactiveMaskSrv) pFlags |= 4u;
        if (motionVectorsSrv) pFlags |= 8u;
        if (depthSrv) pFlags |= 16u;
        if (hasRelCamZ) pFlags |= 32u;
        pcb.flags[0] = pFlags;

        {
            D3D11_MAPPED_SUBRESOURCE m{};
            if (SUCCEEDED(context->Map(prepassCb_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m)) && m.pData) {
                std::memcpy(m.pData, &pcb, sizeof(pcb));
                context->Unmap(prepassCb_.Get(), 0);
            }
        }

        ID3D11Buffer* cb = prepassCb_.Get();
        ID3D11SamplerState* smp = pointSampler_.Get();
        ID3D11ShaderResourceView* srvs[6] = {
            currentFrameSrv,
            depthSrv,
            activePrevDepthSrv,
            motionVectorsSrv,
            motionClassSrv,
            (!performReset) ? reactiveMaskSrv : nullptr
        };
        ID3D11UnorderedAccessView* uavs[2] = {
            prepassMvUav_[preWriteIdx].Get(),
            prepassMetaUav_.Get()
        };

        context->CSSetShader((useSdrShaders && prepassSdrCs_) ? prepassSdrCs_.Get() : prepassCs_.Get(), nullptr, 0);
        context->CSSetConstantBuffers(0, 1, &cb);
        context->CSSetSamplers(0, 1, &smp);
        context->CSSetShaderResources(0, 6, srvs);
        context->CSSetUnorderedAccessViews(0, 2, uavs, nullptr);
        context->Dispatch((rW + 7u) / 8u, (rH + 7u) / 8u, 1u);

        ID3D11UnorderedAccessView* nullUavs[2]{};
        ID3D11ShaderResourceView* nullSrvs[6]{};
        context->CSSetUnorderedAccessViews(0, 2, nullUavs, nullptr);
        context->CSSetShaderResources(0, 6, nullSrvs);
    }

    // -------------------------------------------------------------------------
    // Pass 1.5: cs_taa_patch_div (half-res unvectored-motion detector)
    // -------------------------------------------------------------------------
    const bool runPatchDiv = !performReset && patchDivCs_ && patchDivUav_ && patchDivSrv_;
    if (runPatchDiv) {
        ScopedGpuProfileZone gpuZone(context, device_, GpuProfileZone::TaaPatchDiv);
        TaaPatchDivCB dcb{};
        dcb.renderRes[0] = static_cast<float>(rW);
        dcb.renderRes[1] = static_cast<float>(rH);
        dcb.renderRes[2] = 1.0f / static_cast<float>(rW);
        dcb.renderRes[3] = 1.0f / static_cast<float>(rH);
        dcb.patchRes[0] = static_cast<float>(patchWidth_);
        dcb.patchRes[1] = static_cast<float>(patchHeight_);
        dcb.patchRes[2] = jitterX;
        dcb.patchRes[3] = jitterY;
        dcb.flags[0] = effectiveHdr ? 1.0f : 0.0f;
        {
            D3D11_MAPPED_SUBRESOURCE m{};
            if (SUCCEEDED(context->Map(patchDivCb_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m)) && m.pData) {
                std::memcpy(m.pData, &dcb, sizeof(dcb));
                context->Unmap(patchDivCb_.Get(), 0);
            }
        }

        ID3D11Buffer* cb = patchDivCb_.Get();
        ID3D11SamplerState* smp = linearSampler_.Get();
        ID3D11ShaderResourceView* srvs[4] = {
            currentFrameSrv,
            historySrv_[readIdx].Get(),
            prepassMvSrv_[preWriteIdx].Get(),
            prepassMetaSrv_.Get()
        };
        ID3D11UnorderedAccessView* uav = patchDivUav_.Get();

        context->CSSetShader((useSdrShaders && patchDivSdrCs_) ? patchDivSdrCs_.Get() : patchDivCs_.Get(), nullptr, 0);
        context->CSSetConstantBuffers(0, 1, &cb);
        context->CSSetSamplers(0, 1, &smp);
        context->CSSetShaderResources(0, 4, srvs);
        context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
        if (isWineRuntimeTaa()) {
            context->Dispatch((patchWidth_ + 7u) / 8u, (patchHeight_ + 7u) / 8u, 1u);
        } else {
            context->Dispatch((rW + 15u) / 16u, (rH + 15u) / 16u, 1u);
        }

        ID3D11UnorderedAccessView* nullUav = nullptr;
        ID3D11ShaderResourceView* nullSrvs[4]{};
        context->CSSetUnorderedAccessViews(0, 1, &nullUav, nullptr);
        context->CSSetShaderResources(0, 4, nullSrvs);
    }

    // -------------------------------------------------------------------------
    // Pass 2: cs_taa_resolve (outputWidth x outputHeight)
    // -------------------------------------------------------------------------
    {
        ScopedGpuProfileZone gpuZone(context, device_, GpuProfileZone::TaaResolve);
        TaaResolveCB rcb{};
        rcb.outputRes[0] = static_cast<float>(width);
        rcb.outputRes[1] = static_cast<float>(height);
        rcb.outputRes[2] = 1.0f / static_cast<float>(width);
        rcb.outputRes[3] = 1.0f / static_cast<float>(height);
        rcb.renderRes[0] = static_cast<float>(rW);
        rcb.renderRes[1] = static_cast<float>(rH);
        rcb.renderRes[2] = 1.0f / static_cast<float>(rW);
        rcb.renderRes[3] = 1.0f / static_cast<float>(rH);
        rcb.jitterAndAlpha[0] = jitterX;
        rcb.jitterAndAlpha[1] = jitterY;
        rcb.jitterAndAlpha[2] = minAlpha;
        rcb.jitterAndAlpha[3] = maxAlpha;
        rcb.gammaAndReset[0] = baseGamma;
        rcb.gammaAndReset[1] = lockMaxGamma;
        rcb.gammaAndReset[2] = performReset ? 1.0f : 0.0f;
        uint32_t rFlags = 0u;
        if (motionClassSrv) rFlags |= 1u;
        if (!performReset && reactiveMaskSrv) rFlags |= 2u;
        rcb.gammaAndReset[3] = static_cast<float>(rFlags);
        rcb.extraParams[0] = effectiveHdr ? 1.0f : 0.0f;
        rcb.extraParams[1] = (!performReset && hasPrevPrepass_) ? 1.0f : 0.0f;
        rcb.extraParams[2] = runPatchDiv ? 1.0f : 0.0f;

        {
            D3D11_MAPPED_SUBRESOURCE m{};
            if (SUCCEEDED(context->Map(resolveCb_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m)) && m.pData) {
                std::memcpy(m.pData, &rcb, sizeof(rcb));
                context->Unmap(resolveCb_.Get(), 0);
            }
        }

        ID3D11Buffer* cb = resolveCb_.Get();
        ID3D11SamplerState* smps[2] = { linearSampler_.Get(), pointSampler_.Get() };
        ID3D11ShaderResourceView* srvs[7] = {
            currentFrameSrv,
            historySrv_[readIdx].Get(),
            historyAuxSrv_[readIdx].Get(),
            prepassMvSrv_[preWriteIdx].Get(),
            prepassMetaSrv_.Get(),
            (!performReset && hasPrevPrepass_) ? prepassMvSrv_[preReadIdx].Get() : nullptr,
            runPatchDiv ? patchDivSrv_.Get() : nullptr
        };
        ID3D11UnorderedAccessView* uavs[2] = {
            historyUav_[writeIdx].Get(),
            historyAuxUav_[writeIdx].Get()
        };

        context->CSSetShader((useSdrShaders && resolveSdrCs_) ? resolveSdrCs_.Get() : resolveCs_.Get(), nullptr, 0);
        context->CSSetConstantBuffers(0, 1, &cb);
        context->CSSetSamplers(0, 2, smps);
        context->CSSetShaderResources(0, 7, srvs);
        context->CSSetUnorderedAccessViews(0, 2, uavs, nullptr);
        context->Dispatch((width + 7u) / 8u, (height + 7u) / 8u, 1u);

        ID3D11UnorderedAccessView* nullUavs[2]{};
        ID3D11ShaderResourceView* nullSrvs[7]{};
        ID3D11SamplerState* nullSmps[2]{};
        ID3D11Buffer* nullCb = nullptr;
        context->CSSetUnorderedAccessViews(0, 2, nullUavs, nullptr);
        context->CSSetShaderResources(0, 7, nullSrvs);
        context->CSSetSamplers(0, 2, nullSmps);
        context->CSSetConstantBuffers(0, 1, &nullCb);
        context->CSSetShader(nullptr, nullptr, 0);
    }

    historyReadIdx_ = writeIdx;
    prepassReadIdx_ = preWriteIdx;
    hasPrevPrepass_ = true;
    displayTexture_ = historyTexture_[historyReadIdx_].Get();
    displaySrv_ = historySrv_[historyReadIdx_].Get();

    // Update prevDepthTex_ only when caller did not already supply prevDepthSrv (saves full-screen CopyResource).
    if (prevDepthSrv != nullptr) {
        hasPrevDepthCopy_ = false;
    } else if (depthSrv) {
        Microsoft::WRL::ComPtr<ID3D11Resource> depthRes;
        depthSrv->GetResource(&depthRes);
        Microsoft::WRL::ComPtr<ID3D11Texture2D> depthTex;
        if (depthRes && SUCCEEDED(depthRes.As(&depthTex))) {
            D3D11_TEXTURE2D_DESC dd{};
            depthTex->GetDesc(&dd);
            if ((dd.Format == DXGI_FORMAT_R32_FLOAT || dd.Format == DXGI_FORMAT_R32_TYPELESS) &&
                dd.Width == rW && dd.Height == rH && dd.SampleDesc.Count == 1 &&
                ensurePrevDepthTexture(rW, rH)) {
                context->CopyResource(prevDepthTex_.Get(), depthTex.Get());
                hasPrevDepthCopy_ = true;
            } else {
                hasPrevDepthCopy_ = false;
            }
        }
    } else {
        hasPrevDepthCopy_ = false;
    }

    // -------------------------------------------------------------------------
    // Pass 3 (optional, strictly outside history loop): PostRCAS & DebugView
    // When !zeroCopyPingPong, PostRCAS is folded into ps_taa_blit to save a full-screen pass.
    // -------------------------------------------------------------------------
    const bool runRcas =
        zeroCopyPingPong && (debugView == 0) && (rcasSharpness > 1e-4f) && ensurePostTexture(true);
    if (runRcas) {
        ScopedGpuProfileZone gpuZone(context, device_, GpuProfileZone::TaaPostBlit);
        TaaPostRcasCB rcasCb{};
        rcasCb.resolution[0] = static_cast<float>(width);
        rcasCb.resolution[1] = static_cast<float>(height);
        rcasCb.sharpness = rcasSharpness;
        rcasCb.effectiveHdr = effectiveHdr ? 1.0f : 0.0f;
        {
            D3D11_MAPPED_SUBRESOURCE m{};
            if (SUCCEEDED(context->Map(postRcasCb_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m)) && m.pData) {
                std::memcpy(m.pData, &rcasCb, sizeof(rcasCb));
                context->Unmap(postRcasCb_.Get(), 0);
            }
        }

        ID3D11Buffer* cb = postRcasCb_.Get();
        ID3D11ShaderResourceView* srvs[2] = {
            historySrv_[historyReadIdx_].Get(),
            historyAuxSrv_[historyReadIdx_].Get()
        };
        ID3D11UnorderedAccessView* uav = postUav_.Get();

        context->CSSetShader((useSdrShaders && postRcasSdrCs_) ? postRcasSdrCs_.Get() : postRcasCs_.Get(), nullptr, 0);
        context->CSSetConstantBuffers(0, 1, &cb);
        context->CSSetShaderResources(0, 2, srvs);
        context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
        context->Dispatch((width + 7u) / 8u, (height + 7u) / 8u, 1u);

        ID3D11UnorderedAccessView* nullUav = nullptr;
        ID3D11ShaderResourceView* nullSrvs[2]{};
        ID3D11Buffer* nullCb = nullptr;
        context->CSSetUnorderedAccessViews(0, 1, &nullUav, nullptr);
        context->CSSetShaderResources(0, 2, nullSrvs);
        context->CSSetConstantBuffers(0, 1, &nullCb);
        context->CSSetShader(nullptr, nullptr, 0);

        displayTexture_ = postTex_.Get();
        displaySrv_ = postSrv_.Get();
    }

    if (zeroCopyPingPong) {
        if (debugView != 0 && ensurePostTexture(true)) {
            TaaBlitCB bcb{};
            bcb.outputRes[0] = static_cast<float>(width);
            bcb.outputRes[1] = static_cast<float>(height);
            bcb.outputRes[2] = 1.0f / static_cast<float>(width);
            bcb.outputRes[3] = 1.0f / static_cast<float>(height);
            bcb.debugInfo[0] = static_cast<uint32_t>(debugView);
            {
                D3D11_MAPPED_SUBRESOURCE m{};
                if (SUCCEEDED(context->Map(blitCb_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m)) && m.pData) {
                    std::memcpy(m.pData, &bcb, sizeof(bcb));
                    context->Unmap(blitCb_.Get(), 0);
                }
            }

            ID3D11Buffer* cb = blitCb_.Get();
            ID3D11SamplerState* smp = pointSampler_.Get();
            ID3D11ShaderResourceView* srvs[3] = {
                historySrv_[historyReadIdx_].Get(),
                historyAuxSrv_[historyReadIdx_].Get(),
                prepassMetaSrv_.Get()
            };
            ID3D11UnorderedAccessView* uav = postUav_.Get();

            context->CSSetShader(debugCs_.Get(), nullptr, 0);
            context->CSSetConstantBuffers(0, 1, &cb);
            context->CSSetSamplers(0, 1, &smp);
            context->CSSetShaderResources(0, 3, srvs);
            context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
            context->Dispatch((width + 7u) / 8u, (height + 7u) / 8u, 1u);

            ID3D11UnorderedAccessView* nullUav = nullptr;
            ID3D11ShaderResourceView* nullSrvs[3]{};
            ID3D11SamplerState* nullSmp = nullptr;
            ID3D11Buffer* nullCb = nullptr;
            context->CSSetUnorderedAccessViews(0, 1, &nullUav, nullptr);
            context->CSSetShaderResources(0, 3, nullSrvs);
            context->CSSetSamplers(0, 1, &nullSmp);
            context->CSSetConstantBuffers(0, 1, &nullCb);
            context->CSSetShader(nullptr, nullptr, 0);

            displayTexture_ = postTex_.Get();
            displaySrv_ = postSrv_.Get();
        }
    } else {
        ScopedGpuProfileZone gpuZone(context, device_, GpuProfileZone::TaaPostBlit);
        // Blit final display image (with optional inline PostRCAS or DebugView) to caller's destinationRtv.
        TaaBlitCB bcb{};
        bcb.outputRes[0] = static_cast<float>(width);
        bcb.outputRes[1] = static_cast<float>(height);
        bcb.outputRes[2] = 1.0f / static_cast<float>(width);
        bcb.outputRes[3] = 1.0f / static_cast<float>(height);
        bcb.debugInfo[0] = static_cast<uint32_t>(debugView);
        bcb.rcasParams[0] = (debugView == 0) ? rcasSharpness : 0.0f;
        bcb.rcasParams[1] = effectiveHdr ? 1.0f : 0.0f;
        {
            D3D11_MAPPED_SUBRESOURCE m{};
            if (SUCCEEDED(context->Map(blitCb_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m)) && m.pData) {
                std::memcpy(m.pData, &bcb, sizeof(bcb));
                context->Unmap(blitCb_.Get(), 0);
            }
        }

        const D3D11_VIEWPORT vp{0.0f, 0.0f, static_cast<float>(width), static_cast<float>(height), 0.0f, 1.0f};
        context->RSSetViewports(1, &vp);
        context->RSSetState(nullptr);
        context->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFF);
        context->OMSetDepthStencilState(nullptr, 0);
        context->OMSetRenderTargets(1, &targetRtv, nullptr);
        context->IASetInputLayout(nullptr);
        context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        context->VSSetShader(blitVs_.Get(), nullptr, 0);
        context->PSSetShader((useSdrShaders && blitSdrPs_) ? blitSdrPs_.Get() : blitPs_.Get(), nullptr, 0);
        context->GSSetShader(nullptr, nullptr, 0);

        ID3D11Buffer* cb = blitCb_.Get();
        ID3D11SamplerState* smp = pointSampler_.Get();
        ID3D11ShaderResourceView* srvs[3] = {
            displaySrv_,
            historyAuxSrv_[historyReadIdx_].Get(),
            prepassMetaSrv_.Get()
        };
        context->PSSetConstantBuffers(0, 1, &cb);
        context->PSSetSamplers(0, 1, &smp);
        context->PSSetShaderResources(0, 3, srvs);

        context->Draw(3, 0);

        ID3D11ShaderResourceView* nullSrvs[3]{};
        ID3D11RenderTargetView* nullRtv = nullptr;
        context->PSSetShaderResources(0, 3, nullSrvs);
        context->OMSetRenderTargets(1, &nullRtv, nullptr);
    }

    if (framesSinceReset_ < 1000u) {
        ++framesSinceReset_;
    }

    return true;
}

bool TaaPass::renderBasic(ID3D11DeviceContext* context,
    ID3D11ShaderResourceView* currentFrameSrv,
    ID3D11ShaderResourceView* motionVectorsSrv,
    ID3D11RenderTargetView* destinationRtv,
    ID3D11Texture2D* destinationTexture,
    uint32_t width,
    uint32_t height,
    float jitterX,
    float jitterY,
    bool reset,
    uint32_t renderWidth,
    uint32_t renderHeight,
    bool callerRestoresState,
    DXGI_FORMAT preferredFormat,
    const BasicTaaInlineMotionConfig* inlineMotion) {
    if (!device_ || !context || !currentFrameSrv || !basicResolveCs_ || width == 0 || height == 0) {
        return false;
    }

    const uint32_t rW = (renderWidth > 0) ? renderWidth : width;
    const uint32_t rH = (renderHeight > 0) ? renderHeight : height;

    if (currentFrameSrv != cachedColorDescSrv_ || rW != cachedColorDescW_ || rH != cachedColorDescH_) {
        cachedColorIsFloat_ = false;
        Microsoft::WRL::ComPtr<ID3D11Resource> colorRes;
        currentFrameSrv->GetResource(&colorRes);
        Microsoft::WRL::ComPtr<ID3D11Texture2D> colorTex;
        if (colorRes && SUCCEEDED(colorRes.As(&colorTex))) {
            D3D11_TEXTURE2D_DESC cd{};
            colorTex->GetDesc(&cd);
            cachedColorIsFloat_ = isFloatColorFormat(cd.Format);
        }
        cachedColorDescSrv_ = currentFrameSrv;
        cachedColorDescW_ = rW;
        cachedColorDescH_ = rH;
    }
    const DXGI_FORMAT desiredHistoryFmt =
        (!cachedColorIsFloat_ && preferredFormat != DXGI_FORMAT_UNKNOWN &&
         !isFloatColorFormat(preferredFormat) && supportsR10G10B10A2Uav_)
            ? DXGI_FORMAT_R10G10B10A2_UNORM
            : kHistoryFormat;

    if (!ensureOutputResources(width, height, desiredHistoryFmt, /*needAux=*/false)) {
        return false;
    }

    const bool zeroCopyPingPong = (destinationTexture == nullptr && destinationRtv == nullptr);
    ID3D11RenderTargetView* targetRtv = destinationRtv;
    if (!zeroCopyPingPong && !targetRtv && destinationTexture) {
        if (cachedDestTexture_ != destinationTexture || !cachedDestRtv_) {
            cachedDestRtv_.Reset();
            cachedDestTexture_ = nullptr;
            if (FAILED(device_->CreateRenderTargetView(destinationTexture, nullptr, &cachedDestRtv_))) {
                return false;
            }
            cachedDestTexture_ = destinationTexture;
        }
        targetRtv = cachedDestRtv_.Get();
    }
    if (!zeroCopyPingPong && !targetRtv) return false;

    const bool performReset = reset || resetRequested_;
    resetRequested_ = false;
    if (performReset) {
        framesSinceReset_ = 0;
    }

    const uint32_t readIdx = historyReadIdx_;
    const uint32_t writeIdx = readIdx ^ 1u;

    ScopedTaaPipelineState stateGuard(callerRestoresState ? nullptr : context);

    InlineMotionConstants inlineCb{};
    ID3D11ShaderResourceView* inlineStencilSrv = nullptr;
    bool useInlineMv = false;
    if (inlineMotion && inlineMotion->depthSrv && supportsInlineBasicMotion()) {
        inlineStencilSrv = inlineMotion->stencilSrv;
        if (!inlineStencilSrv) {
            Microsoft::WRL::ComPtr<ID3D11Resource> depthRes;
            inlineMotion->depthSrv->GetResource(&depthRes);
            if (depthRes) {
                for (int i = 0; i < 2; ++i) {
                    if (cachedInlineStencilSrv_[i] && cachedInlineStencilRes_[i] == depthRes.Get()) {
                        inlineStencilSrv = cachedInlineStencilSrv_[i].Get();
                        break;
                    }
                }
                if (!inlineStencilSrv) {
                    D3D11_SHADER_RESOURCE_VIEW_DESC stDesc{};
                    stDesc.Format = DXGI_FORMAT_X32_TYPELESS_G8X24_UINT;
                    stDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
                    stDesc.Texture2D.MipLevels = 1;
                    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> createdSrv;
                    if (SUCCEEDED(device_->CreateShaderResourceView(depthRes.Get(), &stDesc, &createdSrv))) {
                        const int slot = cachedInlineStencilNext_ & 1;
                        cachedInlineStencilSrv_[slot] = createdSrv;
                        cachedInlineStencilRes_[slot] = depthRes.Get();
                        cachedInlineStencilNext_ = slot ^ 1;
                        inlineStencilSrv = createdSrv.Get();
                    }
                }
            }
        }
        useInlineMv = buildInlineMotionConstants(
            inlineMotion->cameraNow, inlineMotion->cameraPrevious,
            rW, rH, jitterX, jitterY,
            inlineMotion->zeroTranslation,
            inlineMotion->clampCockpit,
            inlineMotion->inSrv,
            inlineMotion->viewmodelNearScale,
            inlineStencilSrv != nullptr,
            inlineCb);
    }

    BasicTaaCB bcb{};
    bcb.outputRes[0] = static_cast<float>(width);
    bcb.outputRes[1] = static_cast<float>(height);
    bcb.outputRes[2] = 1.0f / static_cast<float>(width);
    bcb.outputRes[3] = 1.0f / static_cast<float>(height);
    bcb.renderRes[0] = static_cast<float>(rW);
    bcb.renderRes[1] = static_cast<float>(rH);
    bcb.renderRes[2] = 1.0f / static_cast<float>(rW);
    bcb.renderRes[3] = 1.0f / static_cast<float>(rH);
    bcb.params[0] = jitterX;
    bcb.params[1] = jitterY;
    bcb.params[2] = performReset ? 1.0f : 0.0f;
    bcb.params[3] = (useInlineMv || motionVectorsSrv != nullptr) ? 1.0f : 0.0f;
    {
        D3D11_MAPPED_SUBRESOURCE m{};
        if (SUCCEEDED(context->Map(basicResolveCb_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m)) && m.pData) {
            std::memcpy(m.pData, &bcb, sizeof(bcb));
            context->Unmap(basicResolveCb_.Get(), 0);
        }
    }
    if (useInlineMv) {
        D3D11_MAPPED_SUBRESOURCE m{};
        if (SUCCEEDED(context->Map(basicInlineMotionCb_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m)) && m.pData) {
            std::memcpy(m.pData, &inlineCb, sizeof(inlineCb));
            context->Unmap(basicInlineMotionCb_.Get(), 0);
        }
    }

    ID3D11Buffer* cbs[2] = { basicResolveCb_.Get(), useInlineMv ? basicInlineMotionCb_.Get() : nullptr };
    ID3D11SamplerState* smp = linearSampler_.Get();
    ID3D11ShaderResourceView* srvs[4] = {
        currentFrameSrv,
        historySrv_[readIdx].Get(),
        useInlineMv ? inlineMotion->depthSrv : motionVectorsSrv,
        useInlineMv ? inlineStencilSrv : nullptr
    };
    ID3D11UnorderedAccessView* uav = historyUav_[writeIdx].Get();

    const bool useSdrShaders = (!cachedColorIsFloat_ && historyFormat_ == DXGI_FORMAT_R10G10B10A2_UNORM);
    ID3D11ComputeShader* activeCs = useInlineMv
        ? ((useSdrShaders && basicResolveInlineMvSdrCs_) ? basicResolveInlineMvSdrCs_.Get() : basicResolveInlineMvCs_.Get())
        : ((useSdrShaders && basicResolveSdrCs_) ? basicResolveSdrCs_.Get() : basicResolveCs_.Get());
    context->CSSetShader(activeCs, nullptr, 0);
    context->CSSetConstantBuffers(0, useInlineMv ? 2u : 1u, cbs);
    context->CSSetSamplers(0, 1, &smp);
    context->CSSetShaderResources(0, useInlineMv ? 4u : 3u, srvs);
    context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
    context->Dispatch((width + 7u) / 8u, (height + 7u) / 8u, 1u);

    ID3D11UnorderedAccessView* nullUav = nullptr;
    ID3D11ShaderResourceView* nullSrvs[4]{};
    ID3D11SamplerState* nullSmp = nullptr;
    ID3D11Buffer* nullCbs[2]{};
    context->CSSetUnorderedAccessViews(0, 1, &nullUav, nullptr);
    context->CSSetShaderResources(0, useInlineMv ? 4u : 3u, nullSrvs);
    context->CSSetSamplers(0, 1, &nullSmp);
    context->CSSetConstantBuffers(0, useInlineMv ? 2u : 1u, nullCbs);
    context->CSSetShader(nullptr, nullptr, 0);

    historyReadIdx_ = writeIdx;
    displayTexture_ = historyTexture_[historyReadIdx_].Get();
    displaySrv_ = historySrv_[historyReadIdx_].Get();

    if (!zeroCopyPingPong) {
        blitLatestToRtv(context, targetRtv, width, height, /*callerRestoresState=*/true);
    }

    if (framesSinceReset_ < 1000u) {
        ++framesSinceReset_;
    }
    return true;
}

bool TaaPass::blitLatestToRtv(ID3D11DeviceContext* context,
    ID3D11RenderTargetView* targetRtv,
    uint32_t width,
    uint32_t height,
    bool callerRestoresState) {
    if (!device_ || !context || !targetRtv || !displaySrv_ || !blitVs_ || !blitPs_ ||
        !blitCb_ || !pointSampler_ || width == 0 || height == 0) {
        return false;
    }

    ScopedTaaPipelineState stateGuard(callerRestoresState ? nullptr : context);

    TaaBlitCB blitCb{};
    blitCb.outputRes[0] = static_cast<float>(width);
    blitCb.outputRes[1] = static_cast<float>(height);
    blitCb.outputRes[2] = 1.0f / static_cast<float>(width);
    blitCb.outputRes[3] = 1.0f / static_cast<float>(height);
    blitCb.debugInfo[0] = 0u;
    blitCb.rcasParams[0] = 0.0f;
    blitCb.rcasParams[1] = 0.0f;
    {
        D3D11_MAPPED_SUBRESOURCE m{};
        if (SUCCEEDED(context->Map(blitCb_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m)) && m.pData) {
            std::memcpy(m.pData, &blitCb, sizeof(blitCb));
            context->Unmap(blitCb_.Get(), 0);
        }
    }

    const bool useSdrShaders = (!cachedColorIsFloat_ && historyFormat_ == DXGI_FORMAT_R10G10B10A2_UNORM);
    const D3D11_VIEWPORT vp{0.0f, 0.0f, static_cast<float>(width), static_cast<float>(height), 0.0f, 1.0f};
    context->RSSetViewports(1, &vp);
    context->RSSetState(nullptr);
    context->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFF);
    context->OMSetDepthStencilState(nullptr, 0);
    context->OMSetRenderTargets(1, &targetRtv, nullptr);
    context->IASetInputLayout(nullptr);
    context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    context->VSSetShader(blitVs_.Get(), nullptr, 0);
    context->PSSetShader((useSdrShaders && blitSdrPs_) ? blitSdrPs_.Get() : blitPs_.Get(), nullptr, 0);
    context->GSSetShader(nullptr, nullptr, 0);

    ID3D11Buffer* psCb = blitCb_.Get();
    ID3D11SamplerState* psSmp = pointSampler_.Get();
    ID3D11ShaderResourceView* psSrvs[3] = { displaySrv_, nullptr, nullptr };
    context->PSSetConstantBuffers(0, 1, &psCb);
    context->PSSetSamplers(0, 1, &psSmp);
    context->PSSetShaderResources(0, 3, psSrvs);

    context->Draw(3, 0);

    ID3D11ShaderResourceView* nullPsSrvs[3]{};
    ID3D11RenderTargetView* nullRtv = nullptr;
    context->PSSetShaderResources(0, 3, nullPsSrvs);
    context->OMSetRenderTargets(1, &nullRtv, nullptr);
    return true;
}

} // namespace edpe
