#include "gbuffer_inputs.h"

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

void testGBufferFrameInputsValidation() {
    auto* dummyNormals = reinterpret_cast<ID3D11ShaderResourceView*>(0x1001);
    auto* dummyMaterial = reinterpret_cast<ID3D11ShaderResourceView*>(0x1002);
    auto* dummyDepth = reinterpret_cast<ID3D11ShaderResourceView*>(0x1003);

    edpe::GBufferFrameInputs g{};
    expectTrue(!g.isValid(), "default GBufferFrameInputs must be invalid");

    g.validForCurrentFrame = true;
    g.width = 1920;
    g.height = 1080;
    g.renderWidth = 1920;
    g.renderHeight = 1080;
    g.frameIndex = 42;
    expectTrue(!g.isValid(), "missing core resources must be invalid");

    g.packedNormalsSrv = dummyNormals;
    g.materialSrv = dummyMaterial;
    g.depthSrv = dummyDepth;
    expectTrue(g.isValid(), "populated GBufferFrameInputs must be valid");
    expectTrue(g.isValidForFrame(42, 1920, 1080), "matching frame & resolution must be valid");
    expectTrue(!g.isValidForFrame(41, 1920, 1080), "stale frameIndex must be rejected");
    expectTrue(!g.isValidForFrame(42, 2560, 1440), "mismatched render resolution must be rejected");

    g.width = 0;
    expectTrue(!g.isValid(), "zero width must be rejected");
    g.width = 1920;
    g.renderWidth = 2560;
    expectTrue(!g.isValid(), "width != renderWidth must be rejected");
}

void testGBufferTrackerStateLifecycle() {
    edpe::GBufferTrackerState tracker;
    expectTrue(!tracker.isCurrentFor(1, 2560, 1440), "unlatched tracker must not be current");

    const bool ok = tracker.recordLatch(
        10, 2560, 1440,
        edpe::kDxgiFormatR10G10B10A2Unorm,
        edpe::kDxgiFormatR8G8B8A8Unorm,
        edpe::kDxgiFormatR8G8B8A8Unorm,
        edpe::kDxgiFormatR11G11B10Float,
        true);
    expectTrue(ok, "valid 4-MRT latch must succeed");
    expectTrue(tracker.isCurrentFor(10, 2560, 1440), "latched frame must be current");
    expectTrue(!tracker.isCurrentFor(11, 2560, 1440), "different frame must not be current");
    expectTrue(!tracker.isCurrentFor(10, 1920, 1080), "different resolution must not be current");

    auto diag = tracker.diagnostics();
    expectTrue(diag.hasValidLatch && diag.rtv2SupportsUav && diag.latchCount == 1,
               "diagnostics should reflect valid latch");

    tracker.onResize();
    expectTrue(!tracker.isCurrentFor(10, 2560, 1440), "onResize must clear latch");
    expectTrue(tracker.diagnostics().resetCount == 1, "onResize must increment resetCount");

    // Bad format must fail open and reset
    const bool badFmt = tracker.recordLatch(
        12, 2560, 1440,
        edpe::kDxgiFormatR8G8B8A8Unorm, // wrong RTV0 format
        edpe::kDxgiFormatR8G8B8A8Unorm,
        edpe::kDxgiFormatR8G8B8A8Unorm,
        edpe::kDxgiFormatR11G11B10Float,
        false);
    expectTrue(!badFmt, "wrong RTV0 format must be rejected");
    expectTrue(!tracker.isCurrentFor(12), "failed latch must remain invalid");

    // Re-latch then loading/menu stand-down
    expectTrue(tracker.recordLatch(
        15, 1920, 1080,
        edpe::kDxgiFormatR10G10B10A2Unorm,
        edpe::kDxgiFormatR8G8B8A8Unorm,
        edpe::kDxgiFormatR8G8B8A8Unorm,
        edpe::kDxgiFormatR11G11B10Float,
        false), "re-latch after resize must succeed");
    tracker.onLoadingOrMenu();
    expectTrue(!tracker.isCurrentFor(15, 1920, 1080), "onLoadingOrMenu must clear latch");
}

