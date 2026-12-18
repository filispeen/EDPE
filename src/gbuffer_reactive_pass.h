#pragma once

#include "gbuffer_reactive_logic.h"

#include <d3d11_1.h>
#include <wrl/client.h>
#include <cstdint>

namespace edpe {

// Cross-vendor D3D11 Compute Pass (Phase 18.2a) that enriches OutReactive (R8_UNORM)
// with G-Buffer specular/metallic and thin-geometry normal-gradient reactivity.
// Isolates all D3D11 pipeline state via ID3DDeviceContextState and fails open cleanly.
class GBufferReactivePass {
public:
    bool initialize(ID3D11Device* device, ID3D11DeviceContext* context);
    void shutdown();
    void onResize();

    bool dispatch(ID3D11DeviceContext* context,
                  const GBufferFrameInputs& gbuffer,
                  uint64_t expectedFrame,
                  ID3D11ShaderResourceView* existingReactiveSrv,
                  const GBufferReactiveParams& params);

    ID3D11Texture2D* outputTexture() const { return outTex_.Get(); }
    ID3D11ShaderResourceView* outputSrv() const { return outSrv_.Get(); }
    bool isInitialized() const { return device_ != nullptr && computeShader_ != nullptr; }

private:
    bool ensureOutput(uint32_t width, uint32_t height);

    Microsoft::WRL::ComPtr<ID3D11Device> device_;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext1> context_;
    Microsoft::WRL::ComPtr<ID3DDeviceContextState> state_;
    Microsoft::WRL::ComPtr<ID3D11ComputeShader> computeShader_;
    Microsoft::WRL::ComPtr<ID3D11Buffer> constants_;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> dummyTex_;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> dummySrv_;

    Microsoft::WRL::ComPtr<ID3D11Texture2D> outTex_;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> outSrv_;
    Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> outUav_;
    uint32_t width_ = 0;
    uint32_t height_ = 0;
};

} // namespace edpe
