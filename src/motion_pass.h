#pragma once

#include "temporal_math.h"

#include <cstddef>
#include <cstdint>
#include <d3d11_1.h>
#include <wrl/client.h>
#include "cb_upload_cache.h"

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

// Optional pre-allocated external D3D11 UAV targets (e.g. shared bridge textures) so MotionPass
// can write motion vectors / canonical depth directly without an extra CopyResource.
struct MotionPassExternalOutputs {
    ID3D11Texture2D* motionTex = nullptr;
    ID3D11UnorderedAccessView* motionUav = nullptr;
    ID3D11ShaderResourceView* motionSrv = nullptr;
    ID3D11Texture2D* depthTex = nullptr;
    ID3D11UnorderedAccessView* depthUav = nullptr;
    ID3D11ShaderResourceView* depthSrv = nullptr;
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
        ID3D11ShaderResourceView* holoMask = nullptr,
        bool keepPrevCanonicalDepth = false,
        const MotionPassExternalOutputs* externalOutputs = nullptr,
        bool conservativeReactive = false,
        float viewmodelNearScale = 1.0f,
        bool hasNpcOrShipMotion = true,
        bool writeDepthOutput = true);
    bool renderGpuCameras(ID3D11ShaderResourceView* depth, ID3D11Buffer* now,
        ID3D11Buffer* previous, UINT width, UINT height,
        float jitterX = 0.0f, float jitterY = 0.0f,
        float prevJitterX = 0.0f, float prevJitterY = 0.0f,
        bool reset = false,
        ID3D11ShaderResourceView* prevDepth = nullptr,
        bool enableClassOutput = false);

    ID3D11ShaderResourceView* output() const {
        return active_output_srv_ ? active_output_srv_ : output_srv_.Get();
    }
    ID3D11UnorderedAccessView* outputUav() const {
        return active_output_uav_ ? active_output_uav_ : output_uav_.Get();
    }
    ID3D11Texture2D* outputTexture() const {
        return active_output_tex_ ? active_output_tex_ : output_texture_.Get();
    }
    ID3D11ShaderResourceView* canonicalDepth() const {
        return active_depth_srv_ ? active_depth_srv_ : depth_output_srv_[depth_write_idx_].Get();
    }
    ID3D11Texture2D* canonicalDepthTexture() const {
        return active_depth_tex_ ? active_depth_tex_ : depth_output_texture_[depth_write_idx_].Get();
    }
    ID3D11ShaderResourceView* prevCanonicalDepth() const {
        return has_prev_canonical_depth_ ? depth_output_srv_[depth_write_idx_ ^ 1].Get() : nullptr;
    }
    ID3D11ShaderResourceView* pixelClass() const { return class_output_srv_.Get(); }
    ID3D11Texture2D* pixelClassTexture() const { return class_output_texture_.Get(); }
    ID3D11ShaderResourceView* reactiveMask() const { return reactive_output_srv_.Get(); }
    ID3D11Texture2D* reactiveMaskTexture() const { return reactive_output_texture_.Get(); }
    bool dilateMotionForFg(ID3D11ShaderResourceView* srcDepthSrv,
                           ID3D11ShaderResourceView* srcMotionSrv,
                           UINT width, UINT height,
                           ID3D11UnorderedAccessView* externalOutUav = nullptr,
                           bool preserveContextState = false);
    ID3D11Texture2D* fgDilatedMotionTexture() const { return fg_dilated_tex_.Get(); }
    ID3D11ShaderResourceView* fgDilatedMotion() const { return fg_dilated_srv_.Get(); }
    uint64_t fgDilateValidationHits() const { return fg_dilate_valid_hits_; }
    uint64_t fgDilateValidationMisses() const { return fg_dilate_valid_misses_; }
    void clear(ID3D11DeviceContext* context);
    static bool hasPrecompiledShaders();
    static bool isDiagEnabled();
    bool isUsingPrecompiledShaders() const { return using_precompiled_shaders_; }
    bool runDiagSmokeTest(ID3D11ShaderResourceView* depth,
                          ID3D11ShaderResourceView* prevDepth,
                          float outDiag[16]);

