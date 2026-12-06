#pragma once

#include <d3d11.h>
#include <wrl/client.h>

namespace edpe {

// Optional, fail-open quarter-resolution D3D11 Kawase frosted blur pass for F5/F7 UI backdrops.
// Does zero work and allocates no GPU resources unless captureAndBlur() is called.
class UiBlurPass {
public:
    bool initialize(ID3D11Device* device);
    void shutdown();
    void onResize();
    void releaseTargets();

    // Prepares blur targets and returns the quarter-resolution SRV suitable for ImTextureID.
    // Returns nullptr (fail-open) on MSAA backbuffers, unsupported formats, or radius <= 0.5f.
    ID3D11ShaderResourceView* prepare(ID3D11Device* device, ID3D11Texture2D* backbuffer, float radiusPx);

    // Executes the two-pass Kawase blur into the prepared SRV. When preserveState is false
    // (e.g. inside an ImGui BackgroundDrawList callback followed by ImDrawCallback_ResetRenderState),
    // only PS CB0 is saved/restored.
    bool executeBlur(ID3D11DeviceContext* ctx, ID3D11Texture2D* backbuffer, float radiusPx,
                     const D3D11_RECT* dirtyRect = nullptr, bool preserveState = true);

    // Captures backbuffer and produces a blurred quarter-resolution SRV suitable for ImTextureID.
    // Returns nullptr (fail-open) on MSAA backbuffers, unsupported formats, or radius <= 0.5f.
    ID3D11ShaderResourceView* captureAndBlur(ID3D11Device* device, ID3D11DeviceContext* ctx,
                                             ID3D11Texture2D* backbuffer, float radiusPx,
                                             const D3D11_RECT* dirtyRect = nullptr);

private:
    bool ensureShaders(ID3D11Device* device);
    bool ensureTargets(ID3D11Device* device, UINT width, UINT height, DXGI_FORMAT srcFormat, bool needSrcCopy);

    Microsoft::WRL::ComPtr<ID3D11VertexShader> vs_;
    Microsoft::WRL::ComPtr<ID3D11PixelShader> ps_;
    Microsoft::WRL::ComPtr<ID3D11Buffer> cbPass1_;
    Microsoft::WRL::ComPtr<ID3D11Buffer> cbPass2_;
    Microsoft::WRL::ComPtr<ID3D11SamplerState> linearClamp_;
    Microsoft::WRL::ComPtr<ID3D11BlendState> opaqueBlend_;
    Microsoft::WRL::ComPtr<ID3D11DepthStencilState> noDepthState_;
    Microsoft::WRL::ComPtr<ID3D11RasterizerState> noCullState_;

    ID3D11Texture2D* cachedDirectBbTex_ = nullptr;
    DXGI_FORMAT cachedDirectBbFmt_ = DXGI_FORMAT_UNKNOWN;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> cachedDirectBbSrv_;

    Microsoft::WRL::ComPtr<ID3D11Texture2D> srcCopyTex_;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> srcCopySrv_;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> pingTex_;
    Microsoft::WRL::ComPtr<ID3D11RenderTargetView> pingRtv_;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> pingSrv_;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> pongTex_;
    Microsoft::WRL::ComPtr<ID3D11RenderTargetView> pongRtv_;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> pongSrv_;

    UINT srcWidth_ = 0;
    UINT srcHeight_ = 0;
    DXGI_FORMAT srcFormat_ = DXGI_FORMAT_UNKNOWN;
    UINT cb1Width_ = 0;
    UINT cb1Height_ = 0;
    float cb1Radius_ = -1.0f;
    UINT cb2Width_ = 0;
    UINT cb2Height_ = 0;
    float cb2Radius_ = -1.0f;
    bool initialized_ = false;
    bool failed_ = false;
};

} // namespace edpe
