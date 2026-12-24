#pragma once

#include "temporal_math.h"
#include "gbuffer_inputs.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <d3d11.h>

namespace edpe {

// Upscaler backend identity (AGENTS.md and PLAN.md section 4).
enum class UpscalerBackend : uint32_t {
    None = 0,
    NvidiaDlss = 1,
    AmdFsr = 2,
    Taa = 3,      // Modded TAA (EDPE TAAv2 multi-pass pipeline)
    BasicTaa = 4, // TAA (classic lightweight single-pass TAA)
    DittoSr = 5,  // DittoSR (native D3D11 SM 5.0 temporal upscaler)
    IntelXess = 6 // Intel XeSS (D3D11->D3D12 bridge via libxess.dll)
};

// Target reconstruction mode.
enum class UpscaleMode : uint32_t {
    Native = 0,           // 1:1 bypass / original game presentation
    NativeAA = 1,         // 1:1 native-resolution temporal AA (DLAA / FSR Native AA / TAA)
    Quality = 2,          // ~1.5x scaling per dimension (66.7% resolution)
    Balanced = 3,         // ~1.7x scaling per dimension (58.8% resolution)
    Performance = 4,      // 2.0x scaling per dimension (50.0% resolution)
    UltraPerformance = 5  // 3.0x scaling per dimension (33.3% resolution)
};

inline const wchar_t* getUpscalerBackendName(UpscalerBackend backend) {
    switch (backend) {
    case UpscalerBackend::None: return L"None (Bypass)";
    case UpscalerBackend::NvidiaDlss: return L"NVIDIA DLSS / DLAA";
    case UpscalerBackend::AmdFsr: return L"AMD FSR";
    case UpscalerBackend::Taa: return L"Modded TAA";
    case UpscalerBackend::BasicTaa: return L"TAA";
    case UpscalerBackend::DittoSr: return L"DittoSR";
    case UpscalerBackend::IntelXess: return L"Intel XeSS";
    default: return L"Unknown";
    }
}

inline const wchar_t* getUpscaleModeName(UpscaleMode mode) {
    switch (mode) {
    case UpscaleMode::Native: return L"Native";
    case UpscaleMode::NativeAA: return L"Native AA";
    case UpscaleMode::Quality: return L"Quality";
    case UpscaleMode::Balanced: return L"Balanced";
    case UpscaleMode::Performance: return L"Performance";
    case UpscaleMode::UltraPerformance: return L"Ultra Performance";
    default: return L"Unknown";
    }
}

inline float getUpscaleScaleFactor(UpscaleMode mode) {
    switch (mode) {
    case UpscaleMode::Native:
    case UpscaleMode::NativeAA:
        return 1.0f;
    case UpscaleMode::Quality:
        return 1.5f;
    case UpscaleMode::Balanced:
        return 1.7f;
    case UpscaleMode::Performance:
        return 2.0f;
    case UpscaleMode::UltraPerformance:
        return 3.0f;
    default:
        return 1.0f;
    }
}

// Computes input render resolution from presentation output resolution.
// Dimensions are rounded to even integers for GPU texture alignment.
inline bool calculateRenderResolution(uint32_t outputWidth, uint32_t outputHeight,
    UpscaleMode mode, uint32_t* outRenderWidth, uint32_t* outRenderHeight) {
    if (!outRenderWidth || !outRenderHeight || !outputWidth || !outputHeight) return false;
    if (mode == UpscaleMode::Native || mode == UpscaleMode::NativeAA) {
        *outRenderWidth = outputWidth;
        *outRenderHeight = outputHeight;
        return true;
    }
    const float scale = getUpscaleScaleFactor(mode);
    if (scale <= 0.0f) return false;

    uint32_t rw = static_cast<uint32_t>(std::round(static_cast<float>(outputWidth) / scale));
    uint32_t rh = static_cast<uint32_t>(std::round(static_cast<float>(outputHeight) / scale));
    // Ensure even dimensions and at least 2x2.
    rw = (std::max(2u, rw) + 1u) & ~1u;
    rh = (std::max(2u, rh) + 1u) & ~1u;

    // Render dimensions must not exceed output dimensions.
    rw = std::min(rw, outputWidth);
    rh = std::min(rh, outputHeight);

    *outRenderWidth = rw;
    *outRenderHeight = rh;
    return true;
}

// Automatically selects the closest UpscaleMode based on actual render vs output resolution.
inline UpscaleMode selectModeByRatio(uint32_t renderWidth, uint32_t outputWidth) {
    if (!outputWidth || renderWidth >= outputWidth) return UpscaleMode::NativeAA;
    const float ratio = static_cast<float>(renderWidth) / static_cast<float>(outputWidth);
    if (ratio >= 0.62f) return UpscaleMode::Quality;
    if (ratio >= 0.54f) return UpscaleMode::Balanced;
    if (ratio >= 0.42f) return UpscaleMode::Performance;
    return UpscaleMode::UltraPerformance;
}

// Vendor-neutral temporal inputs owned by EDPE (AGENTS.md & PLAN.md section 4/27).
// Represents the unified handoff boundary to any upscaler backend.
struct TemporalFrameInputs {
    // Primary scene textures (D3D11 resources for the 2D path).
    ID3D11Texture2D* color = nullptr;
    ID3D11ShaderResourceView* colorSrv = nullptr;

