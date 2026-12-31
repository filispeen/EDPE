#pragma once

#include "gbuffer_inputs.h"

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace edpe {

// Tokuyoshi & Kaplanyan, "Stable Geometric Specular Antialiasing with Projected-Space NDF
// Filtering" (JCGT 2021, Vol. 10, No. 2, p. 47, Listing 5):
//   SIGMA2 = 1 / (2 * pi) ~= 0.15915494, KAPPA = 0.18.
inline constexpr float kJcgt2021Sigma2 = 0.15915494f;
inline constexpr float kJcgt2021Kappa = 0.18f;

struct SpecularAaParams {
    bool enabled = false;                      // Opt-in Research Gate (default OFF; safe fail-open)
    float varianceScale = kJcgt2021Sigma2;     // sigma^2 scaling factor [0, 1]
    float maxKernelVariance = kJcgt2021Kappa;  // kappa upper bound (JCGT 2021 Listing 5)
};

struct SpecularAaGateResult {
    bool shouldRun = false;
    const char* reason = "unknown";
};

// Coordinates one-shot per-frame Specular AA execution at Pass 23 Deferred Lighting entry
// rather than the first G-Buffer MRT exit (Cobra binds 4-MRT multiple times per frame:
// Pass 09 world/exterior, Pass 10 cockpit/ship interior, and Pass 13 decals).
struct SpecularAaFrameTrigger {
    uint64_t armedFrame = ~0ull;
    uint64_t lastDispatchedFrame = ~0ull;

    void onPrimaryGbufferObserved(uint64_t frameIndex, bool enabled) {
        if (!enabled) {
            armedFrame = ~0ull;
            return;
        }
        if (lastDispatchedFrame != frameIndex) {
            armedFrame = frameIndex;
        }
    }

    bool isArmedFor(uint64_t frameIndex) const {
        return armedFrame == frameIndex && lastDispatchedFrame != frameIndex;
    }

    bool tryConsumeTrigger(uint64_t frameIndex, bool enabled, bool isDeferredLightTrigger) {
        if (!enabled || !isDeferredLightTrigger || !isArmedFor(frameIndex)) {
            return false;
        }
        armedFrame = ~0ull;
        lastDispatchedFrame = frameIndex;
        return true;
    }

    void reset() {
        armedFrame = ~0ull;
        lastDispatchedFrame = ~0ull;
    }
};

// Evaluates whether Phase 18.2b Pre-Lighting Geometric Specular AA may execute on Cobra's
// live RTV0 texture (R10G10B10A2_TYPELESS / R10G10B10A2_UNORM), which stores perceptual
// roughness in .r and Lambert Azimuthal view-space normals in .gb.
inline SpecularAaGateResult evaluateSpecularAaGate(
    const GBufferFrameInputs& gbuffer,
    uint64_t expectedFrame,
    uint32_t expectedWidth,
    uint32_t expectedHeight,
    bool hasLiveRtv0,
    uint32_t liveRtv0Format,
    bool isLoadingOrMenu,
    const SpecularAaParams& params) {
    if (!params.enabled) {
        return {false, "disabled_by_config"};
    }
    if (!isFiniteFloat(params.varianceScale) || params.varianceScale <= 0.0f) {
        return {false, "zero_variance_scale"};
    }
    if (!isFiniteFloat(params.maxKernelVariance) || params.maxKernelVariance <= 0.0f) {
        return {false, "zero_max_kernel_variance"};
    }
    if (isLoadingOrMenu) {
        return {false, "loading_or_menu_standdown"};
    }
    if (!hasLiveRtv0) {
        return {false, "missing_live_rtv0"};
    }
    if (liveRtv0Format != kDxgiFormatR10G10B10A2Unorm) {
        return {false, "unsupported_rtv0_format"};
    }
    if (!gbuffer.isValidForFrame(expectedFrame, expectedWidth, expectedHeight)) {
        return {false, "invalid_or_stale_gbuffer"};
    }
    if (!gbuffer.packedNormalsSrv) {
        return {false, "missing_rtv0_srv"};
    }
    return {true, "ok"};
}

inline float normalDistSqFinite(const float a[3], const float b[3]) {
    if (!a || !b) return 0.0f;
    const float dx = a[0] - b[0];
    const float dy = a[1] - b[1];
    const float dz = a[2] - b[2];
    const float d2 = dx * dx + dy * dy + dz * dz;
    return isFiniteFloat(d2) ? (std::max)(d2, 0.0f) : 0.0f;
}

// Symmetric 4-neighbor depth-gated squared normal derivative matching kSpecularAaShader:
//   - If both neighbors along an axis are valid: 0.5 * (|nP - nC|^2 + |nC - nM|^2)
//   - If only one neighbor is valid:             single-sided squared difference
//   - If neither is valid:                       0
// Unlike central differences (nR - nL)/2, this never cancels out on a 1-pixel ridge/peak,
// and unlike forward-only differences it preserves filtering on right/bottom silhouette edges.
inline float computeSymmetricNormalDerivSq(
    const float nC[3],
    const float nR[3], bool okR,
    const float nL[3], bool okL,
    const float nD[3], bool okD,
    const float nU[3], bool okU) {
    if (!nC || !isFiniteFloat(nC[0]) || !isFiniteFloat(nC[1]) || !isFiniteFloat(nC[2])) {
        return 0.0f;
    }

    auto finiteVec3 = [](const float v[3]) {
        return v && isFiniteFloat(v[0]) && isFiniteFloat(v[1]) && isFiniteFloat(v[2]);
    };

    const bool validR = okR && finiteVec3(nR);
    const bool validL = okL && finiteVec3(nL);
    const bool validD = okD && finiteVec3(nD);
    const bool validU = okU && finiteVec3(nU);

    float duSq = 0.0f;
    if (validR && validL) {
        duSq = 0.5f * (normalDistSqFinite(nR, nC) + normalDistSqFinite(nC, nL));
    } else if (validR) {
        duSq = normalDistSqFinite(nR, nC);
    } else if (validL) {
        duSq = normalDistSqFinite(nC, nL);
    }

    float dvSq = 0.0f;
    if (validD && validU) {
        dvSq = 0.5f * (normalDistSqFinite(nD, nC) + normalDistSqFinite(nC, nU));
    } else if (validD) {
        dvSq = normalDistSqFinite(nD, nC);
    } else if (validU) {
        dvSq = normalDistSqFinite(nC, nU);
    }

    const float total = duSq + dvSq;
    if (!isFiniteFloat(total) || total <= 0.0f) return 0.0f;
    return std::clamp(total, 0.0f, 8.0f);
}

// Pre-lighting Geometric Specular AA roughness filter with (1 - F0) reflectivity scaling:
//   r_bar = sqrt(clamp(r^2 + min(2 * varianceScale * normalDerivSq, kappa) * (1 - F0), 0, 1))
// Tuned for Cobra's RTV0.r perceptual roughness and RTV2.rgb F0 layout (smooth slider response
// without excessive edge outlines on highly reflective chrome).
// Guarantees:
//   - monotonicity: r_bar >= r
//   - range: r_bar in [0, 1]
//   - identity on flat surfaces or perfect mirrors (F0 == 1): r_bar == r
//   - full NaN/Inf safety
inline float filterRoughnessTokuyoshiKaplanyan(
    float perceptualRoughness,
    float normalDerivSq,
    float varianceScale,
    float maxKernelVariance = kJcgt2021Kappa,
    float specularF0 = 0.0f) {
    const float r = clamp01Finite(perceptualRoughness, 0.0f);
    if (!isFiniteFloat(normalDerivSq) || normalDerivSq <= 0.0f ||
        !isFiniteFloat(varianceScale) || varianceScale <= 0.0f) {
        return r;
    }
    const float kappa = std::clamp(
        isFiniteFloat(maxKernelVariance) ? maxKernelVariance : kJcgt2021Kappa,
        0.0f, 1.0f);
    const float sigma2 = std::clamp(varianceScale, 0.0f, 1.0f);
    const float traceSigma = (std::min)(normalDerivSq, 8.0f);
    const float f0 = clamp01Finite(specularF0, 0.0f);
    const float f0Scale = 1.0f - f0;
    const float kernelVar = (std::min)(2.0f * sigma2 * traceSigma, kappa) * f0Scale;
    const float filteredR2 = std::clamp(r * r + kernelVar, 0.0f, 1.0f);
    const float filtered = std::sqrt(filteredR2);
    return std::clamp((std::max)(r, filtered), 0.0f, 1.0f);
}

} // namespace edpe
