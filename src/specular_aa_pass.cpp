#include "specular_aa_pass.h"
#include "specular_aa_shader.h"

#include "d3d_compile_flags.h"
#include "log.h"
#include "renderdoc_support.h"
#include "shader_cache.h"

#include <d3dcompiler.h>
#include <algorithm>
#include <cstdio>
#include <cstring>

namespace edpe {

namespace {

bool isSameComIdentity(IUnknown* a, IUnknown* b) {
    if (!a || !b) return false;
    if (a == b) return true;
    Microsoft::WRL::ComPtr<IUnknown> unkA, unkB;
    if (FAILED(a->QueryInterface(IID_PPV_ARGS(&unkA))) ||
        FAILED(b->QueryInterface(IID_PPV_ARGS(&unkB)))) {
        return false;
    }
    return unkA.Get() == unkB.Get();
}

bool viewReferencesTexture(ID3D11View* view, IUnknown* targetUnk) {
    if (!view || !targetUnk) return false;
    Microsoft::WRL::ComPtr<ID3D11Resource> res;
    view->GetResource(&res);
    if (!res) return false;
    Microsoft::WRL::ComPtr<IUnknown> resUnk;
    if (FAILED(res->QueryInterface(IID_PPV_ARGS(&resUnk)))) return false;
    return resUnk.Get() == targetUnk;
}

template <size_t N>
bool anyViewReferencesTexture(ID3D11ShaderResourceView* const (&srvs)[N], IUnknown* targetUnk) {
    for (size_t i = 0; i < N; ++i) {
        if (viewReferencesTexture(srvs[i], targetUnk)) return true;
    }
    return false;
}

template <typename T, size_t N>
void releaseComArray(T* (&arr)[N]) {
    for (size_t i = 0; i < N; ++i) {
        if (arr[i]) {
            arr[i]->Release();
            arr[i] = nullptr;
        }
    }
}

// Verifies that liveRtv0Tex is not currently bound as an RTV, OM/CS UAV, or SRV (VS/PS/CS)
// so a direct CS UAV write can never trigger an RTV<->UAV or SRV<->UAV hazard or silently
// unbind Cobra's live shader resource views without using SwapDeviceContextState.
bool isTextureBoundOnContext(ID3D11DeviceContext* context, ID3D11Texture2D* tex) {
    if (!context || !tex) return true;
    Microsoft::WRL::ComPtr<IUnknown> targetUnk;
    if (FAILED(tex->QueryInterface(IID_PPV_ARGS(&targetUnk))) || !targetUnk) return true;

    bool bound = false;

    ID3D11RenderTargetView* rtvs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT]{};
    ID3D11UnorderedAccessView* omUavs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT]{};
    context->OMGetRenderTargetsAndUnorderedAccessViews(
        D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, rtvs, nullptr,
        0, D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, omUavs);
    for (UINT i = 0; i < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT && !bound; ++i) {
        if (viewReferencesTexture(rtvs[i], targetUnk.Get()) ||
            viewReferencesTexture(omUavs[i], targetUnk.Get())) {
            bound = true;
        }
    }
    releaseComArray(rtvs);
    releaseComArray(omUavs);

    if (!bound) {
        ID3D11UnorderedAccessView* csUavs[D3D11_PS_CS_UAV_REGISTER_COUNT]{};
        context->CSGetUnorderedAccessViews(0, D3D11_PS_CS_UAV_REGISTER_COUNT, csUavs);
        for (UINT i = 0; i < D3D11_PS_CS_UAV_REGISTER_COUNT && !bound; ++i) {
            if (viewReferencesTexture(csUavs[i], targetUnk.Get())) bound = true;
        }
        releaseComArray(csUavs);
    }

    if (!bound) {
        ID3D11ShaderResourceView* psSrvs[D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT]{};
        context->PSGetShaderResources(0, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT, psSrvs);
        bound = anyViewReferencesTexture(psSrvs, targetUnk.Get());
        releaseComArray(psSrvs);
    }
    if (!bound) {
        ID3D11ShaderResourceView* csSrvs[D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT]{};
        context->CSGetShaderResources(0, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT, csSrvs);
        bound = anyViewReferencesTexture(csSrvs, targetUnk.Get());
        releaseComArray(csSrvs);
    }
    if (!bound) {
        ID3D11ShaderResourceView* vsSrvs[D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT]{};
        context->VSGetShaderResources(0, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT, vsSrvs);
        bound = anyViewReferencesTexture(vsSrvs, targetUnk.Get());
        releaseComArray(vsSrvs);
    }

