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
        const float out = edpe::filterRoughnessTokuyoshiKaplanyan(
            r, 0.0f, edpe::kJcgt2021Sigma2, edpe::kJcgt2021Kappa);
        expectNear(out, r, 1e-6f, "zero normal gradient must preserve roughness exactly");
    }

    // 2. Monotonicity and bounds [0, 1] across varying derivatives (JCGT 2021 sigma^2 = 1/(2*pi))
    float prev = 0.20f;
    for (float deriv : {0.01f, 0.05f, 0.20f, 0.50f, 2.0f, 100.0f}) {
        const float out = edpe::filterRoughnessTokuyoshiKaplanyan(
            0.20f, deriv, edpe::kJcgt2021Sigma2, edpe::kJcgt2021Kappa);
        expectTrue(out >= prev - 1e-6f, "filtered roughness must be monotonically non-decreasing");
        expectTrue(out >= 0.20f && out <= 1.0f, "filtered roughness must stay in [r, 1]");
        prev = out;
    }

    // 3. A/B test 87f7a0b formula check (sigma^2 = 0.15915494, derivSq = 0.25):
    //    kernelVar = 2 * 0.15915494 * 0.25 = 0.07957747 < kappa (0.18)
    //    r_bar = sqrt(0.2^2 + 0.07957747)
    const float expectedMid = std::sqrt(0.04f + 2.0f * edpe::kJcgt2021Sigma2 * 0.25f);
    const float actualMid = edpe::filterRoughnessTokuyoshiKaplanyan(
        0.20f, 0.25f, edpe::kJcgt2021Sigma2, edpe::kJcgt2021Kappa);
    expectNear(actualMid, expectedMid, 1e-5f,
               "A/B test sigma^2 must match sqrt(r^2 + 2*sigma^2*derivSq)");

    // 4. Kappa upper bound check in r^2 space (87f7a0b A/B test):
    //    r_bar = sqrt(0.2^2 + 0.18)
    const float capped = edpe::filterRoughnessTokuyoshiKaplanyan(
        0.20f, 50.0f, 1.0f, edpe::kJcgt2021Kappa);
    expectNear(capped, std::sqrt(0.04f + 0.18f), 1e-5f,
               "variance must be clamped by kappa in r^2 space");

    // 5. NaN / Inf / negative / out-of-range resilience
    const float nanVal = std::numeric_limits<float>::quiet_NaN();
    const float infVal = std::numeric_limits<float>::infinity();
    const float outNanDeriv = edpe::filterRoughnessTokuyoshiKaplanyan(
        0.30f, nanVal, edpe::kJcgt2021Sigma2, edpe::kJcgt2021Kappa);
    expectNear(outNanDeriv, 0.30f, 1e-6f, "NaN derivative must preserve roughness");
    const float outInfDeriv = edpe::filterRoughnessTokuyoshiKaplanyan(
        0.30f, infVal, edpe::kJcgt2021Sigma2, edpe::kJcgt2021Kappa);
    expectNear(outInfDeriv, 0.30f, 1e-6f, "Inf derivative must preserve roughness");
    const float outNegDeriv = edpe::filterRoughnessTokuyoshiKaplanyan(
        0.30f, -0.5f, edpe::kJcgt2021Sigma2, edpe::kJcgt2021Kappa);
    expectNear(outNegDeriv, 0.30f, 1e-6f, "negative derivative must preserve roughness");
    const float outNanSigma = edpe::filterRoughnessTokuyoshiKaplanyan(
        0.30f, 0.5f, nanVal, edpe::kJcgt2021Kappa);
    expectNear(outNanSigma, 0.30f, 1e-6f, "NaN sigma^2 must preserve roughness");
    const float outNegSigma = edpe::filterRoughnessTokuyoshiKaplanyan(
        0.30f, 0.5f, -0.1f, edpe::kJcgt2021Kappa);
    expectNear(outNegSigma, 0.30f, 1e-6f, "negative sigma^2 must preserve roughness");
    const float outNanKappa = edpe::filterRoughnessTokuyoshiKaplanyan(
        0.20f, 50.0f, 1.0f, nanVal);
    expectNear(outNanKappa, std::sqrt(0.04f + edpe::kJcgt2021Kappa), 1e-5f,
               "NaN kappa must fall back to default kappa");
    const float outNanRough = edpe::filterRoughnessTokuyoshiKaplanyan(
        nanVal, 0.5f, edpe::kJcgt2021Sigma2, edpe::kJcgt2021Kappa);
    expectTrue(std::isfinite(outNanRough) && outNanRough >= 0.0f && outNanRough <= 1.0f,
               "NaN roughness must return finite [0,1]");
    const float outInfRough = edpe::filterRoughnessTokuyoshiKaplanyan(
        infVal, 0.5f, edpe::kJcgt2021Sigma2, edpe::kJcgt2021Kappa);
    expectTrue(std::isfinite(outInfRough) && outInfRough >= 0.0f && outInfRough <= 1.0f,
               "Inf roughness must return finite [0,1]");
    const float outOverRough = edpe::filterRoughnessTokuyoshiKaplanyan(
        1.5f, 0.5f, edpe::kJcgt2021Sigma2, edpe::kJcgt2021Kappa);
    expectNear(outOverRough, 1.0f, 1e-6f, "roughness > 1 must clamp to 1.0");
    const float outUnderRough = edpe::filterRoughnessTokuyoshiKaplanyan(
        -0.5f, 0.0f, edpe::kJcgt2021Sigma2, edpe::kJcgt2021Kappa);
    expectNear(outUnderRough, 0.0f, 1e-6f, "roughness < 0 must clamp to 0.0");

    // 6. (1 - F0) reflectivity scaling checks & high-roughness saturation
    const float f0Zero = edpe::filterRoughnessTokuyoshiKaplanyan(
        0.20f, 0.25f, edpe::kJcgt2021Sigma2, edpe::kJcgt2021Kappa, 0.0f);
    expectNear(f0Zero, actualMid, 1e-6f, "F0=0 must match unscaled r^2 baseline");
    const float f0HalfMid = edpe::filterRoughnessTokuyoshiKaplanyan(
        0.20f, 0.25f, edpe::kJcgt2021Sigma2, edpe::kJcgt2021Kappa, 0.5f);
    expectNear(f0HalfMid, std::sqrt(0.04f + 0.5f * 2.0f * edpe::kJcgt2021Sigma2 * 0.25f), 1e-5f,
               "F0=0.5 must halve intermediate kernelVar");
    const float f0HalfCap = edpe::filterRoughnessTokuyoshiKaplanyan(
        0.20f, 50.0f, 1.0f, edpe::kJcgt2021Kappa, 0.5f);
    expectNear(f0HalfCap, std::sqrt(0.04f + 0.5f * edpe::kJcgt2021Kappa), 1e-5f,
               "F0=0.5 must halve capped kappa variance");
    const float f0Chrome = edpe::filterRoughnessTokuyoshiKaplanyan(
        0.20f, 50.0f, 1.0f, edpe::kJcgt2021Kappa, 0.85f);
    expectNear(f0Chrome, std::sqrt(0.04f + 0.15f * edpe::kJcgt2021Kappa), 1e-5f,
               "F0=0.85 must attenuate variance to 15% of kappa");
    const float f0One = edpe::filterRoughnessTokuyoshiKaplanyan(
        0.20f, 50.0f, 1.0f, edpe::kJcgt2021Kappa, 1.0f);
    expectNear(f0One, 0.20f, 1e-6f, "F0=1.0 must produce exact identity");
    const float f0Nan = edpe::filterRoughnessTokuyoshiKaplanyan(
        0.20f, 50.0f, 1.0f, edpe::kJcgt2021Kappa, nanVal);
    expectNear(f0Nan, capped, 1e-5f, "NaN F0 must fall back to F0=0");
    const float f0PosInf = edpe::filterRoughnessTokuyoshiKaplanyan(
        0.20f, 50.0f, 1.0f, edpe::kJcgt2021Kappa, infVal);
    expectNear(f0PosInf, capped, 1e-5f, "+Inf F0 must fall back to F0=0");
    const float f0NegInf = edpe::filterRoughnessTokuyoshiKaplanyan(
        0.20f, 50.0f, 1.0f, edpe::kJcgt2021Kappa, -infVal);
    expectNear(f0NegInf, capped, 1e-5f, "-Inf F0 must fall back to F0=0");
    const float f0Neg = edpe::filterRoughnessTokuyoshiKaplanyan(
        0.20f, 50.0f, 1.0f, edpe::kJcgt2021Kappa, -0.5f);
    expectNear(f0Neg, capped, 1e-5f, "negative F0 must clamp to F0=0");
    const float f0Over = edpe::filterRoughnessTokuyoshiKaplanyan(
        0.20f, 50.0f, 1.0f, edpe::kJcgt2021Kappa, 1.5f);
    expectNear(f0Over, 0.20f, 1e-6f, "F0 > 1 must clamp to F0=1 (identity)");
    float prevF0Out = 1.0f;
    for (float f0Sample : {0.0f, 0.04f, 0.25f, 0.5f, 0.85f, 1.0f}) {
        const float out = edpe::filterRoughnessTokuyoshiKaplanyan(
            0.20f, 50.0f, 1.0f, edpe::kJcgt2021Kappa, f0Sample);
        expectTrue(out <= prevF0Out + 1e-6f, "filtered roughness must be non-increasing as F0 rises");
        expectTrue(out >= 0.20f && out <= 1.0f, "F0-scaled roughness must stay in [r, 1]");
        prevF0Out = out;
    }
    const float highRoughSat = edpe::filterRoughnessTokuyoshiKaplanyan(
        0.95f, 50.0f, 1.0f, edpe::kJcgt2021Kappa, 0.0f);
    expectNear(highRoughSat, 1.0f, 1e-6f, "r=0.95 with kappa=0.18 in r^2 space must saturate to 1.0");
}