    ID3D11Texture2D* depth = nullptr;
    ID3D11ShaderResourceView* depthSrv = nullptr;
    ID3D11ShaderResourceView* prevDepthSrv = nullptr;

    ID3D11Texture2D* motionVectors = nullptr;
    ID3D11ShaderResourceView* motionSrv = nullptr;

    // Optional reactive mask (R8_UNORM, render resolution) from MotionPass (used by FSR and TAA).
    ID3D11Texture2D* reactiveMask = nullptr;
    ID3D11ShaderResourceView* reactiveMaskSrv = nullptr;

    // Optional pixel motion class (R8_UINT, render resolution) from MotionPass (used by TAAv2).
    ID3D11Texture2D* motionClass = nullptr;
    ID3D11ShaderResourceView* motionClassSrv = nullptr;

    ID3D11Texture2D* transparencyMask = nullptr;
    ID3D11ShaderResourceView* transparencyMaskSrv = nullptr;

    ID3D11Texture2D* exposure = nullptr;
    ID3D11ShaderResourceView* exposureSrv = nullptr;

    // Optional vendor-neutral G-Buffer handles latched at Pass 10 exit (Phase 18.1).
    GBufferFrameInputs gbuffer{};

    // Dimensions.
    uint32_t renderWidth = 0;
    uint32_t renderHeight = 0;
    uint32_t outputWidth = 0;
    uint32_t outputHeight = 0;

    // Subpixel jitter in render pixels (EDPE Halton sequence convention).
    float jitterX = 0.0f;
    float jitterY = 0.0f;
    float prevJitterX = 0.0f;
    float prevJitterY = 0.0f;

    // Elapsed frame delta time in milliseconds.
    float frameTimeMs = 0.0f;
    float sharpness = 0.0f;
    bool reset = false;

    // Camera projection states (current and previous frame).
    CameraProjection cameraNow{};
    CameraProjection cameraPrevious{};

    // Depth buffer convention: Elite uses reversed Z (depth = depthB / viewZ, clear = 0.0).
    bool depthInverted = true;
    bool depthInfinite = true;

    // Motion vector format convention: EDPE writes current->previous displacement in render pixels.
    bool motionJittered = false; // EDPE motion excludes subpixel projection jitter
    bool motionIsLowRes = true;  // Motion generated at render resolution
    bool colorIsHdr = true;      // True for linear HDR scene targets, false for tone-mapped LDR backbuffer

    // Optional inline MV reprojection for Classic TAA (BasicTaa) when no external MV consumer exists.
    bool inlineBasicTaaMotion = false;
    bool inlineMotionZeroTranslation = false;
    bool inlineMotionClampCockpit = true;
    bool inlineMotionInSrv = false;
    float inlineMotionViewmodelNearScale = 1.0f;
    float motionScaleX = 1.0f;   // Motion scale multiplier (supports sign inversion for debug/tuning)
    float motionScaleY = 1.0f;

