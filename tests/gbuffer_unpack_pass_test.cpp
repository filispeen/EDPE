#include "gbuffer_unpack_logic.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <limits>

using namespace edpe;

namespace {

int g_failures = 0;

void check(bool cond, const char* msg) {
    if (!cond) {
        std::fprintf(stderr, "FAIL: %s\n", msg);
        ++g_failures;
    }
}

bool approx(float a, float b, float eps = 1e-3f) {
    return std::fabs(a - b) <= eps;
}

void testHangarPixelsUnpackAccuracy() {
    // Real DXBC-verified Cobra 4.5.x hangar RTV0 samples:
    //   (0.554, 0.542, 0.413), (0.445, 0.502, 0.789), (0.317, 0.719, 0.437)
    struct Sample {
        float r, g, b;
    };
    const Sample samples[3] = {
        {0.554f, 0.542f, 0.413f},
        {0.445f, 0.502f, 0.789f},
        {0.317f, 0.719f, 0.437f},
    };

    GBufferUnpackParams params{};
    params.enabled = true;
    params.transformNormalsToWorld = false;

    for (const auto& s : samples) {
        const auto px = unpackGBufferPixel(
            s.r, s.g, s.b, 1.0f,
            0.35f, 0.40f, 0.45f,
            0.039f, 0.039f, 0.039f, 0.92f,
            0.25f,
            GBufferNormalEncoding::LambertAzimuthalGb,
            params);

        check(!px.isSky, "hangar sample with valid reversed-Z depth must not be sky");
        check(isNormalLengthInSpec(px.rawNormalLength),
              "hangar sample Lambert Azimuthal raw |N| must be in [0.99, 1.01]");
        const float len = std::sqrt(px.normalX * px.normalX +
                                    px.normalY * px.normalY +
                                    px.normalZ * px.normalZ);
        check(len >= 0.999f && len <= 1.001f, "unpacked unit normal |N| must be in [0.999, 1.001]");
        check(approx(px.perceptualRoughness, s.r, 1e-4f), "perceptual roughness must match RTV0.r");
        check(approx(px.linearRoughness, s.r * s.r, 1e-4f), "linear roughness must equal r^2");
        check(approx(px.albedoR, 0.35f) && approx(px.albedoG, 0.40f) &&
                  approx(px.albedoB, 0.45f) && approx(px.albedoA, 1.0f),
              "albedo must unpack cleanly with geometry mask 1.0");
        check(approx(px.ao, 0.92f), "AO must match RTV2.a");
    }

    // Metallic sample (F0 = 0.573)
    const auto metalPx = unpackGBufferPixel(
        0.20f, 0.50f, 0.50f, 1.0f,
        0.60f, 0.55f, 0.50f,
        0.573f, 0.550f, 0.520f, 0.85f,
        0.5f,
        GBufferNormalEncoding::LambertAzimuthalGb,
        params);
    check(metalPx.metallic > 0.5f && metalPx.metallic < 0.6f,
          "metallic proxy for F0=0.573 should be ~0.555");
    check(approx(metalPx.perceptualRoughness, 0.20f), "metal perceptual roughness should be 0.20");
    check(approx(metalPx.linearRoughness, 0.04f), "metal linear roughness should be 0.04");
}

void testViewToWorldNormalTransform() {
    // 90-degree rotation around Y axis: (x, y, z) -> (z, y, -x)
    GBufferUnpackParams params{};
    params.enabled = true;
    params.transformNormalsToWorld = true;
    params.worldFromView[0] = 0.0f;  params.worldFromView[1] = 0.0f; params.worldFromView[2] = 1.0f;  params.worldFromView[3] = 100.0f;
    params.worldFromView[4] = 0.0f;  params.worldFromView[5] = 1.0f; params.worldFromView[6] = 0.0f;  params.worldFromView[7] = -50.0f;
    params.worldFromView[8] = -1.0f; params.worldFromView[9] = 0.0f; params.worldFromView[10] = 0.0f; params.worldFromView[11] = 25.0f;

    // View normal from hangar sample (0.554, 0.542, 0.413)
    GBufferUnpackParams viewOnly = params;
    viewOnly.transformNormalsToWorld = false;

    const auto pxView = unpackGBufferPixel(
        0.554f, 0.542f, 0.413f, 1.0f,
        0.5f, 0.5f, 0.5f,
        0.04f, 0.04f, 0.04f, 1.0f,
        0.3f,
        GBufferNormalEncoding::LambertAzimuthalGb,
        viewOnly);

    const auto pxWorld = unpackGBufferPixel(
        0.554f, 0.542f, 0.413f, 1.0f,
        0.5f, 0.5f, 0.5f,
        0.04f, 0.04f, 0.04f, 1.0f,
        0.3f,
        GBufferNormalEncoding::LambertAzimuthalGb,
        params);

    const float wLen = std::sqrt(pxWorld.normalX * pxWorld.normalX +
                                 pxWorld.normalY * pxWorld.normalY +
                                 pxWorld.normalZ * pxWorld.normalZ);
    check(wLen >= 0.999f && wLen <= 1.001f, "world-space transformed |N| must be in [0.999, 1.001]");
    check(approx(pxWorld.normalX, pxView.normalZ, 1e-4f) &&
              approx(pxWorld.normalY, pxView.normalY, 1e-4f) &&
              approx(pxWorld.normalZ, -pxView.normalX, 1e-4f),
          "90-deg Y rotation must map (x, y, z) -> (z, y, -x)");

    // Non-orthonormal / NaN matrix must safely fail over without producing NaN.
    GBufferUnpackParams nanParams = params;
    nanParams.worldFromView[0] = std::numeric_limits<float>::quiet_NaN();
    float ox = 0.0f, oy = 0.0f, oz = 0.0f;
    check(!transformViewNormalToWorld(0.0f, 1.0f, 0.0f, nanParams.worldFromView, ox, oy, oz),
          "NaN matrix must be rejected cleanly");
    check(isFiniteFloat(ox) && isFiniteFloat(oy) && isFiniteFloat(oz),
          "fallback normal after NaN matrix must remain finite");
}

void testSkyAndNanInfSafety() {
    GBufferUnpackParams params{};
    params.enabled = true;
    params.transformNormalsToWorld = true;

    const auto sky = unpackGBufferPixel(
        0.2f, 0.3f, 0.4f, 1.0f,
        0.9f, 0.8f, 0.7f,
        0.5f, 0.5f, 0.5f, 0.5f,
        0.0f, // reversed-Z sky clear value
        GBufferNormalEncoding::LambertAzimuthalGb,
        params);

    check(sky.isSky, "depth == 0 must be classified as sky");
    check(approx(sky.normalX, 0.0f) && approx(sky.normalY, 0.0f) && approx(sky.normalZ, 1.0f),
          "sky normal must be safe neutral (0, 0, 1)");
    check(approx(sky.perceptualRoughness, 1.0f) && approx(sky.linearRoughness, 1.0f),
          "sky roughness must be neutral 1.0");
    check(approx(sky.albedoA, 0.0f), "sky albedo alpha mask must be 0.0");

    const float nanV = std::numeric_limits<float>::quiet_NaN();
    const float infV = std::numeric_limits<float>::infinity();
    const auto nanPx = unpackGBufferPixel(
        nanV, infV, -infV, nanV,
        nanV, infV, -infV,
        nanV, infV, -infV, nanV,
        0.4f,
        GBufferNormalEncoding::LambertAzimuthalGb,
        params);
    check(isFiniteFloat(nanPx.normalX) && isFiniteFloat(nanPx.normalY) && isFiniteFloat(nanPx.normalZ),
          "NaN/Inf RTV0 inputs must yield finite normal");
    check(isFiniteFloat(nanPx.perceptualRoughness) && nanPx.perceptualRoughness >= 0.05f &&
              nanPx.perceptualRoughness <= 1.0f,
          "NaN/Inf roughness must clamp to [0.05, 1.0]");
    check(isFiniteFloat(nanPx.albedoR) && isFiniteFloat(nanPx.albedoG) && isFiniteFloat(nanPx.albedoB),
          "NaN/Inf albedo must sanitize to finite values");
    check(isFiniteFloat(nanPx.metallic) && isFiniteFloat(nanPx.ao),
          "NaN/Inf material channels must sanitize to finite values");
}

void testGateAndResizeInvalidation() {
    GBufferFrameInputs gb{};
    gb.packedNormalsTex = reinterpret_cast<ID3D11Texture2D*>(0x1000);
    gb.materialTex = reinterpret_cast<ID3D11Texture2D*>(0x2000);
    gb.depthTex = reinterpret_cast<ID3D11Texture2D*>(0x3000);
    gb.width = 1920;
    gb.height = 1080;
    gb.frameIndex = 42;
    gb.validForCurrentFrame = true;

    GBufferUnpackParams params{};
    params.enabled = false;
    check(!evaluateGBufferUnpackGate(gb, 42, 1920, 1080, params, true).shouldRun,
          "gate must reject when NR/unpack is disabled");

    params.enabled = true;
    check(evaluateGBufferUnpackGate(gb, 42, 1920, 1080, params, true).shouldRun,
          "gate must allow valid frame when enabled and outputs ready");

    check(!evaluateGBufferUnpackGate(gb, 42, 1920, 1080, params, false).shouldRun,
          "gate must reject when outputs are not ready");

    // Stale frame
    check(!evaluateGBufferUnpackGate(gb, 43, 1920, 1080, params, true).shouldRun,
          "gate must reject stale GBuffer frame");

    // Resize mismatch
    check(!evaluateGBufferUnpackGate(gb, 42, 2560, 1440, params, true).shouldRun,
          "gate must reject after resolution change / resize");

    // Tracker state resize invalidation
    GBufferTrackerState tracker;
    check(tracker.recordLatch(42, 1920, 1080,
                              kDxgiFormatR10G10B10A2Unorm,
                              kDxgiFormatR8G8B8A8Unorm,
                              kDxgiFormatR8G8B8A8Unorm,
                              kDxgiFormatR11G11B10Float,
                              true, true),
          "tracker should latch valid 4-MRT frame");
    tracker.onResize();
    check(!tracker.isCurrentFor(42, 1920, 1080),
          "tracker must invalidate latch on resize");
}

} // namespace

int main() {
    testHangarPixelsUnpackAccuracy();
    testViewToWorldNormalTransform();
    testSkyAndNanInfSafety();
    testGateAndResizeInvalidation();

    if (g_failures > 0) {
        std::fprintf(stderr, "gbuffer_unpack_pass_test: %d failure(s)\n", g_failures);
        return EXIT_FAILURE;
    }
    std::printf("PASS: gbuffer_unpack_pass_test\n");
    return EXIT_SUCCESS;
}
