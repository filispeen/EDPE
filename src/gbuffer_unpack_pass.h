#pragma once

#include "gbuffer_unpack_logic.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <d3d11_1.h>
#include <wrl/client.h>
#endif

#include <cstdint>

namespace edpe {

// D3D11 Compute Pass (Phase 18.3b) that unpacks Cobra's DXBC-verified 4-MRT G-Buffer
// into canonical normal+roughness, albedo, and material textures (either caller-supplied
// shared D3D11/D3D12 UAVs or lazily allocated internal textures).
//
// Invariants:
// - Zero allocations and zero GPU dispatches when params.enabled == false or GBuffer is invalid.
// - Full D3D11 state isolation via ID3DDeviceContextState (SwapDeviceContextState).
// - Zero Flush()/Finish() calls; unbinds all SRV/UAV/CB slots immediately after Dispatch.
class GBufferUnpackPass {
public:
#ifdef _WIN32
    bool initialize(ID3D11Device* device, ID3D11DeviceContext* context);
    void shutdown();
    void onResize();

    // Dispatches into caller-provided UAVs (e.g. D3D11D3D12Bridge shared textures) when all
    // three are non-null, or lazily allocates internal textures otherwise.
    bool dispatch(ID3D11DeviceContext* context,
                  const GBufferFrameInputs& gbuffer,
                  uint64_t expectedFrame,
                  const GBufferUnpackParams& params,
                  ID3D11UnorderedAccessView* externalNormalRoughUav = nullptr,
                  ID3D11UnorderedAccessView* externalAlbedoUav = nullptr,
                  ID3D11UnorderedAccessView* externalMaterialUav = nullptr);

    ID3D11Texture2D* normalRoughTexture() const { return normalRoughTex_.Get(); }
    ID3D11ShaderResourceView* normalRoughSrv() const { return normalRoughSrv_.Get(); }
    ID3D11Texture2D* albedoTexture() const { return albedoTex_.Get(); }
    ID3D11ShaderResourceView* albedoSrv() const { return albedoSrv_.Get(); }
    ID3D11Texture2D* materialTexture() const { return materialTex_.Get(); }
    ID3D11ShaderResourceView* materialSrv() const { return materialSrv_.Get(); }
    bool isInitialized() const { return device_ != nullptr && computeShader_ != nullptr; }
    uint32_t allocatedWidth() const { return width_; }
    uint32_t allocatedHeight() const { return height_; }

private:
    bool ensureInternalOutputs(uint32_t width, uint32_t height);

    Microsoft::WRL::ComPtr<ID3D11Device> device_;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext1> context_;
    Microsoft::WRL::ComPtr<ID3DDeviceContextState> state_;
    Microsoft::WRL::ComPtr<ID3D11ComputeShader> computeShader_;
    Microsoft::WRL::ComPtr<ID3D11Buffer> constants_;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> dummyTex_;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> dummySrv_;

    Microsoft::WRL::ComPtr<ID3D11Texture2D> normalRoughTex_;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> normalRoughSrv_;
    Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> normalRoughUav_;

    Microsoft::WRL::ComPtr<ID3D11Texture2D> albedoTex_;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> albedoSrv_;
    Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> albedoUav_;

    Microsoft::WRL::ComPtr<ID3D11Texture2D> materialTex_;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> materialSrv_;
    Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> materialUav_;

    uint32_t width_ = 0;
    uint32_t height_ = 0;
#endif
};

} // namespace edpe