    return bound;
}

} // namespace

bool SpecularAaPass::initialize(ID3D11Device* device, ID3D11DeviceContext* context) {
    if (!device || !context || device_ ||
        device->GetFeatureLevel() < D3D_FEATURE_LEVEL_11_0 ||
        context->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE) {
        return false;
    }

    const UINT compileFlags = edpe::d3dCompileOptFlags();
    Microsoft::WRL::ComPtr<ID3DBlob> csBlob;
    Microsoft::WRL::ComPtr<ID3DBlob> errBlob;
    const HRESULT compileHr = edpe::compileShaderCached(
        kSpecularAaShader, sizeof(kSpecularAaShader) - 1,
        nullptr, nullptr, nullptr, "cs_main", "cs_5_0", compileFlags, 0, &csBlob, &errBlob);
    if (FAILED(compileHr) || !csBlob) {
        if (errBlob && errBlob->GetBufferPointer() && errBlob->GetBufferSize() > 0) {
            const char* err = static_cast<const char*>(errBlob->GetBufferPointer());
            const int maxErrLen = static_cast<int>((std::min)(errBlob->GetBufferSize(), size_t{400}));
            wchar_t wmsg[512];
            swprintf_s(wmsg, L"EDPE: SpecularAaPass shader compile failed (0x%08X): %.*hs",
                       static_cast<unsigned>(compileHr), maxErrLen, err);
            EdpeLog(wmsg);
        }
        shutdown();
        return false;
    }
    if (FAILED(device->CreateComputeShader(csBlob->GetBufferPointer(), csBlob->GetBufferSize(),
            nullptr, &computeShader_))) {
        shutdown();
        return false;
    }

    D3D11_BUFFER_DESC cbDesc{};
    cbDesc.ByteWidth = 32;
    cbDesc.Usage = D3D11_USAGE_DYNAMIC;
    cbDesc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    cbDesc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    if (FAILED(device->CreateBuffer(&cbDesc, nullptr, &constants_))) {
        shutdown();
        return false;
    }

    const float oneDepth = 1.0f;
    D3D11_TEXTURE2D_DESC td{};
    td.Width = 1;
    td.Height = 1;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R32_FLOAT;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_IMMUTABLE;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA initData{&oneDepth, 4, 4};
    if (FAILED(device->CreateTexture2D(&td, &initData, &dummyDepthTex_)) ||
        FAILED(device->CreateShaderResourceView(dummyDepthTex_.Get(), nullptr, &dummyDepthSrv_))) {
        shutdown();
        return false;
    }

    const uint32_t zeroMaterial = 0u;
    D3D11_TEXTURE2D_DESC md{};
    md.Width = 1;
    md.Height = 1;
    md.MipLevels = 1;
    md.ArraySize = 1;
    md.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    md.SampleDesc.Count = 1;
    md.Usage = D3D11_USAGE_IMMUTABLE;
    md.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA matInitData{&zeroMaterial, 4, 4};
    if (FAILED(device->CreateTexture2D(&md, &matInitData, &dummyMaterialTex_)) ||
        FAILED(device->CreateShaderResourceView(dummyMaterialTex_.Get(), nullptr, &dummyMaterialSrv_))) {
        shutdown();
        return false;
    }

    device_ = device;
    context_ = context;
    return true;
}

void SpecularAaPass::clearLiveUavCache() {
    for (auto& entry : liveUavCache_) {
        entry.uav.Reset();
        entry.tex.Reset();
    }
    liveUavNextSlot_ = 0;
    liveWidth_ = 0;
    liveHeight_ = 0;
    liveFormat_ = DXGI_FORMAT_UNKNOWN;
}

void SpecularAaPass::onResize() {
    clearLiveUavCache();
    scratchUav_.Reset();
    scratchTex_.Reset();
    width_ = 0;
    height_ = 0;
    format_ = DXGI_FORMAT_UNKNOWN;
}

