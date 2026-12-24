#pragma once

#include "tonemap_dither.h"

#include <d3d11.h>
#include <wrl/client.h>
#include <cstdint>

namespace edpe {

// Minimal fullscreen linear-sampled D3D11 blit pass used when Borderless
// reconstruction runs at Display Resolution while the DXGI swapchain is larger/smaller.
class LinearBlitPass {
public:
    LinearBlitPass() = default;
    ~LinearBlitPass() = default;

    bool initialize(ID3D11Device* device);
    void shutdown();

    bool isInitialized() const { return device_ != nullptr; }
    ID3D11Device* device() const { return device_; }
    uint64_t ditherCbUpdateCount() const { return ditherCbUpdates_; }

    bool blit(ID3D11DeviceContext* context,
              ID3D11ShaderResourceView* srcSrv,
              ID3D11RenderTargetView* dstRtv,
              UINT dstWidth,
              UINT dstHeight,
              bool callerRestoresState = true,
              bool dither8Bit = false,
              uint32_t ditherFrame = 0);

private:
    ID3D11Device* device_ = nullptr;

    Microsoft::WRL::ComPtr<ID3D11VertexShader> vertexShader_;
    Microsoft::WRL::ComPtr<ID3D11PixelShader> pixelShader_;
    Microsoft::WRL::ComPtr<ID3D11Buffer> ditherCb_;
    Microsoft::WRL::ComPtr<ID3D11SamplerState> linearSampler_;
    Microsoft::WRL::ComPtr<ID3D11RasterizerState> rasterizerState_;
    Microsoft::WRL::ComPtr<ID3D11DepthStencilState> depthStencilState_;
    Microsoft::WRL::ComPtr<ID3D11BlendState> blendState_;
    bool ditherCbValid_ = false;
    TonemapDitherCb lastDitherParams_{};
    uint64_t ditherCbUpdates_ = 0;
};

} // namespace edpe
