#pragma once

#include "specular_aa_logic.h"

#include <d3d11.h>
#include <wrl/client.h>
#include <array>
#include <cstdint>
#include <string>

namespace edpe {

// Pre-Lighting Geometric Specular AA pass (Tokuyoshi & Kaplanyan projected-space normal variance filter).
// Executes once per frame immediately before Pass 23 deferred lighting (CS-DefLight / RTV-DefLight)
// after Pass 09 world, Pass 10 cockpit, and Pass 13 decals complete, filtering RTV0.r perceptual
// roughness (R10G10B10A2_TYPELESS / UNORM) via sqrt(saturate(r^2 + kernelVar * (1 - F0))).
// Saves/restores only CS state (never calls SwapDeviceContextState mid-frame).
// Writes directly into a cached UAV on live RTV0 when UAV-capable and completely unbound;
// otherwise falls back cleanly to a scratch UAV texture + CopyResource.
class SpecularAaPass {
public:
    bool initialize(ID3D11Device* device, ID3D11DeviceContext* context);
    void shutdown();
    void onResize();

    bool dispatch(ID3D11DeviceContext* context,
                  const GBufferFrameInputs& gbuffer,
                  uint64_t expectedFrame,
                  ID3D11Texture2D* liveRtv0Tex,
                  bool isLoadingOrMenu,
                  const SpecularAaParams& params,
                  const char* triggerTag = nullptr);

    bool isInitialized() const { return device_ != nullptr && computeShader_ != nullptr; }

private:
    // Small ring cache of live RTV0 textures with strong refs to prevent ABA raw-pointer reuse;
    // invalidated automatically whenever RTV0 dimensions/format change or onResize()/shutdown().
    static constexpr size_t kLiveUavCacheSize = 4;

    struct CachedLiveUav {
        Microsoft::WRL::ComPtr<ID3D11Texture2D> tex;
        Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> uav;
    };

    ID3D11UnorderedAccessView* getOrCreateLiveUav(ID3D11Texture2D* liveRtv0Tex, DXGI_FORMAT uavFormat);
    void clearLiveUavCache();
    bool ensureScratch(uint32_t width, uint32_t height, DXGI_FORMAT format);

    Microsoft::WRL::ComPtr<ID3D11Device> device_;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> context_;
    Microsoft::WRL::ComPtr<ID3D11ComputeShader> computeShader_;
    Microsoft::WRL::ComPtr<ID3D11Buffer> constants_;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> dummyDepthTex_;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> dummyDepthSrv_;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> dummyMaterialTex_;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> dummyMaterialSrv_;

    std::array<CachedLiveUav, kLiveUavCacheSize> liveUavCache_{};
    size_t liveUavNextSlot_ = 0;
    uint32_t liveWidth_ = 0;
    uint32_t liveHeight_ = 0;
    DXGI_FORMAT liveFormat_ = DXGI_FORMAT_UNKNOWN;

    Microsoft::WRL::ComPtr<ID3D11Texture2D> scratchTex_;
    Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> scratchUav_;
    uint32_t width_ = 0;
    uint32_t height_ = 0;
    DXGI_FORMAT format_ = DXGI_FORMAT_UNKNOWN;
    bool loggedResearchGate_ = false;
    bool loggedGateSkip_ = false;
    bool loggedDirectUav_ = false;
    bool loggedHasDepth_ = false;
    bool loggedHasMaterial_ = false;
    uint32_t loggedWidth_ = 0;
    uint32_t loggedHeight_ = 0;
    std::string loggedActiveTriggerTag_;
    std::string loggedSkipTriggerTag_;
    std::string loggedSkipReason_;
};

} // namespace edpe
