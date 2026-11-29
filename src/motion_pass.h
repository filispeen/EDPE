#pragma once

#include "temporal_math.h"

#include <cstdint>
#include <d3d11_1.h>
#include <wrl/client.h>

namespace edpe {

enum class MotionPixelClass : uint8_t {
    Sky           = 0,
    World         = 1,
    CockpitStatic = 2,
    Disoccluded   = 3,
    Weapon        = 4,
    Celestial     = 5,
    OffscreenFG   = 6,
    Reset         = 7,
};

// GPU compute camera/depth motion pass outputting:
//   - OutMotion (R16G16_FLOAT): prev - cur in render pixels, +Y down, no jitter
//   - OutDepth  (R32_FLOAT):    canonical reversed-Z depth in world near scale
//   - OutClass  (R8_UINT):      optional diagnostic pixel class (when DEV=1)
class MotionPass {
public:
    bool initialize(ID3D11Device* device, ID3D11DeviceContext* context);
    bool render(ID3D11ShaderResourceView* depth, const CameraProjection& now,
        const CameraProjection& previous, UINT width, UINT height,
        float jitterX = 0.0f, float jitterY = 0.0f,
        float prevJitterX = 0.0f, float prevJitterY = 0.0f,
        bool reset = false,
        ID3D11ShaderResourceView* prevDepth = nullptr,
        bool preserveContextState = true,
        bool zeroTranslation = false,
        bool enableClassOutput = false,
        ID3D11ShaderResourceView* weaponMotion = nullptr,
        ID3D11ShaderResourceView* sceneStencil = nullptr,
        ID3D11ShaderResourceView* celestialRecords = nullptr,
        uint32_t celestialCount = 0,
        bool clampCockpit = true,
        bool enableReactiveOutput = false,
        bool inSrv = false,
        ID3D11ShaderResourceView* emissiveColor = nullptr,
        float emissiveReactiveScale = 0.85f,
        ID3D11ShaderResourceView* holoMask = nullptr);
    bool renderGpuCameras(ID3D11ShaderResourceView* depth, ID3D11Buffer* now,
        ID3D11Buffer* previous, UINT width, UINT height,
        float jitterX = 0.0f, float jitterY = 0.0f,
        float prevJitterX = 0.0f, float prevJitterY = 0.0f,
        bool reset = false,
        ID3D11ShaderResourceView* prevDepth = nullptr,
        bool enableClassOutput = false);

    void setExternalOutputTargets(ID3D11Texture2D* mvecTex,
                                  ID3D11ShaderResourceView* mvecSrv,
                                  ID3D11UnorderedAccessView* mvecUav,
                                  ID3D11Texture2D* depthTex,
                                  ID3D11ShaderResourceView* depthSrv,
                                  ID3D11UnorderedAccessView* depthUav) {
        ext_output_tex_ = mvecTex;
        ext_output_srv_ = mvecSrv;
        ext_output_uav_ = mvecUav;
        ext_depth_output_tex_ = depthTex;
        ext_depth_output_srv_ = depthSrv;
        ext_depth_output_uav_ = depthUav;
    }
    void clearExternalOutputTargets() {
        ext_output_tex_ = nullptr;
        ext_output_srv_ = nullptr;
        ext_output_uav_ = nullptr;
        ext_depth_output_tex_ = nullptr;
        ext_depth_output_srv_ = nullptr;
        ext_depth_output_uav_ = nullptr;
    }

