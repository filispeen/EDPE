#pragma once

#include "temporal_inputs.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <d3d11.h>
#include <wrl/client.h>

namespace edpe {

// Runtime configuration for DittoSR 0.7.0 (native D3D11 SM 5.0 temporal upscaler).
struct DittoSrSettings {
    float frameWeight = 2.0f;      // [0.25, 4.0]: lower = steadier, higher = crisper in motion
    float sharpness = 0.60f;       // [0.0, 1.0]: 0.60 = as reconstructed, <0.60 soft, >0.60 sharpened
    int sharpenMode = 0;           // 0 = CAS, 1 = RCAS, 2 = Off
    float antiShimmer = -1.0f;     // < 0 = Auto (0.60 <=2x, 0.45 >=3x), 0 = Off, (0..0.90] = manual
    bool history10Bit = false;     // RGBA16F default on D3D11 (avoids 10-bit quantization shimmer)
    int debugView = 0;             // 0 = Off, 1 = Motion, 2 = New Frame Share, 3 = Stability, 4 = Clip/Cut/Conf

    // DittoSR 0.7.0 reconstruction defaults.
    float alphaRest = 0.1f;
    float conf = 0.05f;
    float gammaRest = 3.0f;
    float width = 0.8f;
    float react = 1.0f;
    float reactiveScale = 1.0f;
    float exposureScale = 1.0f;
    float jitterSignX = 1.0f;
    float jitterSignY = 1.0f;
    float mvSign = 1.0f;
    float motionGamma = 1.5f;
    float motionShare = 0.15f;
    float motionMinMax = 0.0f;
    float changeScale = 1.0f;
    float shareFar = 0.2f;
    float shareNear = 3.0f;
    float encodePower = 0.5f;
    float motionNear = 1.5f;
    float splitClip = 1.0f;
    float autoReactive = 0.5f;
    float stabStep = 0.34f;
    float historySharpen = 1.0f;
    float fusedSharpen = 1.0f;
    float alphaSlow = 0.15f;
    float rampLo = 0.25f;
    float rampHi = 1.0f;
    bool tempBox = true;
    bool upThinLock = true;
    bool thinLineStability = false; // bit 256: protect 1-2px lines from chg/lockK collapse at rest
    int linBlend = 4;              // 4 = linear blend alone (DittoSR 0.7.0 default)

