#include "gbuffer_reactive_logic.h"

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

void testReactiveMathAndThresholds() {
    edpe::GBufferReactiveParams params{};
    params.enabled = true;
    params.strength = 0.80f;
    params.maxContribution = 0.75f;
    params.roughnessThreshold = 0.45f;
    params.normalGradientThreshold = 0.12f;

    // 0. Metallic proxy from DXBC-verified RTV2.rgb Specular F0
    expectNear(edpe::metallicProxyFromSpecularF0(0.039f, 0.039f, 0.039f), 0.0f, 1e-5f,
               "dielectric F0=0.039 must map to metallic proxy 0.0");
    const float metalProxy = edpe::metallicProxyFromSpecularF0(0.573f, 0.573f, 0.573f);
    expectTrue(metalProxy > 0.55f && metalProxy < 0.56f,
               "hangar metal F0=0.573 must map to ~0.555 metallic proxy");

    // 1. Matte diffuse surface (roughness=0.85, metallic=0.0, high gradient) -> ~0 boost
    const float matte = edpe::computeGBufferReactiveValue(0.0f, 0.85f, 0.0f, 0.9f, 0.5f, params);
    expectNear(matte, 0.0f, 1e-5f, "matte diffuse surface should produce ~0 reactivity");

    // 2. Glossy metallic surface with strong normal gradient -> elevated reactivity, capped at maxContribution
    const float glossyEdge = edpe::computeGBufferReactiveValue(0.0f, 0.10f, 1.0f, 0.85f, 0.5f, params);
    expectTrue(glossyEdge > 0.45f && glossyEdge <= params.maxContribution + 1e-5f,
               "glossy metallic edge must boost reactivity within maxContribution cap");

    // 3. Existing reactive mask (e.g. HoloMotionMask=0.90) is preserved via max()
    const float preserved = edpe::computeGBufferReactiveValue(0.90f, 0.10f, 1.0f, 0.85f, 0.5f, params);
    expectNear(preserved, 0.90f, 1e-5f, "existing reactive mask must be preserved via max()");

    // 4. Sky pixel (reversed-Z depth == 0) must not get G-Buffer boost
    const float sky = edpe::computeGBufferReactiveValue(0.15f, 0.05f, 1.0f, 1.0f, 0.0f, params);
    expectNear(sky, 0.15f, 1e-5f, "sky depth==0 must preserve base reactive without boost");

    // 5. Disabled config -> exact pass-through
    edpe::GBufferReactiveParams disabled = params;
    disabled.enabled = false;
    const float offVal = edpe::computeGBufferReactiveValue(0.25f, 0.05f, 1.0f, 1.0f, 0.5f, disabled);
    expectNear(offVal, 0.25f, 1e-5f, "disabled config must pass through existing reactive");

    // 6. NaN / Inf resilience
    const float nanVal = std::numeric_limits<float>::quiet_NaN();
    const float infVal = std::numeric_limits<float>::infinity();
    const float safeNan = edpe::computeGBufferReactiveValue(nanVal, nanVal, infVal, nanVal, 0.5f, params);
    expectTrue(std::isfinite(safeNan) && safeNan >= 0.0f && safeNan <= 1.0f,
               "NaN/Inf inputs must yield finite [0,1] output");
}

void testDispatchGate() {
    auto* dummyNormals = reinterpret_cast<ID3D11ShaderResourceView*>(0x2001);
    auto* dummyMaterial = reinterpret_cast<ID3D11ShaderResourceView*>(0x2002);
    auto* dummyDepth = reinterpret_cast<ID3D11ShaderResourceView*>(0x2003);

    edpe::GBufferFrameInputs gb{};
    gb.packedNormalsSrv = dummyNormals;
    gb.materialSrv = dummyMaterial;
    gb.depthSrv = dummyDepth;
    gb.width = 1920;
    gb.height = 1080;
    gb.renderWidth = 1920;
    gb.renderHeight = 1080;
    gb.frameIndex = 100;
    gb.validForCurrentFrame = true;

    edpe::GBufferReactiveParams params{};
    params.enabled = true;
    params.strength = 0.65f;

    // Happy path
    auto r = edpe::evaluateGBufferReactiveGate(gb, 100, 1920, 1080, params, true);
    expectTrue(r.shouldRun, "valid GBuffer + enabled + UAV must dispatch");

    // Disabled by config
    params.enabled = false;
    r = edpe::evaluateGBufferReactiveGate(gb, 100, 1920, 1080, params, true);
    expectTrue(!r.shouldRun, "disabled config must skip dispatch");
    params.enabled = true;

    // Missing output UAV
    r = edpe::evaluateGBufferReactiveGate(gb, 100, 1920, 1080, params, false);
    expectTrue(!r.shouldRun, "missing output UAV must skip dispatch");

    // Resize mismatch
    r = edpe::evaluateGBufferReactiveGate(gb, 100, 2560, 1440, params, true);
    expectTrue(!r.shouldRun, "resolution mismatch after resize must skip dispatch");

    // Stale frame / invalid GBuffer
    r = edpe::evaluateGBufferReactiveGate(gb, 101, 1920, 1080, params, true);
    expectTrue(!r.shouldRun, "stale frame must skip dispatch");

    gb.validForCurrentFrame = false;
    r = edpe::evaluateGBufferReactiveGate(gb, 100, 1920, 1080, params, true);
    expectTrue(!r.shouldRun, "invalid GBuffer must skip dispatch");
}

} // namespace

int main() {
    testReactiveMathAndThresholds();
    testDispatchGate();
    if (g_failures > 0) {
        std::fprintf(stderr, "gbuffer_reactive_pass_test: %d failure(s)\n", g_failures);
        return EXIT_FAILURE;
    }
    std::printf("PASS: gbuffer_reactive_pass_test\n");
    return EXIT_SUCCESS;
}