void testSymmetricNormalDerivSq() {
    const float nUp[3] = {0.0f, 0.0f, 1.0f};
    const float nRight[3] = {0.6f, 0.0f, 0.8f};
    const float nLeft[3] = {-0.6f, 0.0f, 0.8f};
    const float nDown[3] = {0.0f, 0.8f, 0.6f};
    const float nTop[3] = {0.0f, -0.8f, 0.6f};

    // 1. Flat surface -> 0
    expectNear(edpe::computeSymmetricNormalDerivSq(
                   nUp, nUp, true, nUp, true, nUp, true, nUp, true),
               0.0f, 1e-6f, "flat surface normal derivative must be 0");

    // 2. Linear ramp (both neighbors valid along X and Y):
    //    |nRight - nUp|^2 = 0.36 + 0.04 = 0.40, |nUp - nLeft|^2 = 0.40 -> duSq = 0.40
    //    |nDown  - nUp|^2 = 0.64 + 0.16 = 0.80, |nUp - nTop|^2  = 0.80 -> dvSq = 0.80
    expectNear(edpe::computeSymmetricNormalDerivSq(
                   nUp, nRight, true, nLeft, true, nDown, true, nTop, true),
               1.20f, 1e-5f, "symmetric ramp derivative must equal |du|^2 + |dv|^2");

    // 3. Right & bottom silhouette edge (okR=false, okD=false): must fall back to left & up
    expectNear(edpe::computeSymmetricNormalDerivSq(
                   nUp, nRight, false, nLeft, true, nDown, false, nTop, true),
               1.20f, 1e-5f, "right/bottom edge must fall back to left/top neighbors");

    // 4. Left & top silhouette edge (okL=false, okU=false): must fall back to right & down
    expectNear(edpe::computeSymmetricNormalDerivSq(
                   nUp, nRight, true, nLeft, false, nDown, true, nTop, false),
               1.20f, 1e-5f, "left/top edge must fall back to right/down neighbors");

    // 5. 1-pixel specular peak/ridge (nL == nR != nC): must NOT cancel out to 0
    const float ridge = edpe::computeSymmetricNormalDerivSq(
        nUp, nRight, true, nRight, true, nUp, true, nUp, true);
    expectNear(ridge, 0.40f, 1e-5f, "1px ridge must yield non-zero derivative");

    // 6. Isolated 1-pixel foreground sliver (no valid neighbors) -> 0 (no background bleed)
    expectNear(edpe::computeSymmetricNormalDerivSq(
                   nUp, nRight, false, nLeft, false, nDown, false, nTop, false),
               0.0f, 1e-6f, "isolated pixel with no valid neighbors must return 0");

    // 7. Extreme opposite normals clamp at 8.0
    const float nPos[3] = {0.0f, 0.0f, 2.0f};
    const float nNeg[3] = {0.0f, 0.0f, -2.0f};
    expectNear(edpe::computeSymmetricNormalDerivSq(
                   nPos, nNeg, true, nNeg, true, nNeg, true, nNeg, true),
               8.0f, 1e-5f, "normal derivative must clamp at 8.0");

    // 8. NaN & nullptr resilience on center and every neighbor
    const float nanVal = std::numeric_limits<float>::quiet_NaN();
    const float nNan[3] = {nanVal, 0.0f, 1.0f};
    expectNear(edpe::computeSymmetricNormalDerivSq(
                   nullptr, nRight, true, nLeft, true, nDown, true, nTop, true),
               0.0f, 1e-6f, "null center normal must return 0");
    expectNear(edpe::computeSymmetricNormalDerivSq(
                   nNan, nRight, true, nLeft, true, nDown, true, nTop, true),
               0.0f, 1e-6f, "NaN center normal must return 0");
    expectNear(edpe::computeSymmetricNormalDerivSq(
                   nUp, nNan, true, nLeft, true, nDown, true, nTop, true),
               1.20f, 1e-5f, "NaN right neighbor must fall back to valid left neighbor");
    expectNear(edpe::computeSymmetricNormalDerivSq(
                   nUp, nRight, true, nNan, true, nDown, true, nTop, true),
               1.20f, 1e-5f, "NaN left neighbor must fall back to valid right neighbor");
    expectNear(edpe::computeSymmetricNormalDerivSq(
                   nUp, nRight, true, nLeft, true, nNan, true, nTop, true),
               1.20f, 1e-5f, "NaN down neighbor must fall back to valid top neighbor");
    expectNear(edpe::computeSymmetricNormalDerivSq(
                   nUp, nRight, true, nLeft, true, nDown, true, nNan, true),
               1.20f, 1e-5f, "NaN top neighbor must fall back to valid down neighbor");
    expectNear(edpe::computeSymmetricNormalDerivSq(
                   nUp, nullptr, true, nLeft, true, nullptr, true, nTop, true),
               1.20f, 1e-5f, "null neighbors must fall back cleanly to valid opposite neighbors");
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

    // Default params must be OFF (opt-in Research Gate) and match JCGT 2021 Listing 5 constants
    edpe::SpecularAaParams params{};
    expectTrue(!params.enabled, "SpecularAaParams must default to enabled=false");
    expectNear(params.varianceScale, 0.15915494f, 1e-6f,
               "SpecularAaParams::varianceScale must default to JCGT 2021 1/(2*pi)");
    expectNear(params.maxKernelVariance, 0.18f, 1e-6f,
               "SpecularAaParams::maxKernelVariance must default to JCGT 2021 kappa=0.18");
    auto r = edpe::evaluateSpecularAaGate(
        gb, 77, 2560, 1440, true, edpe::kDxgiFormatR10G10B10A2Unorm, false, params);
    expectTrue(!r.shouldRun, "default disabled gate must not run");

    // Opt-in enabled happy path on DXBC-verified RTV0 (R10G10B10A2_UNORM)
    params.enabled = true;
    r = edpe::evaluateSpecularAaGate(
        gb, 77, 2560, 1440, true, edpe::kDxgiFormatR10G10B10A2Unorm, false, params);
    expectTrue(r.shouldRun, "enabled gate with valid RTV0 (R10G10B10A2_UNORM) must run");

    // Fail-open on invalid varianceScale / maxKernelVariance
    const float nanVal = std::numeric_limits<float>::quiet_NaN();
    const float infVal = std::numeric_limits<float>::infinity();
    for (float bad : {0.0f, -0.1f, nanVal, infVal}) {
        edpe::SpecularAaParams badSigma = params;
        badSigma.varianceScale = bad;
        expectTrue(!edpe::evaluateSpecularAaGate(
                       gb, 77, 2560, 1440, true, edpe::kDxgiFormatR10G10B10A2Unorm, false, badSigma).shouldRun,
                   "invalid varianceScale must fail open");
        edpe::SpecularAaParams badKappa = params;
        badKappa.maxKernelVariance = bad;
        expectTrue(!edpe::evaluateSpecularAaGate(
                       gb, 77, 2560, 1440, true, edpe::kDxgiFormatR10G10B10A2Unorm, false, badKappa).shouldRun,
                   "invalid maxKernelVariance must fail open");
    }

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

    // Fail-open on stale frame
    r = edpe::evaluateSpecularAaGate(
        gb, 76, 2560, 1440, true, edpe::kDxgiFormatR10G10B10A2Unorm, false, params);
    expectTrue(!r.shouldRun, "stale frame must fail open");

    // Fail-open on missing packedNormalsSrv
    edpe::GBufferFrameInputs noNorm = gb;
    noNorm.packedNormalsSrv = nullptr;
    r = edpe::evaluateSpecularAaGate(
        noNorm, 77, 2560, 1440, true, edpe::kDxgiFormatR10G10B10A2Unorm, false, params);
    expectTrue(!r.shouldRun, "missing packedNormalsSrv must fail open");
}