    // Applies preset tuning (0 = Stability, 1 = Default DittoSR 0.7.0, 2 = Motion).
    void applyPreset(int preset) {
        if (preset == 0) {
            alphaRest = 0.045f;
            shareNear = 1.50f;
            autoReactive = 0.0f;
            thinLineStability = true;
        } else {
            alphaRest = 0.1f;
            shareNear = 3.0f;
            autoReactive = 0.5f;
            thinLineStability = false;
        }
    }
    float depthStab = 0.0f;
    float depthStabFrom = 30.0f;
};

// Constant buffer layout matching shaders/common.hlsli cbuffer C : register(b0).
struct DittoSrConstants {
    float rs[2]{};
    float os[2]{};
    float rsRcp[2]{};
    float osRcp[2]{};
    float jit[2]{};
    float ratio = 1.0f;
    float width = 0.8f;
    float alphaRest = 0.1f;
    float conf = 0.05f;
    float reset = 0.0f;
    float gammaRest = 3.0f;
    float react = 1.0f;
    float reactiveScale = 1.0f;
    float stabStep = 0.34f;
    float depthInverted = 1.0f;
    float mvScale[2]{};
    float mvSize[2]{};
    float jitCancel[2]{};
    float preExposure = 1.0f;
    float hdr = 0.0f;
    float exposureScale = 1.0f;
    float hasExposure = 0.0f;
    float hasReactive = 0.0f;
    float debugView = 0.0f;
    float indicator = 0.0f;
    float motionGamma = 1.5f;
    float motionShare = 0.15f;
    float motionMinMax = 0.0f;
    float antiShimmer = 0.6f;
    float sharpness = 0.6f;
    float changeScale = 1.0f;
    float shareFar = 0.2f;
    float shareNear = 3.0f;
    float encodePower = 0.5f;
    float motionNear = 1.5f;
    float splitClip = 1.0f;
    float history10 = 1.0f;
    float frameWeight = 2.0f;
    float splitX = 0.0f;
    float autoReactive = 0.5f;
    float autoExposure = 0.0f;
    float historySharpen = 0.03f;
    float fusedSharpen = 1.0f;
    float upBits = 0.0f;
    float spare2 = 0.0f;
    float depthStab = 0.0f;
    float farNear = 0.0f;
    float rampLo = 0.25f;
    float rampHi = 1.0f;
    float spare5 = 0.0f;
    float spare6 = 0.0f;
    float alphaSlow = 0.15f;
    float sharpenMode = 0.0f;
};
static_assert(sizeof(DittoSrConstants) == 61 * 4, "DittoSrConstants must match common.hlsli cbuffer C (61 floats)");

// Maps typeless or depth DXGI formats to typed SRV/UAV view formats (from DittoSR dxgi_formats.h).
inline DXGI_FORMAT dittoSrViewFormat(DXGI_FORMAT f, bool uav) {
    switch (f) {
    case DXGI_FORMAT_R32G32B32A32_TYPELESS: return DXGI_FORMAT_R32G32B32A32_FLOAT;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS: return DXGI_FORMAT_R16G16B16A16_FLOAT;
    case DXGI_FORMAT_R32G32_TYPELESS: return DXGI_FORMAT_R32G32_FLOAT;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS: return DXGI_FORMAT_R10G10B10A2_UNORM;
    case DXGI_FORMAT_R8G8B8A8_TYPELESS: return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: return uav ? DXGI_FORMAT_R8G8B8A8_UNORM : f;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS: return DXGI_FORMAT_B8G8R8A8_UNORM;
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: return uav ? DXGI_FORMAT_B8G8R8A8_UNORM : f;
    case DXGI_FORMAT_R16G16_TYPELESS: return DXGI_FORMAT_R16G16_FLOAT;
    case DXGI_FORMAT_R32_TYPELESS: return DXGI_FORMAT_R32_FLOAT;
    case DXGI_FORMAT_D32_FLOAT: return DXGI_FORMAT_R32_FLOAT;
    case DXGI_FORMAT_R32G8X24_TYPELESS:
    case DXGI_FORMAT_D32_FLOAT_S8X24_UINT: return DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
    case DXGI_FORMAT_R24G8_TYPELESS:
    case DXGI_FORMAT_D24_UNORM_S8_UINT: return DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
    case DXGI_FORMAT_R16_TYPELESS:
    case DXGI_FORMAT_D16_UNORM: return DXGI_FORMAT_R16_UNORM;
    case DXGI_FORMAT_R8_TYPELESS: return DXGI_FORMAT_R8_UNORM;
    case DXGI_FORMAT_R8G8_TYPELESS: return DXGI_FORMAT_R8G8_UNORM;
    default: return f;
    }
}

inline bool dittoSrIsFloatFormat(DXGI_FORMAT f) {
    switch (dittoSrViewFormat(f, false)) {
    case DXGI_FORMAT_R32G32B32A32_FLOAT:
    case DXGI_FORMAT_R32G32B32_FLOAT:
    case DXGI_FORMAT_R16G16B16A16_FLOAT:
    case DXGI_FORMAT_R11G11B10_FLOAT:
    case DXGI_FORMAT_R9G9B9E5_SHAREDEXP:
        return true;
    default:
        return false;
    }
}

// Populates DittoSrConstants from EDPE's vendor-neutral TemporalFrameInputs and DittoSrSettings.
inline void fillDittoSrConstants(DittoSrConstants& k,
                                 const DittoSrSettings& s,
                                 const TemporalFrameInputs& inputs,
                                 bool reset,
                                 bool hasExposure,
                                 bool autoExposure,
                                 bool hasReactive,
                                 bool history10,
                                 float prevJit[2]) {
    const uint32_t rw = inputs.renderWidth;
    const uint32_t rh = inputs.renderHeight;
    const uint32_t ow = inputs.outputWidth;
    const uint32_t oh = inputs.outputHeight;

    k = DittoSrConstants{};
    k.rs[0] = static_cast<float>(rw);
    k.rs[1] = static_cast<float>(rh);
    k.os[0] = static_cast<float>(ow);
    k.os[1] = static_cast<float>(oh);
    k.rsRcp[0] = rw ? (1.0f / static_cast<float>(rw)) : 0.0f;
    k.rsRcp[1] = rh ? (1.0f / static_cast<float>(rh)) : 0.0f;
    k.osRcp[0] = ow ? (1.0f / static_cast<float>(ow)) : 0.0f;
    k.osRcp[1] = oh ? (1.0f / static_cast<float>(oh)) : 0.0f;

    k.jit[0] = inputs.jitterX * s.jitterSignX;
    k.jit[1] = inputs.jitterY * s.jitterSignY;
    k.ratio = rw ? (static_cast<float>(ow) / static_cast<float>(rw)) : 1.0f;

    const float lo = (k.ratio <= 1.5f) ? 0.0f : (k.ratio >= 2.0f ? 1.0f : (k.ratio - 1.5f) / 0.5f);
    k.width = s.width * (0.875f + 0.125f * lo);
    k.alphaRest = s.alphaRest;
    k.conf = s.conf;
    k.reset = reset ? 1.0f : 0.0f;
    k.gammaRest = s.gammaRest;
    k.react = s.react;
    k.reactiveScale = s.reactiveScale;

    const float mvResX = inputs.motionIsLowRes ? static_cast<float>(rw) : static_cast<float>(ow);
    const float mvResY = inputs.motionIsLowRes ? static_cast<float>(rh) : static_cast<float>(oh);
    k.mvSize[0] = mvResX;
    k.mvSize[1] = mvResY;
    k.mvScale[0] = (mvResX > 0.0f) ? (s.mvSign * inputs.motionScaleX / mvResX) : 0.0f;
    k.mvScale[1] = (mvResY > 0.0f) ? (s.mvSign * inputs.motionScaleY / mvResY) : 0.0f;

    if (inputs.motionJittered && rw > 0 && rh > 0) {
        k.jitCancel[0] = (prevJit[0] - k.jit[0]) / static_cast<float>(rw);
        k.jitCancel[1] = (prevJit[1] - k.jit[1]) / static_cast<float>(rh);
    }
    prevJit[0] = k.jit[0];
    prevJit[1] = k.jit[1];

    k.depthInverted = inputs.depthInverted ? 1.0f : 0.0f;
    k.preExposure = 1.0f;
    k.hdr = inputs.colorIsHdr ? 1.0f : 0.0f;
    k.exposureScale = s.exposureScale;
    k.hasExposure = (hasExposure || autoExposure) ? 1.0f : 0.0f;
    k.hasReactive = hasReactive ? 1.0f : 0.0f;
    k.debugView = static_cast<float>(std::clamp(s.debugView, 0, 4));
    k.indicator = 0.0f;
    k.motionGamma = s.motionGamma;
    k.motionShare = s.motionShare;
    k.motionMinMax = s.motionMinMax;
    k.sharpness = std::clamp(s.sharpness, 0.0f, 1.0f);
    k.changeScale = s.changeScale;
    k.shareFar = s.shareFar;
    k.shareNear = s.shareNear;
    k.encodePower = s.encodePower;
    k.motionNear = s.motionNear;
    k.splitClip = s.splitClip;
    k.history10 = history10 ? 1.0f : 0.0f;

    k.frameWeight = std::clamp(s.frameWeight, 0.25f, 4.0f);
    const float r15 = (k.ratio <= 1.0f) ? 0.0f : (k.ratio >= 1.5f ? 1.0f : (k.ratio - 1.0f) / 0.5f);
    k.frameWeight *= 0.5f + 0.5f * r15;

    k.autoReactive = hasReactive ? 0.0f : s.autoReactive;
    k.stabStep = (s.stabStep > 0.01f) ? s.stabStep : 0.34f;

    const float hr = (k.ratio <= 2.0f) ? 0.0f : (k.ratio >= 3.0f ? 1.0f : (k.ratio - 2.0f));
    k.historySharpen = (s.historySharpen > 0.0f) ? (0.03f + 0.02f * hr) * s.historySharpen : 0.0f;

    const float as = (s.antiShimmer >= 0.0f) ? s.antiShimmer : (0.6f - 0.15f * hr);
    k.antiShimmer = std::clamp(as, 0.0f, 0.9f);

    k.rampLo = s.rampLo;
    k.rampHi = s.rampHi;
    k.alphaSlow = s.alphaSlow;
    k.shareFar *= 1.0f - 0.5f * hr;

    k.depthStab = std::clamp(s.depthStab, 0.0f, 1.0f);
    {
        const float zn = (inputs.cameraNow.depthB > 0.0f) ? inputs.cameraNow.depthB : 0.025f;
        const float fromM = (s.depthStabFrom > 1e-4f) ? s.depthStabFrom : 1e-4f;
        k.farNear = zn / fromM;
    }

    k.sharpenMode = (s.sharpenMode == 1 || s.sharpenMode == 2) ? static_cast<float>(s.sharpenMode) : 0.0f;
    k.upBits = static_cast<float>(
        (s.tempBox ? 1 : 0) |
        (s.linBlend ? 2 : 0) |
        ((s.linBlend == 2 || s.linBlend == 3) ? 8 : 0) |
        ((s.linBlend == 3 || s.linBlend == 4) ? 16 : 0) |
        (s.upThinLock ? 128 : 0) |
        (s.thinLineStability ? 256 : 0));

    // CAS at default 0.60 is "as reconstructed" — skip sharpening pass (matches DittoSR constants.h).
    if (k.sharpenMode == 0.0f && std::fabs(k.sharpness - 0.6f) < 0.005f) {
        k.sharpenMode = 2.0f;
    }

    k.autoExposure = autoExposure ? 1.0f : 0.0f;
    k.fusedSharpen = (s.debugView == 0 && k.sharpenMode == 0.0f && s.fusedSharpen > 0.0f && k.ratio <= 2.55f)
        ? s.fusedSharpen
        : 0.0f;
}

// Native Direct3D 11 SM 5.0 compute pipeline for DittoSR 0.7.0.
// Runs convert -> motion (fused at 1x) -> upscale -> sharpen directly on the game's D3D11 device.
class DittoSrPass {
public:
    bool initialize(ID3D11Device* device);
    void shutdown();
    void releaseResources();

