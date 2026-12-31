#include "gbuffer_tracker.h"

#include "log.h"
#include "renderdoc_support.h"

#include <cstdio>

namespace edpe {

namespace {

bool extractTexture2DFromRtv(ID3D11RenderTargetView* rtv,
                             Microsoft::WRL::ComPtr<ID3D11Texture2D>& outTex,
                             D3D11_TEXTURE2D_DESC& outDesc,
                             DXGI_FORMAT& outViewFmt) {
    outTex.Reset();
    outViewFmt = DXGI_FORMAT_UNKNOWN;
    if (!rtv) return false;
    D3D11_RENDER_TARGET_VIEW_DESC vdesc{};
    rtv->GetDesc(&vdesc);
    Microsoft::WRL::ComPtr<ID3D11Resource> res;
    rtv->GetResource(&res);
    if (!res) return false;
    if (FAILED(res.As(&outTex)) || !outTex) return false;
    outTex->GetDesc(&outDesc);
    outViewFmt = (vdesc.Format != DXGI_FORMAT_UNKNOWN) ? vdesc.Format : outDesc.Format;
    return true;
}

bool sameDevice(ID3D11Resource* resource, ID3D11Device* device) {
    if (!resource || !device) return false;
    Microsoft::WRL::ComPtr<ID3D11Device> resDev;
    resource->GetDevice(&resDev);
    return resDev.Get() == device;
}

DXGI_FORMAT resolveDepthSrvFormat(DXGI_FORMAT fmt) {
    switch (fmt) {
        case DXGI_FORMAT_R32G8X24_TYPELESS:
            return DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
        case DXGI_FORMAT_R32_TYPELESS:
        case DXGI_FORMAT_R32_FLOAT:
            return DXGI_FORMAT_R32_FLOAT;
        case DXGI_FORMAT_R24G8_TYPELESS:
            return DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
        default:
            return DXGI_FORMAT_UNKNOWN;
    }
}

} // namespace

void GBufferTracker::observePrimaryMrtBind(ID3D11RenderTargetView* const* targets,
                                           UINT count,
                                           ID3D11Texture2D* depthTex,
                                           ID3D11ShaderResourceView* depthSrv,
                                           uint64_t frameIndex,
                                           uint32_t sceneCbByteWidth) {
    if (!targets || count < 4 || !targets[0] || !targets[1] || !targets[2] || !targets[3] || !depthTex) {
        return;
    }

    Microsoft::WRL::ComPtr<ID3D11Texture2D> rtv0, rtv1, rtv2, rtv3;
    D3D11_TEXTURE2D_DESC d0{}, d1{}, d2{}, d3{};
    DXGI_FORMAT vf0 = DXGI_FORMAT_UNKNOWN;
    DXGI_FORMAT vf1 = DXGI_FORMAT_UNKNOWN;
    DXGI_FORMAT vf2 = DXGI_FORMAT_UNKNOWN;
    DXGI_FORMAT vf3 = DXGI_FORMAT_UNKNOWN;
    if (!extractTexture2DFromRtv(targets[0], rtv0, d0, vf0) ||
        !extractTexture2DFromRtv(targets[1], rtv1, d1, vf1) ||
        !extractTexture2DFromRtv(targets[2], rtv2, d2, vf2) ||
        !extractTexture2DFromRtv(targets[3], rtv3, d3, vf3)) {
        return;
    }

    if (d0.Width == 0 || d0.Height == 0 ||
        d1.Width != d0.Width || d1.Height != d0.Height ||
        d2.Width != d0.Width || d2.Height != d0.Height ||
        d0.SampleDesc.Count != 1 || d1.SampleDesc.Count != 1 || d2.SampleDesc.Count != 1) {
        return;
    }
    // Validate RTV view formats rather than raw texture formats because Cobra allocates
    // G-Buffer textures as *_TYPELESS (e.g., R10G10B10A2_TYPELESS / R8G8B8A8_TYPELESS).
    if (vf0 != DXGI_FORMAT_R10G10B10A2_UNORM ||
        vf1 != DXGI_FORMAT_R8G8B8A8_UNORM ||
        vf2 != DXGI_FORMAT_R8G8B8A8_UNORM) {
        return;
    }

    observedRtv0_ = rtv0;
    observedRtv1_ = rtv1;
    observedRtv2_ = rtv2;
    observedRtv3_ = rtv3;
    observedRtv0ViewFmt_ = vf0;
    observedRtv1ViewFmt_ = vf1;
    observedRtv2ViewFmt_ = vf2;
    observedRtv3ViewFmt_ = vf3;
    observedDepth_ = depthTex;
    observedDepthSrv_ = depthSrv;
    observedFrame_ = frameIndex;
    observedSceneCbBytes_ = sceneCbByteWidth;
}

bool GBufferTracker::ensureCopyTarget(ID3D11Device* device,
                                      const D3D11_TEXTURE2D_DESC& srcDesc,
                                      DXGI_FORMAT srvFormat,
                                      Microsoft::WRL::ComPtr<ID3D11Texture2D>& dstTex,
                                      Microsoft::WRL::ComPtr<ID3D11ShaderResourceView>& dstSrv,
                                      const char* debugName) {
    if (!device || srcDesc.Width == 0 || srcDesc.Height == 0) return false;
    const DXGI_FORMAT resolvedSrvFmt = (srvFormat != DXGI_FORMAT_UNKNOWN) ? srvFormat : srcDesc.Format;
    if (dstTex && dstSrv) {
        D3D11_TEXTURE2D_DESC cur{};
        dstTex->GetDesc(&cur);
        D3D11_SHADER_RESOURCE_VIEW_DESC curSrv{};
        dstSrv->GetDesc(&curSrv);
        if (cur.Width == srcDesc.Width && cur.Height == srcDesc.Height &&
            cur.Format == srcDesc.Format && curSrv.Format == resolvedSrvFmt &&
            sameDevice(dstTex.Get(), device)) {
            return true;
        }
    }
    dstTex.Reset();
    dstSrv.Reset();

    D3D11_TEXTURE2D_DESC copyDesc = srcDesc;
    copyDesc.MipLevels = 1;
    copyDesc.ArraySize = 1;
    copyDesc.SampleDesc.Count = 1;
    copyDesc.SampleDesc.Quality = 0;
    copyDesc.Usage = D3D11_USAGE_DEFAULT;
    copyDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    copyDesc.CPUAccessFlags = 0;
    copyDesc.MiscFlags = 0;

    // Explicit SRV desc is mandatory when Cobra allocates *_TYPELESS G-Buffer textures.
    D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
    srvDesc.Format = resolvedSrvFmt;
    srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    srvDesc.Texture2D.MostDetailedMip = 0;
    srvDesc.Texture2D.MipLevels = 1;

    if (FAILED(device->CreateTexture2D(&copyDesc, nullptr, &dstTex)) ||
        FAILED(device->CreateShaderResourceView(dstTex.Get(), &srvDesc, &dstSrv))) {
        dstTex.Reset();
        dstSrv.Reset();
        return false;
    }
    edpe::SetD3D11DebugName(dstTex.Get(), debugName);
    return true;
}

bool GBufferTracker::latchAtPass10Exit(ID3D11DeviceContext* context,
                                       uint64_t frameIndex,
                                       bool captureAlbedo,
                                       bool captureNormalsMaterial,
                                       ID3D11Texture2D* emissiveTex,
                                       ID3D11ShaderResourceView* emissiveSrv,
                                       ID3D11ShaderResourceView* depthSrvOverride,
                                       bool captureDepth) {
    if (!context || observedFrame_ != frameIndex ||
        !observedRtv0_ || !observedRtv1_ || !observedRtv2_ || !observedDepth_) {
        return false;
    }

    D3D11_TEXTURE2D_DESC d0{}, d1{}, d2{}, d3{};
    observedRtv0_->GetDesc(&d0);
    observedRtv1_->GetDesc(&d1);
    observedRtv2_->GetDesc(&d2);
    if (observedRtv3_) observedRtv3_->GetDesc(&d3);

    const bool rtv0Uav = (d0.BindFlags & D3D11_BIND_UNORDERED_ACCESS) != 0;
    const bool rtv2Uav = (d2.BindFlags & D3D11_BIND_UNORDERED_ACCESS) != 0;

    if (!loggedAuditSummary_ || loggedWidth_ != d0.Width || loggedHeight_ != d0.Height) {
        loggedAuditSummary_ = true;
        loggedWidth_ = d0.Width;
        loggedHeight_ = d0.Height;
        wchar_t msg[256];
        swprintf_s(msg,
            L"EDPE: G-Buffer audit latch %ux%u RTV0=%u(bind=0x%X,uav=%u) RTV1=%u(bind=0x%X) RTV2=%u(bind=0x%X,uav=%u) RTV3=%u cb1=%uB",
            d0.Width, d0.Height,
            static_cast<unsigned>(d0.Format), d0.BindFlags, rtv0Uav ? 1u : 0u,
            static_cast<unsigned>(d1.Format), d1.BindFlags,
            static_cast<unsigned>(d2.Format), d2.BindFlags, rtv2Uav ? 1u : 0u,
            static_cast<unsigned>(d3.Format), observedSceneCbBytes_);
        EdpeLog(msg);
    }

    if (captureDepth && !captureAlbedo && !captureNormalsMaterial) {
        depthCopyFrame_ = ~0ull;
        observedDepthSrv_ = nullptr;
        return false;
    }
    if (!captureAlbedo && !captureNormalsMaterial) {
        return false;
    }

    Microsoft::WRL::ComPtr<ID3D11Device> device;
    context->GetDevice(&device);
    if (!device ||
        !sameDevice(observedRtv0_.Get(), device.Get()) ||
        !sameDevice(observedRtv2_.Get(), device.Get())) {
        depthCopyFrame_ = ~0ull;
        observedDepthSrv_ = nullptr;
        state_.reset();
        return false;
    }

    if (d0.MipLevels != 1 || d0.ArraySize != 1 ||
        d1.MipLevels != 1 || d1.ArraySize != 1 ||
        d2.MipLevels != 1 || d2.ArraySize != 1) {
        depthCopyFrame_ = ~0ull;
        observedDepthSrv_ = nullptr;
        state_.reset();
        return false;
    }

    if (copyDevice_ != device.Get() || copyWidth_ != d0.Width || copyHeight_ != d0.Height) {
        albedoCopyTex_.Reset();
        albedoCopySrv_.Reset();
        normalsCopyTex_.Reset();
        normalsCopySrv_.Reset();
        materialCopyTex_.Reset();
        materialCopySrv_.Reset();
        depthCopyTex_.Reset();
        depthCopySrv_.Reset();
        depthCopyFrame_ = ~0ull;
        loggedDepthSkip_ = false;
        copyDevice_ = device.Get();
        copyWidth_ = d0.Width;
        copyHeight_ = d0.Height;
    }

    // DXBC-verified Cobra 4.5.x G-Buffer layout (Pass 23-24 shaders):
    //   RTV0 (R10G10B10A2_TYPELESS / UNORM, UAV=1) = R: Perceptual Roughness, GB: Lambert Azimuthal View-Space Normal
    //   RTV1 (R8G8B8A8_TYPELESS / UNORM)           = RGB: Diffuse Albedo, A: Material Flags
    //   RTV2 (R8G8B8A8_TYPELESS / UNORM, UAV=1)    = RGB: Specular Reflectance F0, A: AO / Cavity
    // Prepare all requested targets before issuing any CopyResource to avoid partial updates.
    if (captureAlbedo) {
        if (!sameDevice(observedRtv1_.Get(), device.Get()) ||
            !ensureCopyTarget(device.Get(), d1, observedRtv1ViewFmt_, albedoCopyTex_, albedoCopySrv_, "EDPE_GBuffer_RTV1_Albedo")) {
            depthCopyFrame_ = ~0ull;
            observedDepthSrv_ = nullptr;
            state_.reset();
            return false;
        }
    }

    if (captureNormalsMaterial) {
        if (!ensureCopyTarget(device.Get(), d0, observedRtv0ViewFmt_, normalsCopyTex_, normalsCopySrv_, "EDPE_GBuffer_RTV0_RoughNorm") ||
            !ensureCopyTarget(device.Get(), d2, observedRtv2ViewFmt_, materialCopyTex_, materialCopySrv_, "EDPE_GBuffer_RTV2_F0AO")) {
            depthCopyFrame_ = ~0ull;
            observedDepthSrv_ = nullptr;
            state_.reset();
            return false;
        }
    }

    if (captureAlbedo) {
        context->CopyResource(albedoCopyTex_.Get(), observedRtv1_.Get());
    }
    if (captureNormalsMaterial) {
        context->CopyResource(normalsCopyTex_.Get(), observedRtv0_.Get());
        context->CopyResource(materialCopyTex_.Get(), observedRtv2_.Get());
    }

    observedEmissiveTex_ = emissiveTex;
    observedEmissiveSrv_ = emissiveSrv;
    // Always replace observedDepthSrv_ so a prior frame's override never lingers when nullptr.
    // Callers with captureDepth=false may observe depthSrv == nullptr and must apply their fallback.
    observedDepthSrv_ = depthSrvOverride;
    depthCopyFrame_ = ~0ull;

    // Note: Under DXVK/Vulkan, CopyResource from a bound DSV forces a render-pass break and
    // depth layout transition; keep captureDepth enabled only for consumers that require
    // current-frame Pass 10 depth (Specular AA / Debug View).
    if (captureDepth && observedDepth_ && sameDevice(observedDepth_.Get(), device.Get())) {
        D3D11_TEXTURE2D_DESC depthDesc{};
        observedDepth_->GetDesc(&depthDesc);
        const DXGI_FORMAT depthSrvFmt = resolveDepthSrvFormat(depthDesc.Format);
        const bool depthOk =
            depthDesc.Width == d0.Width &&
            depthDesc.Height == d0.Height &&
            depthDesc.MipLevels == 1 &&
            depthDesc.ArraySize == 1 &&
            depthDesc.SampleDesc.Count == 1 &&
            depthSrvFmt != DXGI_FORMAT_UNKNOWN;
        if (depthOk &&
            ensureCopyTarget(device.Get(), depthDesc, depthSrvFmt, depthCopyTex_, depthCopySrv_, "EDPE_GBuffer_Depth")) {
            context->CopyResource(depthCopyTex_.Get(), observedDepth_.Get());
            depthCopyFrame_ = frameIndex;
        } else if (!loggedDepthSkip_) {
            loggedDepthSkip_ = true;
            wchar_t msg[256];
            swprintf_s(msg,
                L"EDPE: G-Buffer Pass 10 depth snapshot skipped (%ux%u fmt=%u mips=%u arr=%u msaa=%u vs %ux%u); failing open without depth-edge gating",
                depthDesc.Width, depthDesc.Height, static_cast<unsigned>(depthDesc.Format),
                depthDesc.MipLevels, depthDesc.ArraySize, depthDesc.SampleDesc.Count,
                d0.Width, d0.Height);
            EdpeLog(msg);
        }
    }

    return state_.recordLatch(
        frameIndex,
        d0.Width, d0.Height,
        static_cast<uint32_t>(observedRtv0ViewFmt_ != DXGI_FORMAT_UNKNOWN ? observedRtv0ViewFmt_ : d0.Format),
        static_cast<uint32_t>(observedRtv1ViewFmt_ != DXGI_FORMAT_UNKNOWN ? observedRtv1ViewFmt_ : d1.Format),
        static_cast<uint32_t>(observedRtv2ViewFmt_ != DXGI_FORMAT_UNKNOWN ? observedRtv2ViewFmt_ : d2.Format),
        static_cast<uint32_t>(observedRtv3ViewFmt_ != DXGI_FORMAT_UNKNOWN ? observedRtv3ViewFmt_ : d3.Format),
        rtv2Uav,
        rtv0Uav);
}

GBufferFrameInputs GBufferTracker::currentInputs(uint64_t frameIndex,
                                                 uint32_t expectedRenderW,
                                                 uint32_t expectedRenderH) const {
    GBufferFrameInputs out{};
    if (!state_.isCurrentFor(frameIndex, expectedRenderW, expectedRenderH)) {
        return out;
    }
    const auto diag = state_.diagnostics();
    out.albedoTex = albedoCopyTex_.Get();
    out.albedoSrv = albedoCopySrv_.Get();
    out.packedNormalsTex = normalsCopyTex_.Get();
    out.packedNormalsSrv = normalsCopySrv_.Get();
    out.materialTex = materialCopyTex_.Get();
    out.materialSrv = materialCopySrv_.Get();
    out.emissiveTex = observedEmissiveTex_;
    out.emissiveSrv = observedEmissiveSrv_;
    if (depthCopyFrame_ == frameIndex && depthCopyTex_ && depthCopySrv_) {
        out.depthTex = depthCopyTex_.Get();
        out.depthSrv = depthCopySrv_.Get();
    } else {
        out.depthTex = observedDepth_.Get();
        out.depthSrv = observedDepthSrv_;
    }

    out.width = diag.width;
    out.height = diag.height;
    out.renderWidth = expectedRenderW ? expectedRenderW : diag.width;
    out.renderHeight = expectedRenderH ? expectedRenderH : diag.height;
    out.frameIndex = frameIndex;
    out.rtv0Format = diag.rtv0Format;
    out.rtv1Format = diag.rtv1Format;
    out.rtv2Format = diag.rtv2Format;
    out.rtv3Format = diag.rtv3Format;
    out.sceneCbByteWidth = observedSceneCbBytes_;
    out.rtv0SupportsUav = diag.rtv0SupportsUav;
    out.rtv2SupportsUav = diag.rtv2SupportsUav;
    out.uiContaminationGuard = true;
    out.encoding = encoding_;
    out.validForCurrentFrame = out.hasCoreResources();
    return out;
}

void GBufferTracker::onResize() {
    state_.onResize();
    observedFrame_ = ~0ull;
    observedRtv0_.Reset();
    observedRtv1_.Reset();
    observedRtv2_.Reset();
    observedRtv3_.Reset();
    observedDepth_.Reset();
    observedDepthSrv_ = nullptr;
    observedEmissiveTex_ = nullptr;
    observedEmissiveSrv_ = nullptr;
    albedoCopyTex_.Reset();
    albedoCopySrv_.Reset();
    normalsCopyTex_.Reset();
    normalsCopySrv_.Reset();
    materialCopyTex_.Reset();
    materialCopySrv_.Reset();
    depthCopyTex_.Reset();
    depthCopySrv_.Reset();
    depthCopyFrame_ = ~0ull;
    loggedDepthSkip_ = false;
    copyWidth_ = 0;
    copyHeight_ = 0;
}

void GBufferTracker::onLoadingOrMenu() {
    state_.onLoadingOrMenu();
    observedFrame_ = ~0ull;
    observedRtv0_.Reset();
    observedRtv1_.Reset();
    observedRtv2_.Reset();
    observedRtv3_.Reset();
    observedDepth_.Reset();
    observedDepthSrv_ = nullptr;
    depthCopyFrame_ = ~0ull;
    observedEmissiveTex_ = nullptr;
    observedEmissiveSrv_ = nullptr;
}

void GBufferTracker::shutdown() {
    onResize();
    copyDevice_ = nullptr;
    loggedAuditSummary_ = false;
    loggedDepthSkip_ = false;
    loggedWidth_ = 0;
    loggedHeight_ = 0;
}

} // namespace edpe
