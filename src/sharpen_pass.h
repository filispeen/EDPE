#pragma once

#include <d3d11.h>
#include <wrl/client.h>
#include <cstdint>
#include "cb_upload_cache.h"

namespace edpe {

class SharpenPass {
public:
    SharpenPass() = default;
    ~SharpenPass() = default;

    bool initialize(ID3D11Device* device, ID3D11DeviceContext* context);
    void releaseResources();
    void shutdown();

    bool apply(ID3D11DeviceContext* context, ID3D11Texture2D* target, float sharpness, bool hdr,
               bool callerRestoresState = false);
    bool applyToRtv(ID3D11DeviceContext* context,
                    ID3D11ShaderResourceView* sourceSrv,
                    ID3D11RenderTargetView* targetRtv,
                    uint32_t width, uint32_t height,
                    float sharpness, bool hdr,
                    bool callerRestoresState = false);
    bool applyFromSrvToTexture(ID3D11DeviceContext* context,
                               ID3D11ShaderResourceView* sourceSrv,
                               ID3D11Texture2D* target,
                               float sharpness, bool hdr,
                               bool callerRestoresState = false);

    bool isInitialized() const { return device_ != nullptr; }
    bool hasStagingCopyResources() const { return sourceTexture_ != nullptr || stagingTarget_ != nullptr; }

private:
    bool ensureResources(const D3D11_TEXTURE2D_DESC& desc, bool directTarget);
    ID3D11RenderTargetView* resolveTargetRtv(ID3D11Texture2D* target,
                                             const D3D11_TEXTURE2D_DESC& desc,
                                             Microsoft::WRL::ComPtr<ID3D11RenderTargetView>& tempRtv);

    ID3D11Device* device_ = nullptr;

    Microsoft::WRL::ComPtr<ID3D11VertexShader> vertexShader_;
    Microsoft::WRL::ComPtr<ID3D11PixelShader> pixelShader_;
    Microsoft::WRL::ComPtr<ID3D11Buffer> constantBuffer_;
    struct SharpenConstants {
        float params[4];
    };
    CbUploadCache<SharpenConstants> cbCache_;

    Microsoft::WRL::ComPtr<ID3D11Texture2D> sourceTexture_;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> sourceSrv_;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> stagingTarget_;
    Microsoft::WRL::ComPtr<ID3D11RenderTargetView> stagingRtv_;

    ID3D11Texture2D* cachedTarget_ = nullptr;
    Microsoft::WRL::ComPtr<ID3D11RenderTargetView> cachedRtv_;
    D3D11_TEXTURE2D_DESC cachedDesc_{};

    uint32_t width_ = 0;
    uint32_t height_ = 0;
    DXGI_FORMAT format_ = DXGI_FORMAT_UNKNOWN;
    bool direct_ = false;
};

} // namespace edpe