    ID3D11ShaderResourceView* output() const { return ext_output_srv_ ? ext_output_srv_ : output_srv_.Get(); }
    ID3D11Texture2D* outputTexture() const { return ext_output_tex_ ? ext_output_tex_ : output_texture_.Get(); }
    ID3D11ShaderResourceView* canonicalDepth() const { return ext_depth_output_srv_ ? ext_depth_output_srv_ : depth_output_srv_.Get(); }
    ID3D11Texture2D* canonicalDepthTexture() const { return ext_depth_output_tex_ ? ext_depth_output_tex_ : depth_output_texture_.Get(); }
    ID3D11ShaderResourceView* pixelClass() const { return class_output_srv_.Get(); }
    ID3D11Texture2D* pixelClassTexture() const { return class_output_texture_.Get(); }
    ID3D11ShaderResourceView* reactiveMask() const { return reactive_output_srv_.Get(); }
    ID3D11Texture2D* reactiveMaskTexture() const { return reactive_output_texture_.Get(); }
    void clear(ID3D11DeviceContext* context);

private:
    bool ensureFullComputeShader();
    bool ensureGpuComputeShader();
    bool ensureCockpitTileShader();
    bool ensureOutputs(UINT width, UINT height, bool needClassOutput, bool needReactiveOutput);
    bool ensureCockpitTileTexture(UINT width, UINT height);
    bool renderInternal(ID3D11ShaderResourceView* depth,
        ID3D11ShaderResourceView* prevDepth,
        ID3D11ShaderResourceView* weaponMotion,
        ID3D11ShaderResourceView* sceneStencil,
        ID3D11ShaderResourceView* celestialRecords,
        ID3D11ShaderResourceView* emissiveColor,
        ID3D11ShaderResourceView* holoMask,
        const float (&values)[36],
        ID3D11Buffer* now, ID3D11Buffer* previous, UINT width, UINT height,
        bool preserveContextState, bool enableClassOutput, bool enableReactiveOutput);

    Microsoft::WRL::ComPtr<ID3D11Device> device_;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext1> context_;
    Microsoft::WRL::ComPtr<ID3DDeviceContextState> state_;
    Microsoft::WRL::ComPtr<ID3D11ComputeShader> compute_;
    Microsoft::WRL::ComPtr<ID3D11ComputeShader> compute_full_;
    Microsoft::WRL::ComPtr<ID3D11ComputeShader> compute_gpu_;
    Microsoft::WRL::ComPtr<ID3D11ComputeShader> cockpit_tile_cs_;
    bool compute_full_attempted_ = false;
    bool compute_gpu_attempted_ = false;
    bool cockpit_tile_attempted_ = false;
    Microsoft::WRL::ComPtr<ID3D11SamplerState> point_sampler_;
    Microsoft::WRL::ComPtr<ID3D11Buffer> constants_;

    Microsoft::WRL::ComPtr<ID3D11Texture2D> cockpit_tile_tex_;
    Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> cockpit_tile_uav_;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> cockpit_tile_srv_;
    UINT cockpit_tile_w_ = 0;
    UINT cockpit_tile_h_ = 0;

    Microsoft::WRL::ComPtr<ID3D11Texture2D> output_texture_;
    Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> output_uav_;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> output_srv_;

    Microsoft::WRL::ComPtr<ID3D11Texture2D> depth_output_texture_;
    Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> depth_output_uav_;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> depth_output_srv_;

    Microsoft::WRL::ComPtr<ID3D11Texture2D> class_output_texture_;
    Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> class_output_uav_;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> class_output_srv_;

    Microsoft::WRL::ComPtr<ID3D11Texture2D> reactive_output_texture_;
    Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> reactive_output_uav_;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> reactive_output_srv_;

    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> cached_stencil_srv_[2];
    int cached_stencil_next_ = 0;

    ID3D11Texture2D* ext_output_tex_ = nullptr;
    ID3D11ShaderResourceView* ext_output_srv_ = nullptr;
    ID3D11UnorderedAccessView* ext_output_uav_ = nullptr;
    ID3D11Texture2D* ext_depth_output_tex_ = nullptr;
    ID3D11ShaderResourceView* ext_depth_output_srv_ = nullptr;
    ID3D11UnorderedAccessView* ext_depth_output_uav_ = nullptr;

    UINT width_ = 0;
    UINT height_ = 0;
};

} // namespace edpe
