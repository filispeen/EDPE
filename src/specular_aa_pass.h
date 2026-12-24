#pragma once

#include "specular_aa_logic.h"

#include <d3d11_1.h>
#include <wrl/client.h>
#include <cstdint>

namespace edpe {

// Pre-Lighting Geometric Specular AA pass (Phase 18.2b, Tokuyoshi & Kaplanyan).
// Executes between Pass 10 exit and Pass 23 deferred lighting, filtering RTV0.r perceptual
// roughness (R10G10B10A2_TYPELESS / UNORM) in GGX alpha^2 = r^4 space via a cached scratch
// UAV texture and CopyResource back to live RTV0 while preserving RTV0.gba normals verbatim.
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
                  const SpecularAaParams& params);

    bool isInitialized() const { return device_ != nullptr && computeShader_ != nullptr; }

private:
    bool ensureScratch(uint32_t width, uint32_t height, DXGI_FORMAT format);

    Microsoft::WRL::ComPtr<ID3D11Device> device_;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext1> context_;
    Microsoft::WRL::ComPtr<ID3DDeviceContextState> state_;
    Microsoft::WRL::ComPtr<ID3D11ComputeShader> computeShader_;
    Microsoft::WRL::ComPtr<ID3D11Buffer> constants_;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> dummyDepthTex_;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> dummyDepthSrv_;

    Microsoft::WRL::ComPtr<ID3D11Texture2D> scratchTex_;
    Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> scratchUav_;
    uint32_t width_ = 0;
    uint32_t height_ = 0;
    DXGI_FORMAT format_ = DXGI_FORMAT_UNKNOWN;
    bool loggedResearchGate_ = false;
};

} // namespace edpe
