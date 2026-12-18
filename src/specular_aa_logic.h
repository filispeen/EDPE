#pragma once

#include "gbuffer_inputs.h"

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace edpe {

struct SpecularAaParams {
    bool enabled = false;           // Opt-in Research Gate (default OFF until live Pass 23-24 DXBC confirmation)
    float varianceScale = 0.25f;    // sigma^2 scaling factor [0, 1]
    float maxKernelVariance = 0.18f; // kappa upper bound (Tokuyoshi & Kaplanyan 2019/2021)
};

struct SpecularAaGateResult {
    bool shouldRun = false;
    const char* reason = "unknown";
};

inline SpecularAaGateResult evaluateSpecularAaGate(
    const GBufferFrameInputs& gbuffer,
    uint64_t expectedFrame,
    uint32_t expectedWidth,
    uint32_t expectedHeight,
    bool hasLiveRtv2,
    uint32_t liveRtv2Format,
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
    if (!hasLiveRtv2) {
        return {false, "missing_live_rtv2"};
    }
    if (liveRtv2Format != kDxgiFormatR8G8B8A8Unorm) {
        return {false, "unsupported_rtv2_format"};
    }
    if (!gbuffer.isValidForFrame(expectedFrame, expectedWidth, expectedHeight)) {
        return {false, "invalid_or_stale_gbuffer"};
    }
    if (!gbuffer.packedNormalsSrv || !gbuffer.materialSrv) {
        return {false, "missing_gbuffer_srvs"};
    }
    return {true, "ok"};
}

// Tokuyoshi & Kaplanyan (I3D 2019 / JCGT 2021) geometric specular AA roughness variance filter:
//   roughness' = sqrt(clamp(roughness^2 + min(2 * varianceScale * normalDerivSq, kappa), 0, 1))
// Guarantees:
//   - monotonicity: roughness' >= roughness
//   - range: roughness' in [0, 1]
//   - identity on flat surfaces: normalDerivSq == 0 => roughness' == roughness
//   - full NaN/Inf safety
inline float filterRoughnessTokuyoshiKaplanyan(
    float roughness,
    float normalDerivSq,
    float varianceScale,
    float maxKernelVariance = 0.18f) {
    const float r = clamp01Finite(roughness, 0.0f);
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
    const float filteredSq = std::clamp(r * r + kernelVar, 0.0f, 1.0f);
    const float filtered = std::sqrt(filteredSq);
    return std::clamp((std::max)(r, filtered), 0.0f, 1.0f);
}

} // namespace edpe