void SpecularAaPass::shutdown() {
    onResize();
    dummyMaterialSrv_.Reset();
    dummyMaterialTex_.Reset();
    dummyDepthSrv_.Reset();
    dummyDepthTex_.Reset();
    constants_.Reset();
    computeShader_.Reset();
    context_.Reset();
    device_.Reset();
    loggedResearchGate_ = false;
    loggedGateSkip_ = false;
    loggedDirectUav_ = false;
    loggedHasDepth_ = false;
    loggedHasMaterial_ = false;
    loggedWidth_ = 0;
    loggedHeight_ = 0;
    loggedActiveTriggerTag_.clear();
    loggedSkipTriggerTag_.clear();
    loggedSkipReason_.clear();
}

ID3D11UnorderedAccessView* SpecularAaPass::getOrCreateLiveUav(ID3D11Texture2D* liveRtv0Tex,
                                                              DXGI_FORMAT uavFormat) {
    if (!device_ || !liveRtv0Tex || uavFormat != DXGI_FORMAT_R10G10B10A2_UNORM) {
        return nullptr;
    }
    for (auto& entry : liveUavCache_) {
        if (entry.tex.Get() == liveRtv0Tex && entry.uav) {
            return entry.uav.Get();
        }
    }

    D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
    uavDesc.Format = uavFormat;
    uavDesc.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
    uavDesc.Texture2D.MipSlice = 0;

    Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> newUav;
    if (FAILED(device_->CreateUnorderedAccessView(liveRtv0Tex, &uavDesc, &newUav)) || !newUav) {
        return nullptr;
    }

    auto& slot = liveUavCache_[liveUavNextSlot_];
    slot.uav.Reset();
    slot.tex = liveRtv0Tex;
    slot.uav = newUav;
    liveUavNextSlot_ = (liveUavNextSlot_ + 1u) % kLiveUavCacheSize;
    return slot.uav.Get();
}

bool SpecularAaPass::ensureScratch(uint32_t width, uint32_t height, DXGI_FORMAT format) {
    if (!device_ || width == 0 || height == 0 || format != DXGI_FORMAT_R10G10B10A2_UNORM) {
        return false;
    }
    if (scratchTex_ && scratchUav_ && width_ == width && height_ == height && format_ == format) {
        return true;
    }
    scratchUav_.Reset();
    scratchTex_.Reset();
    width_ = 0;
    height_ = 0;
    format_ = DXGI_FORMAT_UNKNOWN;

    D3D11_TEXTURE2D_DESC td{};
    td.Width = width;
    td.Height = height;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = format;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_UNORDERED_ACCESS;

    if (FAILED(device_->CreateTexture2D(&td, nullptr, &scratchTex_)) ||
        FAILED(device_->CreateUnorderedAccessView(scratchTex_.Get(), nullptr, &scratchUav_))) {
        scratchUav_.Reset();
        scratchTex_.Reset();
        return false;
    }
    edpe::SetD3D11DebugName(scratchTex_.Get(), "EDPE_SpecularAA_ScratchRTV0");
    width_ = width;
    height_ = height;
    format_ = format;
    return true;
}