    bool isInitialized() const { return initialized_; }
    const wchar_t* lastError() const { return lastError_; }

    void setSettings(const DittoSrSettings& settings) { settings_ = settings; }
    const DittoSrSettings& getSettings() const { return settings_; }

    void resetHistory() {
        resetPending_ = true;
        prevJit_[0] = 0.0f;
        prevJit_[1] = 0.0f;
    }

    bool evaluate(ID3D11DeviceContext* context,
                  const TemporalFrameInputs& inputs,
                  ID3D11Texture2D* destinationTexture,
                  bool callerRestoresState = false);

private:
    struct Tex {
        Microsoft::WRL::ComPtr<ID3D11Texture2D> res;
        Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> srv;
        Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> uav;
        DXGI_FORMAT fmt = DXGI_FORMAT_UNKNOWN;
        uint32_t w = 0;
        uint32_t h = 0;
    };

    bool compileShader(const char* label, const char* bodyHlsl, const D3D_SHADER_MACRO* defines,
                       ID3D11ComputeShader** outShader);
    bool makeTex(Tex& t, uint32_t w, uint32_t h, DXGI_FORMAT fmt);
    void releaseTextures();
    bool ensureTextures(ID3D11DeviceContext* context, uint32_t rw, uint32_t rh, uint32_t ow, uint32_t oh,
                        DXGI_FORMAT histFmt, DXGI_FORMAT stabFmt, bool* outResized);
    bool ensureStagingOutput(uint32_t w, uint32_t h, DXGI_FORMAT fmt);
    bool supportsTypedUavStore(DXGI_FORMAT fmt);