void testSpecularAaFrameTrigger() {
    edpe::SpecularAaFrameTrigger trig;

    // 1. Disabled config must never arm or fire
    trig.onPrimaryGbufferObserved(10, false);
    expectTrue(!trig.isArmedFor(10), "disabled trigger must not arm");
    expectTrue(!trig.tryConsumeTrigger(10, false, true), "disabled trigger must not fire");

    // 2. Multi-bind G-Buffer sequence (Pass 09 world -> Pass 09 exit -> Pass 10 cockpit
    //    -> Pass 13 decals/SSAO -> Pass 23 lighting -> Pass 24 second lighting dispatch)
    trig.onPrimaryGbufferObserved(10, true); // Pass 09 world bind
    expectTrue(trig.isArmedFor(10), "Pass 09 bind must arm trigger");
    expectTrue(!trig.tryConsumeTrigger(10, true, false), "Pass 09 non-lighting exit must not fire");
    expectTrue(trig.isArmedFor(10), "trigger must remain armed after Pass 09 exit");

    trig.onPrimaryGbufferObserved(10, true); // Pass 10 cockpit bind
    expectTrue(trig.isArmedFor(10), "Pass 10 cockpit bind must keep trigger armed");
    expectTrue(!trig.tryConsumeTrigger(10, true, false), "Pass 13 decals / Pass 15 SSAO must not fire");

    expectTrue(trig.tryConsumeTrigger(10, true, true), "Pass 23 Deferred Lighting must fire once");
    expectTrue(!trig.isArmedFor(10), "trigger must disarm after firing");
    expectTrue(!trig.tryConsumeTrigger(10, true, true), "Pass 24 subsequent lighting must not double-filter");

    // Re-observing the same frame's G-Buffer after dispatch must not re-arm
    trig.onPrimaryGbufferObserved(10, true);
    expectTrue(!trig.isArmedFor(10), "same frame must not re-arm after dispatch");

    // 3. Next frame re-arms cleanly and fires once
    trig.onPrimaryGbufferObserved(11, true);
    expectTrue(trig.isArmedFor(11), "next frame must re-arm");
    expectTrue(trig.tryConsumeTrigger(11, true, true), "next frame must fire once");
    expectTrue(!trig.tryConsumeTrigger(11, true, true), "next frame must not fire twice");

    // 4. Unarmed/mismatched frame consume, non-lighting consume while armed, and disable/re-enable guard
    trig.reset();
    expectTrue(!trig.isArmedFor(11), "reset must clear armed state");
    expectTrue(!trig.tryConsumeTrigger(11, true, true), "unarmed frame must not fire");
    trig.onPrimaryGbufferObserved(11, true);
    expectTrue(trig.isArmedFor(11), "frame after reset must be able to re-arm");
    expectTrue(!trig.tryConsumeTrigger(12, true, true), "mismatched frame index must not fire");
    expectTrue(trig.isArmedFor(11), "mismatched frame consume must keep armed frame intact");
    expectTrue(!trig.tryConsumeTrigger(11, true, false), "non-lighting consume while armed must not fire");
    expectTrue(trig.isArmedFor(11), "non-lighting consume must keep armed frame intact");
    trig.onPrimaryGbufferObserved(11, false);
    expectTrue(!trig.isArmedFor(11), "disabled observation must disarm an already-armed frame");

    // Dispatch on frame 12, then toggle off and back on within the same frame: must not double-dispatch
    trig.onPrimaryGbufferObserved(12, true);
    expectTrue(trig.tryConsumeTrigger(12, true, true), "frame 12 must fire once");
    trig.onPrimaryGbufferObserved(12, false);
    trig.onPrimaryGbufferObserved(12, true);
    expectTrue(!trig.isArmedFor(12), "disable/re-enable on same frame after dispatch must not re-arm");
    expectTrue(!trig.tryConsumeTrigger(12, true, true), "disable/re-enable on same frame must not double-fire");
}

} // namespace

int main() {
    testTokuyoshiKaplanyanFormula();
    testSymmetricNormalDerivSq();
    testSpecularAaResearchGate();
    testSpecularAaFrameTrigger();
    if (g_failures > 0) {
        std::fprintf(stderr, "specular_aa_pass_test: %d failure(s)\n", g_failures);
        return EXIT_FAILURE;
    }
    std::printf("PASS: specular_aa_pass_test\n");
    return EXIT_SUCCESS;
}