bool SpecularAaPass::dispatch(ID3D11DeviceContext* context,
                              const GBufferFrameInputs& gbuffer,
                              uint64_t expectedFrame,
                              ID3D11Texture2D* liveRtv0Tex,
                              bool isLoadingOrMenu,
                              const SpecularAaParams& params,
                              const char* triggerTag) {
    const char* resolvedTrigger = (triggerTag && triggerTag[0] != '\0') ? triggerTag : "unknown";
    if (!device_ || !context || !context_ || !computeShader_ || !liveRtv0Tex) {
        return false;
    }
    if (!isSameComIdentity(context, context_.Get())) {
        return false;
    }

    Microsoft::WRL::ComPtr<ID3D11Device> rtv0Dev;
    liveRtv0Tex->GetDevice(&rtv0Dev);
    if (!isSameComIdentity(rtv0Dev.Get(), device_.Get())) return false;

    D3D11_TEXTURE2D_DESC rtv0Desc{};
    liveRtv0Tex->GetDesc(&rtv0Desc);
    if (rtv0Desc.SampleDesc.Count != 1 || rtv0Desc.MipLevels != 1 || rtv0Desc.ArraySize != 1) {
        return false;
    }

    // Cobra allocates RTV0 as R10G10B10A2_TYPELESS; both direct UAV creation with an explicit
    // R10G10B10A2_UNORM view desc and CopyResource fallback are valid within the typeless family.
    const DXGI_FORMAT effectiveRtv0Format =
        (rtv0Desc.Format == DXGI_FORMAT_R10G10B10A2_TYPELESS)
            ? DXGI_FORMAT_R10G10B10A2_UNORM
            : rtv0Desc.Format;

    const auto gate = evaluateSpecularAaGate(
        gbuffer, expectedFrame, rtv0Desc.Width, rtv0Desc.Height,
        true, static_cast<uint32_t>(effectiveRtv0Format), isLoadingOrMenu, params);
    if (!gate.shouldRun) {
        if (params.enabled && !isLoadingOrMenu) {
            const char* reason = gate.reason ? gate.reason : "unknown";
            if (!loggedGateSkip_ || loggedSkipReason_ != reason || loggedSkipTriggerTag_ != resolvedTrigger) {
                loggedGateSkip_ = true;
                loggedSkipReason_ = reason;
                loggedSkipTriggerTag_ = resolvedTrigger;
                wchar_t msg[256];
                swprintf_s(msg,
                    L"EDPE: Phase 18.2b Geometric Specular AA skipped (trigger=%hs reason=%hs)",
                    resolvedTrigger, reason);
                EdpeLog(msg);
            }
        }
        return false;
    }

    // Release cached strong RTV0 refs immediately if Cobra reallocates G-Buffer dimensions/format
    // dynamically without triggering a swapchain ResizeBuffers.
    if (rtv0Desc.Width != liveWidth_ ||
        rtv0Desc.Height != liveHeight_ ||
        effectiveRtv0Format != liveFormat_) {
        clearLiveUavCache();
        liveWidth_ = rtv0Desc.Width;
        liveHeight_ = rtv0Desc.Height;
        liveFormat_ = effectiveRtv0Format;
    }

    // Prefer direct UAV writes into Cobra's live RTV0 when it supports UAV, is distinct from the
    // input snapshot SRV, and is not currently bound on any active pipeline slot.
    ID3D11UnorderedAccessView* targetUav = nullptr;
    bool usingDirectUav = false;
    if ((rtv0Desc.BindFlags & D3D11_BIND_UNORDERED_ACCESS) != 0 &&
        liveRtv0Tex != gbuffer.packedNormalsTex &&
        !isTextureBoundOnContext(context, liveRtv0Tex)) {
        targetUav = getOrCreateLiveUav(liveRtv0Tex, effectiveRtv0Format);
        usingDirectUav = (targetUav != nullptr);
    }

    if (!usingDirectUav) {
        if (!ensureScratch(rtv0Desc.Width, rtv0Desc.Height, effectiveRtv0Format)) {
            return false;
        }
        targetUav = scratchUav_.Get();
    }

    const bool hasDepth = (gbuffer.depthSrv != nullptr);
    const bool hasMaterial = (gbuffer.materialSrv != nullptr);
    struct SpecAaCb {
        uint32_t dims[4];
        float params[4];
    };
    SpecAaCb cb{};
    cb.dims[0] = rtv0Desc.Width;
    cb.dims[1] = rtv0Desc.Height;
    cb.dims[2] = static_cast<uint32_t>(gbuffer.encoding.normalEncoding);
    cb.dims[3] = 0u;
    cb.params[0] = std::clamp(params.varianceScale, 0.0f, 1.0f);
    cb.params[1] = std::clamp(params.maxKernelVariance, 0.0f, 1.0f);
    cb.params[2] = hasDepth ? 1.0f : 0.0f;
    cb.params[3] = hasMaterial ? 1.0f : 0.0f;

    {
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (FAILED(context->Map(constants_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped)) || !mapped.pData) {
            return false;
        }
        std::memcpy(mapped.pData, &cb, sizeof(cb));
        context->Unmap(constants_.Get(), 0);
    }

    loggedGateSkip_ = false;
    loggedSkipReason_.clear();
    loggedSkipTriggerTag_.clear();

    if (!loggedResearchGate_ ||
        loggedDirectUav_ != usingDirectUav ||
        loggedHasDepth_ != hasDepth ||
        loggedHasMaterial_ != hasMaterial ||
        loggedWidth_ != rtv0Desc.Width ||
        loggedHeight_ != rtv0Desc.Height ||
        loggedActiveTriggerTag_ != resolvedTrigger) {
        loggedResearchGate_ = true;
        loggedDirectUav_ = usingDirectUav;
        loggedHasDepth_ = hasDepth;
        loggedHasMaterial_ = hasMaterial;
        loggedWidth_ = rtv0Desc.Width;
        loggedHeight_ = rtv0Desc.Height;
        loggedActiveTriggerTag_ = resolvedTrigger;
        wchar_t msg[320];
        swprintf_s(msg,
            L"EDPE: Phase 18.2b Geometric Specular AA active (87f7a0b RTV0.r r^2 + var*(1-F0) A/B test) trigger=%.32hs %ux%u RTV0 fmt=%u uav=%u directUav=%u hasDepth=%u hasMat=%u dxbcVerified=%u normalEnc=%u",
            resolvedTrigger,
            rtv0Desc.Width, rtv0Desc.Height,
            static_cast<unsigned>(rtv0Desc.Format),
            gbuffer.rtv0SupportsUav ? 1u : 0u,
            usingDirectUav ? 1u : 0u,
            hasDepth ? 1u : 0u,
            hasMaterial ? 1u : 0u,
            gbuffer.encoding.dxbcVerified ? 1u : 0u,
            static_cast<unsigned>(gbuffer.encoding.normalEncoding));
        EdpeLog(msg);
    }

    // Save/restore only CS pipeline state directly on the context (never call
    // SwapDeviceContextState mid-frame, as it swaps CContext's vtable and unhooks observers).
    Microsoft::WRL::ComPtr<ID3D11ComputeShader> origCs;
    ID3D11Buffer* origCsCb[1] = {nullptr};
    ID3D11ShaderResourceView* origCsSrvs[3] = {nullptr, nullptr, nullptr};
    ID3D11UnorderedAccessView* origCsUav[1] = {nullptr};
    context->CSGetShader(origCs.GetAddressOf(), nullptr, nullptr);
    context->CSGetConstantBuffers(0, 1, origCsCb);
    context->CSGetShaderResources(0, 3, origCsSrvs);
    context->CSGetUnorderedAccessViews(0, 1, origCsUav);

    ID3D11Buffer* cbs[1] = {constants_.Get()};
    ID3D11ShaderResourceView* srvs[3] = {
        gbuffer.packedNormalsSrv,
        hasDepth ? gbuffer.depthSrv : dummyDepthSrv_.Get(),
        hasMaterial ? gbuffer.materialSrv : dummyMaterialSrv_.Get(),
    };
    ID3D11UnorderedAccessView* uavs[1] = {targetUav};
    const UINT keepCount = UINT(-1);

    context->CSSetShader(computeShader_.Get(), nullptr, 0);
    context->CSSetConstantBuffers(0, 1, cbs);
    context->CSSetShaderResources(0, 3, srvs);
    context->CSSetUnorderedAccessViews(0, 1, uavs, &keepCount);

    const UINT gx = (rtv0Desc.Width + 7u) / 8u;
    const UINT gy = (rtv0Desc.Height + 7u) / 8u;
    context->Dispatch(gx, gy, 1u);

    ID3D11UnorderedAccessView* nullUav[1] = {nullptr};
    ID3D11ShaderResourceView* nullSrvs[3] = {nullptr, nullptr, nullptr};
    context->CSSetUnorderedAccessViews(0, 1, nullUav, &keepCount);
    context->CSSetShaderResources(0, 3, nullSrvs);

    if (!usingDirectUav) {
        // Fallback: copy filtered scratch RTV0 back into Cobra's live RTV0 before Pass 23 lighting.
        context->CopyResource(liveRtv0Tex, scratchTex_.Get());
    }

    context->CSSetConstantBuffers(0, 1, origCsCb);
    context->CSSetShaderResources(0, 3, origCsSrvs);
    context->CSSetUnorderedAccessViews(0, 1, origCsUav, &keepCount);
    context->CSSetShader(origCs.Get(), nullptr, 0);

    releaseComArray(origCsCb);
    releaseComArray(origCsSrvs);
    releaseComArray(origCsUav);
    return true;
}

} // namespace edpe