private:
    bool ensureFullComputeShader();
    bool ensureGpuComputeShader();
    bool ensureCockpitTileShader();
    bool ensureFgDilateShader();
    bool ensureDiagResources();
    bool ensureOutputs(UINT width, UINT height, bool needClassOutput, bool needReactiveOutput,
        bool needPrevCanonicalDepth = false);
    bool ensureCockpitTileTexture(UINT width, UINT height);
    bool ensureFgDilatedOutput(UINT width, UINT height);
    void invalidateFgDilateValidationCache();
    bool renderInternal(ID3D11ShaderResourceView* depth,
        ID3D11ShaderResourceView* prevDepth,
        ID3D11ShaderResourceView* weaponMotion,
        ID3D11ShaderResourceView* sceneStencil,
        ID3D11ShaderResourceView* celestialRecords,
        ID3D11ShaderResourceView* emissiveColor,
        ID3D11ShaderResourceView* holoMask,
        const float (&values)[40],
        ID3D11Buffer* now, ID3D11Buffer* previous, UINT width, UINT height,
        bool preserveContextState, bool enableClassOutput, bool enableReactiveOutput,
        bool keepPrevCanonicalDepth = false,
        const MotionPassExternalOutputs* externalOutputs = nullptr,
        const CameraProjection* cpuNow = nullptr,
        const CameraProjection* cpuPrev = nullptr);

    Microsoft::WRL::ComPtr<ID3D11Device> device_;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext1> context_;
    Microsoft::WRL::ComPtr<ID3DDeviceContextState> state_;
    Microsoft::WRL::ComPtr<ID3D11ComputeShader> compute_;
    Microsoft::WRL::ComPtr<ID3D11ComputeShader> compute_full_;
    Microsoft::WRL::ComPtr<ID3D11ComputeShader> compute_gpu_;
    Microsoft::WRL::ComPtr<ID3D11ComputeShader> cockpit_tile_cs_;
    Microsoft::WRL::ComPtr<ID3D11ComputeShader> fg_dilate_cs_;
    Microsoft::WRL::ComPtr<ID3D11ComputeShader> diag_cs_;
    Microsoft::WRL::ComPtr<ID3D11Buffer> diag_buf_;
    Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> diag_uav_;
    Microsoft::WRL::ComPtr<ID3D11Buffer> diag_staging_;
    bool compute_full_attempted_ = false;
    bool compute_gpu_attempted_ = false;
    bool cockpit_tile_attempted_ = false;
    bool fg_dilate_attempted_ = false;
    bool diag_attempted_ = false;
    bool using_precompiled_shaders_ = false;
    bool diag_disabled_ = false;
    bool diag_skip_logged_ = false;
    uint64_t diag_frame_counter_ = 0;
    Microsoft::WRL::ComPtr<ID3D11SamplerState> point_sampler_;
    Microsoft::WRL::ComPtr<ID3D11Buffer> constants_;
    struct MotionConstantsBlock {
        float values[40];
    };
    CbUploadCache<MotionConstantsBlock> constantsCache_;

    Microsoft::WRL::ComPtr<ID3D11Texture2D> cockpit_tile_tex_;
    Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> cockpit_tile_uav_;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> cockpit_tile_srv_;
    UINT cockpit_tile_w_ = 0;
    UINT cockpit_tile_h_ = 0;

    Microsoft::WRL::ComPtr<ID3D11Texture2D> output_texture_;
    Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> output_uav_;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> output_srv_;

    Microsoft::WRL::ComPtr<ID3D11Texture2D> depth_output_texture_[2];
    Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> depth_output_uav_[2];
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> depth_output_srv_[2];
    ID3D11Texture2D* active_output_tex_ = nullptr;
    ID3D11UnorderedAccessView* active_output_uav_ = nullptr;
    ID3D11ShaderResourceView* active_output_srv_ = nullptr;
    ID3D11Texture2D* active_depth_tex_ = nullptr;
    ID3D11ShaderResourceView* active_depth_srv_ = nullptr;
    int depth_write_idx_ = 0;
    bool depth_slot_valid_[2] = {false, false};
    bool has_prev_canonical_depth_ = false;

    Microsoft::WRL::ComPtr<ID3D11Texture2D> class_output_texture_;
    Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> class_output_uav_;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> class_output_srv_;

    Microsoft::WRL::ComPtr<ID3D11Texture2D> reactive_output_texture_;
    Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> reactive_output_uav_;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> reactive_output_srv_;

    Microsoft::WRL::ComPtr<ID3D11Texture2D> fg_dilated_tex_;
    Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> fg_dilated_uav_;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> fg_dilated_srv_;
    UINT fg_dilated_w_ = 0;
    UINT fg_dilated_h_ = 0;

    struct FgDilateValidationEntry {
        Microsoft::WRL::ComPtr<ID3D11Device> device;
        Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> depthSrv;
        Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> motionSrv;
        Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> outUav;
        Microsoft::WRL::ComPtr<ID3D11Resource> depthRes;
        Microsoft::WRL::ComPtr<ID3D11Resource> motionRes;
        UINT width = 0;
        UINT height = 0;
        bool valid = false;
    };
    static constexpr std::size_t kFgDilateValidationCacheSize = 8;
    FgDilateValidationEntry fg_dilate_valid_cache_[kFgDilateValidationCacheSize]{};
    std::size_t fg_dilate_valid_next_ = 0;
    uint64_t fg_dilate_valid_hits_ = 0;
    uint64_t fg_dilate_valid_misses_ = 0;

    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> cached_stencil_srv_[2];
    ID3D11Resource* cached_stencil_res_[2] = {nullptr, nullptr};
    int cached_stencil_next_ = 0;

    ID3D11ShaderResourceView* validated_depth_srv_ = nullptr;
    ID3D11Resource* validated_depth_res_ = nullptr;
    UINT validated_depth_w_ = 0;
    UINT validated_depth_h_ = 0;

    UINT width_ = 0;
    UINT height_ = 0;
};

bool createMotionComputeShaderFromDxbc(ID3D11Device* device,
                                       const void* bytecode,
                                       std::size_t bytecodeSize,
                                       const wchar_t* tag,
                                       Microsoft::WRL::ComPtr<ID3D11ComputeShader>& outShader);

} // namespace edpe
