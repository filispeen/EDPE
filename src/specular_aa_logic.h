#pragma once

#include "gbuffer_inputs.h"

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace edpe {

struct SpecularAaParams {
    bool enabled = false;            // Opt-in Research Gate (default OFF; safe fail-open)
    float varianceScale = 0.25f;     // sigma^2 scaling factor [0, 1]
    float maxKernelVariance = 0.18f; // kappa upper bound (Tokuyoshi & Kaplanyan 2019/2021)
};

struct SpecularAaGateResult {
    bool shouldRun = false;
    const char* reason = "unknown";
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

// Tokuyoshi & Kaplanyan (I3D 2019 / JCGT 2021) geometric specular AA roughness variance filter
// calibrated to Cobra 4.5.x DXBC GGX parameterization (alpha = r^2, alpha^2 = r^4):
//   alpha_bar^2 = clamp(r^4 + min(2 * varianceScale * normalDerivSq, kappa), 0, 1)
//   r_bar = sqrt(sqrt(alpha_bar^2))
// Guarantees:
//   - monotonicity: r_bar >= r
//   - range: r_bar in [0, 1]
//   - identity on flat surfaces: normalDerivSq == 0 => r_bar == r
//   - full NaN/Inf safety
inline float filterRoughnessTokuyoshiKaplanyan(
    float perceptualRoughness,
    float normalDerivSq,
    float varianceScale,
    float maxKernelVariance = 0.18f) {
    const float r = clamp01Finite(perceptualRoughness, 0.0f);
    if (!isFiniteFloat(normalDerivSq) || normalDerivSq <= 0.0f ||
        !isFiniteFloat(varianceScale) || varianceScale <= 0.0f) {
        return r;
    }
    const float kappa = std::clamp(
        isFiniteFloat(maxKernelVariance) ? maxKernelVariance : 0.18f,
        0.0f, 1.0f);
    const float sigma2 = std::clamp(varianceScale, 0.0f, 1.0f);
    const float traceSigma = (std::min)(normalDerivSq, 8.0f);
    const float kernelVar = (std::min)(2.0f * sigma2 * traceSigma, kappa);
    const float alpha = r * r;
    const float alpha2 = alpha * alpha;
    const float filteredAlpha2 = std::clamp(alpha2 + kernelVar, 0.0f, 1.0f);
    const float filtered = std::sqrt(std::sqrt(filteredAlpha2));
    return std::clamp((std::max)(r, filtered), 0.0f, 1.0f);
}

} // namespace edpe