    // Validates that all required inputs are present, finite, and dimensionally coherent.
    bool isValid(const wchar_t** outReason = nullptr) const {
        if (!renderWidth || !renderHeight) {
            if (outReason) *outReason = L"render dimensions must be non-zero";
            return false;
        }
        if (!outputWidth || !outputHeight) {
            if (outReason) *outReason = L"output dimensions must be non-zero";
            return false;
        }
        if (renderWidth > outputWidth || renderHeight > outputHeight) {
            if (outReason) *outReason = L"render dimensions exceed output dimensions";
            return false;
        }
        if (!color && !colorSrv) {
            if (outReason) *outReason = L"color resource missing";
            return false;
        }
        if (!depth && !depthSrv) {
            if (outReason) *outReason = L"depth resource missing";
            return false;
        }
        const bool hasMotion = (motionVectors != nullptr) || (motionSrv != nullptr);
        const bool hasInlineBasicMotion = inlineBasicTaaMotion && (depthSrv != nullptr);
        if (!hasMotion && !hasInlineBasicMotion) {
            if (outReason) *outReason = L"motion vectors resource missing";
            return false;
        }
        if (!std::isfinite(jitterX) || !std::isfinite(jitterY)) {
            if (outReason) *outReason = L"jitter values must be finite";
            return false;
        }
        if (!std::isfinite(frameTimeMs) || frameTimeMs < 0.0f) {
            if (outReason) *outReason = L"frame time must be non-negative and finite";
            return false;
        }
        return true;
    }
};

// NVIDIA DLSS / DLAA translated input parameters (docs/nvidia-dlaa-input-contract.md).
struct NvidiaDlssInputParams {
    float jitterX = 0.0f;         // In input/render pixels
    float jitterY = 0.0f;
    float motionScaleX = 1.0f;    // Motion scale multiplier
    float motionScaleY = 1.0f;
    bool depthInverted = true;    // NVSDK_NGX_DLSS_Feature_Flags_DepthInverted
    bool motionLowRes = true;     // NVSDK_NGX_DLSS_Feature_Flags_MVLowRes
    bool motionJittered = false;  // NVSDK_NGX_DLSS_Feature_Flags_MVJittered
    bool isHdr = true;            // NVSDK_NGX_DLSS_Feature_Flags_IsHDR
    bool inReset = false;         // InReset = 1 on scene cut or camera jump
    float sharpness = 0.0f;
    float frameTimeMs = 0.0f;
};

// Translates EDPE temporal conventions to NVIDIA NGX conventions.
inline bool translateToNvidia(const TemporalFrameInputs& inputs,
    NvidiaDlssInputParams* outParams, const wchar_t** outReason = nullptr) {
    if (!outParams) {
        if (outReason) *outReason = L"null output params pointer";
        return false;
    }
    if (!inputs.isValid(outReason)) return false;
    if (!inputs.motionVectors && !inputs.motionSrv) {
        if (outReason) *outReason = L"motion vectors resource missing";
        return false;
    }

    // Jitter: NGX expects jitter in input/render pixels (same unit as EDPE Halton).
    outParams->jitterX = inputs.jitterX;
    outParams->jitterY = inputs.jitterY;

    // Motion vector scale: EDPE generates displacement in render pixels.
    outParams->motionScaleX = inputs.motionScaleX;
    outParams->motionScaleY = inputs.motionScaleY;

    // Depth convention: Elite's reversed Z maps to DepthInverted.
    outParams->depthInverted = inputs.depthInverted;

    // Feature flags:
    outParams->motionLowRes = inputs.motionIsLowRes;
    outParams->motionJittered = inputs.motionJittered;
    outParams->isHdr = inputs.colorIsHdr;
    outParams->inReset = inputs.reset;
    outParams->sharpness = inputs.sharpness;
    outParams->frameTimeMs = inputs.frameTimeMs;
    return true;
}

// AMD FidelityFX FSR translated input parameters (docs/amd-fsr-input-contract.md).
struct AmdFsrInputParams {
    float jitterX = 0.0f;             // In render pixels
    float jitterY = 0.0f;
    float motionVectorScaleX = 1.0f;  // Screen pixel scale
    float motionVectorScaleY = 1.0f;
    float sharpness = 0.0f;
    bool depthInverted = true;        // FFX_FSR_ENABLE_DEPTH_INVERTED
    bool depthInfinite = true;        // FFX_FSR_ENABLE_DEPTH_INFINITE
    bool reset = false;               // reset flag on camera jump
    float frameTimeDeltaMs = 0.0f;
};

// Translates EDPE temporal conventions to AMD FidelityFX FSR conventions.
inline bool translateToAmd(const TemporalFrameInputs& inputs,
    AmdFsrInputParams* outParams, const wchar_t** outReason = nullptr) {
    if (!outParams) {
        if (outReason) *outReason = L"null output params pointer";
        return false;
    }
    if (!inputs.isValid(outReason)) return false;
    if (!inputs.motionVectors && !inputs.motionSrv) {
        if (outReason) *outReason = L"motion vectors resource missing";
        return false;
    }

    // Jitter: AMD FSR expects jitter applied to color/depth in pixel units.
    outParams->jitterX = inputs.jitterX;
    outParams->jitterY = inputs.jitterY;

    // Motion vector scale: EDPE generates render pixels; FSR expects screen pixels.
    outParams->motionVectorScaleX = inputs.motionScaleX;
    outParams->motionVectorScaleY = inputs.motionScaleY;

    // Depth convention: Elite reversed Z and infinite far plane.
    outParams->depthInverted = inputs.depthInverted;
    outParams->depthInfinite = inputs.depthInfinite;

    outParams->reset = inputs.reset;
    outParams->frameTimeDeltaMs = inputs.frameTimeMs;
    outParams->sharpness = inputs.sharpness;
    return true;
}

// Intel XeSS translated input parameters (docs/phase-16-intel-xess-research.md).
struct IntelXessInputParams {
    float jitterX = 0.0f;
    float jitterY = 0.0f;
    float motionScaleX = 1.0f;
    float motionScaleY = 1.0f;
    bool depthInverted = true;
    bool colorIsHdr = false;
    bool motionIsLowRes = true;
    bool motionJittered = false;
    bool reset = false;
};

inline bool translateToIntel(const TemporalFrameInputs& inputs,
    IntelXessInputParams* outParams, const wchar_t** outReason = nullptr) {
    if (!outParams) {
        if (outReason) *outReason = L"null output params pointer";
        return false;
    }
    if (!inputs.isValid(outReason)) return false;
    if (!inputs.motionVectors && !inputs.motionSrv) {
        if (outReason) *outReason = L"motion vectors resource missing";
        return false;
    }

    outParams->jitterX = inputs.jitterX;
    outParams->jitterY = inputs.jitterY;
    outParams->motionScaleX = inputs.motionScaleX;
    outParams->motionScaleY = inputs.motionScaleY;
    outParams->depthInverted = inputs.depthInverted;
    outParams->colorIsHdr = inputs.colorIsHdr;
    outParams->motionIsLowRes = inputs.motionIsLowRes;
    outParams->motionJittered = inputs.motionJittered;
    outParams->reset = inputs.reset;
    return true;
}

// Copies a sub-native scene color texture into an upscaler input texture while clamping
// the 1 px right column (x = w - 1) and bottom row (y = h - 1) from their interior neighbors.
// Prevents Cobra's 1 px unpopulated black atmosphere edge from causing edge ringing/flicker.
inline void copyWithSubNativeEdgeClamp(ID3D11DeviceContext* ctx,
                                       ID3D11Texture2D* dst,
                                       ID3D11Texture2D* src,
                                       UINT w,
                                       UINT h) {
    if (!ctx || !dst || !src || w == 0 || h == 0) return;
    ctx->CopyResource(dst, src);
    if (w >= 2) {
        const D3D11_BOX rightBox{w - 2, 0, 0, w - 1, h, 1};
        ctx->CopySubresourceRegion(dst, 0, w - 1, 0, 0, src, 0, &rightBox);
    }
    if (h >= 2) {
        const D3D11_BOX botBox{0, h - 2, 0, w, h - 1, 1};
        ctx->CopySubresourceRegion(dst, 0, 0, h - 1, 0, src, 0, &botBox);
    }
    if (w >= 2 && h >= 2) {
        const D3D11_BOX cornerBox{w - 2, h - 2, 0, w - 1, h - 1, 1};
        ctx->CopySubresourceRegion(dst, 0, w - 1, h - 1, 0, src, 0, &cornerBox);
    }
}

struct ReconstructionOutputTarget {
    uint32_t reconWidth = 0;
    uint32_t reconHeight = 0;
    uint32_t presentWidth = 0;
    uint32_t presentHeight = 0;
    bool needsPresentBlit = false;
};

inline ReconstructionOutputTarget resolveReconstructionOutputTarget(
    uint32_t swapchainW, uint32_t swapchainH,
    uint32_t gameDisplayW, uint32_t gameDisplayH,
    bool isBorderless) {
    ReconstructionOutputTarget out{};
    out.presentWidth = swapchainW;
    out.presentHeight = swapchainH;
    out.reconWidth = swapchainW;
    out.reconHeight = swapchainH;
    if (!swapchainW || !swapchainH) return out;
    if (isBorderless &&
        gameDisplayW >= 320u && gameDisplayH >= 240u &&
        gameDisplayW <= 7680u && gameDisplayH <= 4320u) {
        out.reconWidth = gameDisplayW;
        out.reconHeight = gameDisplayH;
        out.needsPresentBlit = (gameDisplayW != swapchainW || gameDisplayH != swapchainH);
    }
    return out;
}

struct InlineMotionConstants {
    float rel0[4];             // R_prev^T * R_now row 0 + t_rel.x
    float rel1[4];             // R_prev^T * R_now row 1 + t_rel.y
    float rel2[4];             // R_prev^T * R_now row 2 + t_rel.z
    float invProj[4];          // 2/w, -2/h, 1/now.scaleX, 1/now.scaleY
    float prevProjHalf[4];     // prev.scaleX*0.5*w, -prev.scaleY*0.5*h, 0.5*w, 0.5*h
    float motionInfo[4];       // depthB, celestialDepthThresh, minWeaponDepth, flags (bit0=hasStencil, bit1=clampCockpit)
    float jitterAndCockpit[4]; // jitterX, jitterY, minCockpitDepth, 0
};
static_assert(sizeof(InlineMotionConstants) == 112u, "InlineMotionConstants must be 112 bytes");

inline bool hasValidMotionCameras(const CameraProjection& now,
                                  const CameraProjection& previous,
                                  uint32_t width,
                                  uint32_t height,
                                  float jitterX,
                                  float jitterY) noexcept {
    if (width == 0u || height == 0u) return false;
    if (!(now.scaleX > 0.0f && now.scaleY > 0.0f && now.depthB > 0.0f &&
          previous.scaleX > 0.0f && previous.scaleY > 0.0f)) {
        return false;
    }
    if (!std::isfinite(now.scaleX) || !std::isfinite(now.scaleY) ||
        !std::isfinite(now.depthB) || !std::isfinite(previous.scaleX) ||
        !std::isfinite(previous.scaleY) ||
        !std::isfinite(jitterX) || !std::isfinite(jitterY)) {
        return false;
    }
    for (float v : now.worldFromView) {
        if (!std::isfinite(v)) return false;
    }
    for (float v : previous.worldFromView) {
        if (!std::isfinite(v)) return false;
    }
    return true;
}

inline bool buildInlineMotionConstants(const CameraProjection& now,
                                       const CameraProjection& previous,
                                       uint32_t width,
                                       uint32_t height,
                                       float jitterX,
                                       float jitterY,
                                       bool zeroTranslation,
                                       bool clampCockpit,
                                       bool inSrv,
                                       float viewmodelNearScale,
                                       bool hasSceneStencil,
                                       InlineMotionConstants& out) noexcept {
    out = {};
    if (!hasValidMotionCameras(now, previous, width, height, jitterX, jitterY)) {
        return false;
    }
    // Precompute relative view-space transform M_rel = R_prev^T * R_now,
    // t_rel = R_prev^T * (t_now - t_prev) in double precision (matches MotionPass::render).
    const double dx = zeroTranslation ? 0.0
        : (static_cast<double>(now.worldFromView[3]) - static_cast<double>(previous.worldFromView[3]));
    const double dy = zeroTranslation ? 0.0
        : (static_cast<double>(now.worldFromView[7]) - static_cast<double>(previous.worldFromView[7]));
    const double dz = zeroTranslation ? 0.0
        : (static_cast<double>(now.worldFromView[11]) - static_cast<double>(previous.worldFromView[11]));
    float* rows[3] = {out.rel0, out.rel1, out.rel2};
    for (unsigned r = 0; r < 3; ++r) {
        const double p0 = static_cast<double>(previous.worldFromView[0 * 4 + r]);
        const double p1 = static_cast<double>(previous.worldFromView[1 * 4 + r]);
        const double p2 = static_cast<double>(previous.worldFromView[2 * 4 + r]);
        for (unsigned c = 0; c < 3; ++c) {
            rows[r][c] = static_cast<float>(
                p0 * static_cast<double>(now.worldFromView[0 * 4 + c]) +
                p1 * static_cast<double>(now.worldFromView[1 * 4 + c]) +
                p2 * static_cast<double>(now.worldFromView[2 * 4 + c]));
        }
        rows[r][3] = static_cast<float>(p0 * dx + p1 * dy + p2 * dz);
    }
    const float wf = static_cast<float>(width);
    const float hf = static_cast<float>(height);
    out.invProj[0] = 2.0f / wf;
    out.invProj[1] = -2.0f / hf;
    out.invProj[2] = 1.0f / now.scaleX;
    out.invProj[3] = 1.0f / now.scaleY;

    out.prevProjHalf[0] = previous.scaleX * (0.5f * wf);
    out.prevProjHalf[1] = -previous.scaleY * (0.5f * hf);
    out.prevProjHalf[2] = 0.5f * wf;
    out.prevProjHalf[3] = 0.5f * hf;

    const float vmScale = std::isfinite(viewmodelNearScale)
        ? std::clamp(viewmodelNearScale, 0.05f, 1.0f)
        : 1.0f;
    const float weaponMaxZ = std::clamp(1.62f * vmScale, 0.60f, 1.65f);
    const uint32_t flags = (hasSceneStencil ? 1u : 0u) | (clampCockpit ? 2u : 0u);
    out.motionInfo[0] = now.depthB;
    out.motionInfo[1] = now.depthB / 50000.0f;
    out.motionInfo[2] = now.depthB / weaponMaxZ;
    out.motionInfo[3] = static_cast<float>(flags);

    const float maxCockpitZ = inSrv ? 2.5f : 5.0f;
    out.jitterAndCockpit[0] = jitterX;
    out.jitterAndCockpit[1] = jitterY;
    out.jitterAndCockpit[2] = now.depthB / maxCockpitZ;
    out.jitterAndCockpit[3] = 0.0f;
    return true;
}

struct BasicTaaInlineMotionParams {
    UpscalerBackend backend = UpscalerBackend::None;
    bool fgActive = false;
    bool needsResidualFlow = false;
    bool debugMvOverlay = false;
    bool zeroMotionVectors = false;
    bool cameraTraceMvReadback = false;
    bool cmpSeqActive = false;
    bool hasWeaponMotion = false;
    bool hasCelestialMotion = false;
    bool hasHoloMask = false;
    bool clampCockpit = true;
    bool hasPrevDepth = false;
    bool hasDepthSrv = false;
    CameraProjection cameraNow{};
    CameraProjection cameraPrevious{};
    uint32_t renderWidth = 0;
    uint32_t renderHeight = 0;
    float jitterX = 0.0f;
    float jitterY = 0.0f;
};

inline bool canInlineBasicTaaMotion(const BasicTaaInlineMotionParams& p) noexcept {
    if (p.backend != UpscalerBackend::BasicTaa) return false;
    if (p.fgActive || p.needsResidualFlow || p.debugMvOverlay ||
        p.zeroMotionVectors || p.cameraTraceMvReadback || p.cmpSeqActive) {
        return false;
    }
    if (p.hasWeaponMotion || p.hasCelestialMotion || p.hasHoloMask) {
        return false;
    }
    if (p.clampCockpit && p.hasPrevDepth) {
        return false;
    }
    if (!p.hasDepthSrv) {
        return false;
    }
    return hasValidMotionCameras(p.cameraNow, p.cameraPrevious,
        p.renderWidth, p.renderHeight, p.jitterX, p.jitterY);
}

} // namespace edpe