    ID3D11Device* device_ = nullptr;
    DittoSrSettings settings_{};
    bool initialized_ = false;
    bool resetPending_ = true;
    int cur_ = 0;
    bool texValid_ = false;
    float prevJit_[2]{0.0f, 0.0f};
    wchar_t lastError_[256] = L"";

    Microsoft::WRL::ComPtr<ID3D11ComputeShader> csConvert_;
    Microsoft::WRL::ComPtr<ID3D11ComputeShader> csMotion_;
    Microsoft::WRL::ComPtr<ID3D11ComputeShader> csUpscale_;
    Microsoft::WRL::ComPtr<ID3D11ComputeShader> csUpscaleAs_;
    Microsoft::WRL::ComPtr<ID3D11ComputeShader> csUpscaleFm_[2];
    Microsoft::WRL::ComPtr<ID3D11ComputeShader> csSharpen_;

    Microsoft::WRL::ComPtr<ID3D11Buffer> cb_;
    Microsoft::WRL::ComPtr<ID3D11SamplerState> sampler_;

    Tex mda_[2];
    Tex hist_[2];
    Tex aux_[2];
    Tex stab_[2];
    Tex mom_[2];
    Tex change1_;
    Tex expo_[2];
    Tex stagingOut_;

    struct FormatSupportEntry {
        DXGI_FORMAT fmt = DXGI_FORMAT_UNKNOWN;
        bool ok = false;
    };
    FormatSupportEntry supportCache_[4]{};
    ID3D11Texture2D* cachedDirectDestTex_ = nullptr;
    DXGI_FORMAT cachedDirectDestFmt_ = DXGI_FORMAT_UNKNOWN;
    Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> cachedDirectOutUav_;
};

} // namespace edpe
