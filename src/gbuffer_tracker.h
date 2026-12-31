#pragma once

#include "gbuffer_inputs.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <d3d11.h>
#include <wrl/client.h>
#include <cstdint>

namespace edpe {

// Read-only D3D11 G-Buffer latcher for Cobra Passes 09-10 (MRT RTV0..3 + DSV #2).
// Copies RTV0..2 into persistent SRV textures on Pass 10 exit (strictly before Pass 23 lighting,
// Pass 30 canopy glass, and Pass 35 UiLayer) to guarantee zero RTV<->SRV hazards and zero HUD
// contamination. Zero GPU work is issued when no consumer (Debug View, Reactive Mask, Specular AA,
// or DLSS-NR) is active.
class GBufferTracker {
public:
    // Called when Cobra binds the primary 4-MRT G-Buffer pass (RTV0..3 + DSV #2).
    void observePrimaryMrtBind(ID3D11RenderTargetView* const* targets,
                               UINT count,
                               ID3D11Texture2D* depthTex,
                               ID3D11ShaderResourceView* depthSrv,
                               uint64_t frameIndex,
                               uint32_t sceneCbByteWidth);

    // Called at Pass 10 exit (transition from 4-MRT G-Buffer to RTV0 deferred lighting).
    // Performs read-only CopyResource snapshots only when captureAlbedo or captureNormalsMaterial is true.
    bool latchAtPass10Exit(ID3D11DeviceContext* context,
                           uint64_t frameIndex,
                           bool captureAlbedo,
                           bool captureNormalsMaterial,
                           ID3D11Texture2D* emissiveTex = nullptr,
                           ID3D11ShaderResourceView* emissiveSrv = nullptr,
                           ID3D11ShaderResourceView* depthSrvOverride = nullptr,
                           bool captureDepth = false);

    // Returns a non-owning GBufferFrameInputs view for the specified frame & render resolution.
    // Fails open (validForCurrentFrame = false) on stale frame, resize, or missing copies.
    GBufferFrameInputs currentInputs(uint64_t frameIndex,
                                     uint32_t expectedRenderW = 0,
                                     uint32_t expectedRenderH = 0) const;

    // Live non-owning pointer to the observed Cobra RTV0 texture (R=Roughness, GB=Lambert Azimuthal Normal)
    // for pre-lighting Geometric Specular AA (Phase 18.2b).
    ID3D11Texture2D* liveRtv0Texture(uint64_t frameIndex) const {
        return (observedFrame_ == frameIndex) ? observedRtv0_.Get() : nullptr;
    }

    // Live non-owning pointer to the observed Cobra RTV2 texture (RGB=Specular F0, A=AO).
    ID3D11Texture2D* liveRtv2Texture(uint64_t frameIndex) const {
        return (observedFrame_ == frameIndex) ? observedRtv2_.Get() : nullptr;
    }

    void setEncodingProfile(const GBufferEncodingProfile& profile) { encoding_ = profile; }
    const GBufferEncodingProfile& encodingProfile() const { return encoding_; }

    GBufferTrackerDiagnostics diagnostics() const { return state_.diagnostics(); }

    void onResize();
    void onLoadingOrMenu();
    void shutdown();

private:
    bool ensureCopyTarget(ID3D11Device* device,
                          const D3D11_TEXTURE2D_DESC& srcDesc,
                          DXGI_FORMAT srvFormat,
                          Microsoft::WRL::ComPtr<ID3D11Texture2D>& dstTex,
                          Microsoft::WRL::ComPtr<ID3D11ShaderResourceView>& dstSrv,
                          const char* debugName);

    GBufferTrackerState state_;
    GBufferEncodingProfile encoding_{};

    // Observed primary 4-MRT resources for the current frame (cleared on resize/shutdown).
    uint64_t observedFrame_ = ~0ull;
    uint32_t observedSceneCbBytes_ = 0;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> observedRtv0_;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> observedRtv1_;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> observedRtv2_;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> observedRtv3_;
    DXGI_FORMAT observedRtv0ViewFmt_ = DXGI_FORMAT_UNKNOWN;
    DXGI_FORMAT observedRtv1ViewFmt_ = DXGI_FORMAT_UNKNOWN;
    DXGI_FORMAT observedRtv2ViewFmt_ = DXGI_FORMAT_UNKNOWN;
    DXGI_FORMAT observedRtv3ViewFmt_ = DXGI_FORMAT_UNKNOWN;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> observedDepth_;
    ID3D11ShaderResourceView* observedDepthSrv_ = nullptr; // Non-owning
    ID3D11Texture2D* observedEmissiveTex_ = nullptr;       // Non-owning
    ID3D11ShaderResourceView* observedEmissiveSrv_ = nullptr; // Non-owning

    // Persistent read-only SRV copies (allocated lazily when a consumer requests G-Buffer data).
    ID3D11Device* copyDevice_ = nullptr;
    uint32_t copyWidth_ = 0;
    uint32_t copyHeight_ = 0;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> albedoCopyTex_;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> albedoCopySrv_;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> normalsCopyTex_;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> normalsCopySrv_;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> materialCopyTex_;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> materialCopySrv_;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> depthCopyTex_;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> depthCopySrv_;
    uint64_t depthCopyFrame_ = ~0ull;

    bool loggedAuditSummary_ = false;
    bool loggedDepthSkip_ = false;
    uint32_t loggedWidth_ = 0;
    uint32_t loggedHeight_ = 0;
};

} // namespace edpe