void testNormalAndMaterialDecoding() {
    // Biased RGB unit +Z: (0.5, 0.5, 1.0) -> (0, 0, 1), rawLength = 1.0
    const auto nZ = edpe::decodeNormalRtv1(0.5f, 0.5f, 1.0f, 1.0f, edpe::GBufferNormalEncoding::BiasedRgb);
    expectTrue(nZ.valid, "BiasedRgb +Z must be valid");
    expectNear(nZ.x, 0.0f, 1e-5f, "BiasedRgb +Z x");
    expectNear(nZ.y, 0.0f, 1e-5f, "BiasedRgb +Z y");
    expectNear(nZ.z, 1.0f, 1e-5f, "BiasedRgb +Z z");
    expectTrue(edpe::isNormalLengthInSpec(nZ.rawLength), "BiasedRgb +Z rawLength in [0.99, 1.01]");

    // Zero vector (0.5, 0.5, 0.5) -> safe fallback, invalid, no NaN/Inf
    const auto nZero = edpe::decodeNormalRtv1(0.5f, 0.5f, 0.5f, 1.0f, edpe::GBufferNormalEncoding::BiasedRgb);
    expectTrue(!nZero.valid, "zero vector must be flagged invalid");
    expectTrue(std::isfinite(nZero.x) && std::isfinite(nZero.y) && std::isfinite(nZero.z),
               "zero vector must not produce NaN/Inf");
    expectTrue(!edpe::isNormalLengthInSpec(nZero.rawLength), "zero length must be out of spec");

    // NaN / Inf inputs must not produce NaN/Inf
    const float nanVal = std::numeric_limits<float>::quiet_NaN();
    const float infVal = std::numeric_limits<float>::infinity();
    const auto nNan = edpe::decodeNormalRtv1(nanVal, 0.5f, 1.0f, 1.0f, edpe::GBufferNormalEncoding::BiasedRgb);
    expectTrue(!nNan.valid && std::isfinite(nNan.x) && std::isfinite(nNan.z), "NaN normal must fail safely");
    const auto nInf = edpe::decodeNormalRtv1(infVal, 0.5f, 1.0f, 1.0f, edpe::GBufferNormalEncoding::OctahedralRg);
    expectTrue(!nInf.valid && std::isfinite(nInf.z), "Inf normal must fail safely");

    // Octahedral (0.5, 0.5) -> (0, 0, 1)
    const auto nOct = edpe::decodeNormalRtv1(0.5f, 0.5f, 0.0f, 1.0f, edpe::GBufferNormalEncoding::OctahedralRg);
    expectTrue(nOct.valid, "Octahedral center must be valid");
    expectNear(nOct.z, 1.0f, 1e-5f, "Octahedral center z");
    expectTrue(edpe::isNormalLengthInSpec(nOct.rawLength), "Octahedral center rawLength in spec");

    // Stereographic (0.5, 0.5) -> (0, 0, 1)
    const auto nStereo = edpe::decodeNormalRtv1(0.5f, 0.5f, 0.0f, 1.0f, edpe::GBufferNormalEncoding::StereographicRg);
    expectTrue(nStereo.valid, "Stereographic center must be valid");
    expectNear(nStereo.z, 1.0f, 1e-5f, "Stereographic center z");
    expectTrue(edpe::isNormalLengthInSpec(nStereo.rawLength), "Stereographic center rawLength in spec");

    // Material decoding (perceptual vs linear roughness + boundary 0.0 / 1.0 / NaN)
    edpe::GBufferMaterialEncoding enc{};
    enc.roughnessChannel = 0;
    enc.metallicChannel = 1;
    enc.aoChannel = 2;
    enc.roughnessIsPerceptual = true;
    const auto mPercept = edpe::decodeMaterialRtv2(0.5f, 0.8f, 0.9f, 1.0f, enc);
    expectNear(mPercept.perceptualRoughness, 0.5f, 1e-5f, "perceptual roughness");
    expectNear(mPercept.linearRoughness, 0.25f, 1e-5f, "linear roughness = r^2");
    expectNear(mPercept.metallic, 0.8f, 1e-5f, "metallic");
    expectNear(mPercept.ao, 0.9f, 1e-5f, "ao");

    enc.roughnessIsPerceptual = false;
    const auto mLin = edpe::decodeMaterialRtv2(0.25f, 0.0f, 1.0f, 1.0f, enc);
    expectNear(mLin.linearRoughness, 0.25f, 1e-5f, "direct linear roughness");
    expectNear(mLin.perceptualRoughness, 0.5f, 1e-5f, "perceptual = sqrt(alpha)");

    const auto mBoundary = edpe::decodeMaterialRtv2(nanVal, 1.5f, -0.2f, 1.0f, enc);
    expectNear(mBoundary.linearRoughness, 0.0f, 1e-5f, "NaN roughness clamped to 0");
    expectNear(mBoundary.metallic, 1.0f, 1e-5f, "metallic clamped to 1");
    expectNear(mBoundary.ao, 0.0f, 1e-5f, "ao clamped to 0");
}

} // namespace

int main() {
    testGBufferFrameInputsValidation();
    testGBufferTrackerStateLifecycle();
    testNormalAndMaterialDecoding();
    if (g_failures > 0) {
        std::fprintf(stderr, "gbuffer_inputs_test: %d failure(s)\n", g_failures);
        return EXIT_FAILURE;
    }
    std::printf("PASS: gbuffer_inputs_test\n");
    return EXIT_SUCCESS;
}
