#include "specular_aa_logic.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <limits>

namespace {

int g_failures = 0;

void expectTrue(bool cond, const char* msg) {
    if (!cond) {
        std::fprintf(stderr, "FAIL: %s\n", msg);
        ++g_failures;
    }
}

void expectNear(float actual, float expected, float eps, const char* msg) {
    if (!std::isfinite(actual) || std::fabs(actual - expected) > eps) {
        std::fprintf(stderr, "FAIL: %s (actual=%.6f expected=%.6f eps=%.6f)\n",
                     msg, actual, expected, eps);
        ++g_failures;
    }
}

void testTokuyoshiKaplanyanFormula() {
    // 1. Zero normal gradient -> exact identity (roughness' == roughness)
    for (float r : {0.0f, 0.1f, 0.35f, 0.7f, 1.0f}) {
        const float out = edpe::filterRoughnessTokuyoshiKaplanyan(r, 0.0f, 0.25f, 0.18f);
        expectNear(out, r, 1e-6f, "zero normal gradient must preserve roughness exactly");
    }

    // 2. Monotonicity and bounds [0, 1] across varying derivatives
    float prev = 0.20f;
    for (float deriv : {0.01f, 0.05f, 0.20f, 0.50f, 2.0f, 100.0f}) {
        const float out = edpe::filterRoughnessTokuyoshiKaplanyan(0.20f, deriv, 0.25f, 0.18f);
        expectTrue(out >= prev - 1e-6f, "filtered roughness must be monotonically non-decreasing");
        expectTrue(out >= 0.20f && out <= 1.0f, "filtered roughness must stay in [r, 1]");
        prev = out;
    }

    // 3. Kappa upper bound check in Cobra DXBC GGX alpha^2 = r^4 space:
    //    r_bar = sqrt(sqrt(0.2^4 + 0.18)) = (0.0016 + 0.18)^0.25
    const float capped = edpe::filterRoughnessTokuyoshiKaplanyan(0.20f, 50.0f, 1.0f, 0.18f);
    expectNear(capped, std::sqrt(std::sqrt(0.0016f + 0.18f)), 1e-5f,
               "variance must be clamped by kappa in GGX r^4 space");

    // 4. NaN / Inf resilience
    const float nanVal = std::numeric_limits<float>::quiet_NaN();
    const float infVal = std::numeric_limits<float>::infinity();
    const float outNanDeriv = edpe::filterRoughnessTokuyoshiKaplanyan(0.30f, nanVal, 0.25f, 0.18f);
    expectNear(outNanDeriv, 0.30f, 1e-6f, "NaN derivative must preserve roughness");
    const float outInfDeriv = edpe::filterRoughnessTokuyoshiKaplanyan(0.30f, infVal, 0.25f, 0.18f);
    expectNear(outInfDeriv, 0.30f, 1e-6f, "Inf derivative must preserve roughness");
    const float outNanRough = edpe::filterRoughnessTokuyoshiKaplanyan(nanVal, 0.5f, 0.25f, 0.18f);
    expectTrue(std::isfinite(outNanRough) && outNanRough >= 0.0f && outNanRough <= 1.0f,
               "NaN roughness must return finite [0,1]");
}

void testSpecularAaResearchGate() {
    auto* dummyNormals = reinterpret_cast<ID3D11ShaderResourceView*>(0x3001);
    auto* dummyMaterial = reinterpret_cast<ID3D11ShaderResourceView*>(0x3002);
    auto* dummyDepth = reinterpret_cast<ID3D11ShaderResourceView*>(0x3003);

    edpe::GBufferFrameInputs gb{};
    gb.packedNormalsSrv = dummyNormals;
    gb.materialSrv = dummyMaterial;
    gb.depthSrv = dummyDepth;
    gb.width = 2560;
    gb.height = 1440;
    gb.renderWidth = 2560;
    gb.renderHeight = 1440;
    gb.frameIndex = 77;
    gb.validForCurrentFrame = true;

    // Default params must be OFF (opt-in Research Gate)
    edpe::SpecularAaParams params{};
    expectTrue(!params.enabled, "SpecularAaParams must default to enabled=false");
    auto r = edpe::evaluateSpecularAaGate(
        gb, 77, 2560, 1440, true, edpe::kDxgiFormatR10G10B10A2Unorm, false, params);
    expectTrue(!r.shouldRun, "default disabled gate must not run");

    // Opt-in enabled happy path on DXBC-verified RTV0 (R10G10B10A2_UNORM)
    params.enabled = true;
    r = edpe::evaluateSpecularAaGate(
        gb, 77, 2560, 1440, true, edpe::kDxgiFormatR10G10B10A2Unorm, false, params);
    expectTrue(r.shouldRun, "enabled gate with valid RTV0 (R10G10B10A2_UNORM) must run");

    // Fail-open on null live RTV0
    r = edpe::evaluateSpecularAaGate(
        gb, 77, 2560, 1440, false, edpe::kDxgiFormatR10G10B10A2Unorm, false, params);
    expectTrue(!r.shouldRun, "null live RTV0 must fail open");

    // Fail-open on unsupported RTV0 format (e.g. R8G8B8A8_UNORM)
    r = edpe::evaluateSpecularAaGate(
        gb, 77, 2560, 1440, true, edpe::kDxgiFormatR8G8B8A8Unorm, false, params);
    expectTrue(!r.shouldRun, "unsupported RTV0 format must fail open");

    // Fail-open during loading/menu
    r = edpe::evaluateSpecularAaGate(
        gb, 77, 2560, 1440, true, edpe::kDxgiFormatR10G10B10A2Unorm, true, params);
    expectTrue(!r.shouldRun, "loading/menu must stand down");

    // Fail-open on resize mismatch
    r = edpe::evaluateSpecularAaGate(
        gb, 77, 1920, 1080, true, edpe::kDxgiFormatR10G10B10A2Unorm, false, params);
    expectTrue(!r.shouldRun, "resolution mismatch must fail open");
}

} // namespace

int main() {
    testTokuyoshiKaplanyanFormula();
    testSpecularAaResearchGate();
    if (g_failures > 0) {
        std::fprintf(stderr, "specular_aa_pass_test: %d failure(s)\n", g_failures);
        return EXIT_FAILURE;
    }
    std::printf("PASS: specular_aa_pass_test\n");
    return EXIT_SUCCESS;
}
