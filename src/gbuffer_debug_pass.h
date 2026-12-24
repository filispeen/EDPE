#pragma once

#include "gbuffer_inputs.h"

#include <d3d11_1.h>
#include <wrl/client.h>
#include <cstdint>

namespace edpe {

// DEV=1 full-screen G-Buffer inspection pass (Phase 18.1).
// Isolates all D3D11 pipeline state via ID3DDeviceContextState so the game's render state is untouched.
class GBufferDebugPass {
public:
    bool initialize(ID3D11Device* device, ID3D11DeviceContext* context);
    void shutdown();

    bool render(ID3D11DeviceContext* context,
                const GBufferFrameInputs& gbuffer,
                ID3D11RenderTargetView* targetRtv,
                UINT outputWidth,
                UINT outputHeight,
                GBufferDebugMode mode);

private:
    Microsoft::WRL::ComPtr<ID3D11Device> device_;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext1> context_;
    Microsoft::WRL::ComPtr<ID3DDeviceContextState> state_;
    Microsoft::WRL::ComPtr<ID3D11VertexShader> vertexShader_;
    Microsoft::WRL::ComPtr<ID3D11PixelShader> pixelShader_;
    Microsoft::WRL::ComPtr<ID3D11SamplerState> pointSampler_;
    Microsoft::WRL::ComPtr<ID3D11Buffer> constants_;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> dummyTex_;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> dummySrv_;
};

} // namespace edpe
