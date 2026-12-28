#pragma once

#include <d3d11_1.h>
#include <wrl/client.h>
#include "cb_upload_cache.h"

namespace edpe {

class UiCompositePass {
public:
    bool initialize(ID3D11Device* device, ID3D11DeviceContext* context);
    bool composite(ID3D11DeviceContext* context,
                   ID3D11ShaderResourceView* dlssReconstruction,
                   ID3D11ShaderResourceView* gameBackbufferWithUi,
                   ID3D11ShaderResourceView* lowResWorld,
                   ID3D11ShaderResourceView* hudMask,
                   ID3D11RenderTargetView* targetBackbufferRtv,
                   UINT outputWidth, UINT outputHeight,
                   UINT renderWidth, UINT renderHeight,
                   bool isHdr = false,
                   bool preserveUi = true,
                   ID3D11ShaderResourceView* hudTonemapped = nullptr);

private:
    Microsoft::WRL::ComPtr<ID3D11Device> device_;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext1> context_;
    Microsoft::WRL::ComPtr<ID3DDeviceContextState> state_;
    Microsoft::WRL::ComPtr<ID3D11VertexShader> vertexShader_;
    Microsoft::WRL::ComPtr<ID3D11PixelShader> pixelShader_;
    Microsoft::WRL::ComPtr<ID3D11SamplerState> linearSampler_;
    Microsoft::WRL::ComPtr<ID3D11Buffer> constantBuffer_;
    struct CompositeParams {
        float renderSize[2];
        float renderTexel[2];
        float outputSize[2];
        float outputTexel[2];
        float flags[4];
    };
    CbUploadCache<CompositeParams> cbCache_;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> dummyMaskTex_;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> dummyMaskSrv_;
};

} // namespace edpe
