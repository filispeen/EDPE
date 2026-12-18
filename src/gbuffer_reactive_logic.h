#pragma once

#include "gbuffer_inputs.h"

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace edpe {

struct GBufferReactiveParams {
    bool enabled = true;
    float strength = 0.65f;                // User-tunable multiplier [0, 1]
    float maxContribution = 0.75f;         // Hard cap to preserve temporal stability on diffuse surfaces
    float roughnessThreshold = 0.45f;      // Perceptual roughness cutoff for glossy/specular surfaces
    float normalGradientThreshold = 0.12f; // Minimum normal discontinuity for thin-geometry specular boost
};

struct GBufferReactiveGateResult {
    bool shouldRun = false;
    const char* reason = "unknown";
};

inline GBufferReactiveGateResult evaluateGBufferReactiveGate(
    const GBufferFrameInputs& gbuffer,
    uint64_t expectedFrame,
    uint32_t expectedWidth,
    uint32_t expectedHeight,
    const GBufferReactiveParams& params,
    bool hasOutputUav) {
    if (!params.enabled) {
        return {false, "disabled_by_config"};
    }
    if (!isFiniteFloat(params.strength) || params.strength <= 0.0f) {
        return {false, "zero_strength"};
    }
    if (!hasOutputUav) {
        return {false, "missing_output_uav"};
    }
    if (!gbuffer.isValidForFrame(expectedFrame, expectedWidth, expectedHeight)) {
        return {false, "invalid_or_stale_gbuffer"};
    }
    if (!gbuffer.packedNormalsSrv || !gbuffer.materialSrv) {
        return {false, "missing_gbuffer_srvs"};
    }
    return {true, "ok"};
}

// Converts DXBC-verified Cobra RTV2.rgb Specular F0 into a [0, 1] metallic proxy
// (dielectrics cluster at F0 ~= 0.04 -> 0.0; conductive metals F0 > 0.5 -> elevated weight).
inline float metallicProxyFromSpecularF0(float f0R, float f0G, float f0B) {
    const float f0 = (std::max)(clamp01Finite(f0R, 0.04f),
                                (std::max)(clamp01Finite(f0G, 0.04f), clamp01Finite(f0B, 0.04f)));
    return std::clamp((f0 - 0.04f) / 0.96f, 0.0f, 1.0f);
}

// Pure CPU reference matching src/gbuffer_reactive_shader.h (Phase 18.2a).
// Computes bounded specular/thin-geometry reactivity from DXBC-verified G-Buffer attributes
// (RTV0.r perceptual roughness, RTV0.gb Lambert Azimuthal normal gradient, RTV2.rgb F0 metallic proxy)
// and merges with existingReactive via max() so HoloMotionMask / existing flags are preserved.
inline float computeGBufferReactiveValue(
    float existingReactive,
    float perceptualRoughness,
    float metallic,
    float normalGradient,
    float reversedZDepth,
    const GBufferReactiveParams& params) {
    const float baseReactive = clamp01Finite(existingReactive, 0.0f);
    if (!params.enabled || !isFiniteFloat(params.strength) || params.strength <= 0.0f) {
        return baseReactive;
    }
    // Sky / background pixels (reversed-Z depth == 0) receive no G-Buffer specular boost.
    if (!isFiniteFloat(reversedZDepth) || reversedZDepth <= 1e-6f) {
        return baseReactive;
    }

    const float rough = std::clamp(clamp01Finite(perceptualRoughness, 1.0f), 0.05f, 1.0f);
    const float metal = clamp01Finite(metallic, 0.0f);
    const float nGrad = (isFiniteFloat(normalGradient) && normalGradient > 0.0f)
        ? (std::min)(normalGradient, 4.0f)
        : 0.0f;

    const float roughThresh = std::clamp(
        isFiniteFloat(params.roughnessThreshold) ? params.roughnessThreshold : 0.45f,
        0.05f, 0.95f);
    const float gradThresh = std::clamp(
        isFiniteFloat(params.normalGradientThreshold) ? params.normalGradientThreshold : 0.12f,
        0.01f, 1.0f);

    // Glossiness factor: 1.0 at roughness=0, smoothly drops to 0.0 at roughness >= roughThresh.
    const float gloss = std::clamp((roughThresh - rough) / roughThresh, 0.0f, 1.0f);
    if (gloss <= 0.0f) {
        return baseReactive;
    }

    // Normal gradient / glint edge factor (suppresses flat matte surfaces).
    const float edgeGrad = std::clamp((nGrad - gradThresh) / (std::max)(1.0f - gradThresh, 0.1f), 0.0f, 1.0f);

    // Metallic surfaces with low roughness get a moderate baseline specular reactivity
    // (hangar SSR floors, ship hulls), boosted sharply on grazing normal discontinuities (Coriolis trusses).
    const float specularBase = gloss * metal * 0.35f;
    const float specularEdge = gloss * edgeGrad * (0.65f + 0.35f * metal);
    const float rawSignal = std::clamp(specularBase + specularEdge, 0.0f, 1.0f);

    const float cap = std::clamp(
        isFiniteFloat(params.maxContribution) ? params.maxContribution : 0.75f,
        0.0f, 1.0f);
    const float strength = std::clamp(params.strength, 0.0f, 1.0f);
    const float gbufferReactive = std::clamp(rawSignal * strength, 0.0f, cap);

    return (std::max)(baseReactive, gbufferReactive);
}

} // namespace edpe
