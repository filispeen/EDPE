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
    expectTrue(g.encoding.normalEncoding == edpe::GBufferNormalEncoding::LambertAzimuthalGb,
               "default normal encoding must be DXBC-verified LambertAzimuthalGb");
    expectTrue(g.encoding.dxbcVerified, "default GBufferEncodingProfile must be dxbcVerified=true");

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
        true, true);
    expectTrue(ok, "valid 4-MRT latch must succeed");
    expectTrue(tracker.isCurrentFor(10, 2560, 1440), "latched frame must be current");
    expectTrue(!tracker.isCurrentFor(11, 2560, 1440), "different frame must not be current");
    expectTrue(!tracker.isCurrentFor(10, 1920, 1080), "different resolution must not be current");

    auto diag = tracker.diagnostics();
    expectTrue(diag.hasValidLatch && diag.rtv0SupportsUav && diag.rtv2SupportsUav && diag.latchCount == 1,
               "diagnostics should reflect valid latch with RTV0 & RTV2 UAV flags");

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
        false, false);
    expectTrue(!badFmt, "wrong RTV0 format must be rejected");
    expectTrue(!tracker.isCurrentFor(12), "failed latch must remain invalid");

    // Re-latch then loading/menu stand-down
    expectTrue(tracker.recordLatch(
        15, 1920, 1080,
        edpe::kDxgiFormatR10G10B10A2Unorm,
        edpe::kDxgiFormatR8G8B8A8Unorm,
        edpe::kDxgiFormatR8G8B8A8Unorm,
        edpe::kDxgiFormatR11G11B10Float,
        false, true), "re-latch after resize must succeed");
    tracker.onLoadingOrMenu();
    expectTrue(!tracker.isCurrentFor(15, 1920, 1080), "onLoadingOrMenu must clear latch");
}

void testNormalAndMaterialDecoding() {
    // 1. DXBC-verified Lambert Azimuthal GB on real captured Elite 4.5.x Hangar pixels:
    //    Wall pixel (480, 180): RTV0 = (0.554, 0.542, 0.413, 0.0)
    //    Floor pixel (480, 360): RTV0 = (0.445, 0.502, 0.789, 0.0)
    //    Metallic pixel (960, 180): RTV0 = (0.317, 0.719, 0.437, 0.0)
    const auto nWall = edpe::decodeNormalRtv0(
        0.554f, 0.542f, 0.413f, 0.0f, edpe::GBufferNormalEncoding::LambertAzimuthalGb);
    expectTrue(nWall.valid, "LambertAzimuthalGb hangar wall must be valid");
    expectTrue(edpe::isNormalLengthInSpec(nWall.rawLength),
               "LambertAzimuthalGb hangar wall |N| must be in [0.99, 1.01]");

    const auto nFloor = edpe::decodeNormalRtv0(
        0.445f, 0.502f, 0.789f, 0.0f, edpe::GBufferNormalEncoding::LambertAzimuthalGb);
    expectTrue(nFloor.valid, "LambertAzimuthalGb hangar floor must be valid");
    expectTrue(edpe::isNormalLengthInSpec(nFloor.rawLength),
               "LambertAzimuthalGb hangar floor |N| must be in [0.99, 1.01]");

    const auto nCenter = edpe::decodeNormalRtv0(
        0.5f, 0.5f, 0.5f, 0.0f, edpe::GBufferNormalEncoding::LambertAzimuthalGb);
    expectTrue(nCenter.valid, "LambertAzimuthalGb center (0.5, 0.5) must be valid");
    expectNear(nCenter.x, 0.0f, 1e-5f, "LambertAzimuthalGb center x");
    expectNear(nCenter.y, 0.0f, 1e-5f, "LambertAzimuthalGb center y");
    expectNear(nCenter.z, -1.0f, 1e-5f, "LambertAzimuthalGb center z = -1");
    expectTrue(edpe::isNormalLengthInSpec(nCenter.rawLength), "LambertAzimuthalGb center |N| in spec");

    // Out-of-disk corner (gb = 0, 0 -> f = 8.0 > 4.0) must report |N| > 1.01 (flagged RED in debug view)
    const auto nOutOfDisk = edpe::decodeNormalRtv0(
        0.5f, 0.0f, 0.0f, 0.0f, edpe::GBufferNormalEncoding::LambertAzimuthalGb);
    expectTrue(!edpe::isNormalLengthInSpec(nOutOfDisk.rawLength),
               "LambertAzimuthalGb corner outside disk must report |N| out of spec");

    // 2. Biased RGB unit +Z: (0.5, 0.5, 1.0) -> (0, 0, 1), rawLength = 1.0
    const auto nZ = edpe::decodeNormalRtv0(0.5f, 0.5f, 1.0f, 1.0f, edpe::GBufferNormalEncoding::BiasedRgb);
    expectTrue(nZ.valid, "BiasedRgb +Z must be valid");
    expectNear(nZ.x, 0.0f, 1e-5f, "BiasedRgb +Z x");
    expectNear(nZ.y, 0.0f, 1e-5f, "BiasedRgb +Z y");
    expectNear(nZ.z, 1.0f, 1e-5f, "BiasedRgb +Z z");
    expectTrue(edpe::isNormalLengthInSpec(nZ.rawLength), "BiasedRgb +Z rawLength in [0.99, 1.01]");

    // Zero vector (0.5, 0.5, 0.5) in BiasedRgb -> safe fallback, invalid, no NaN/Inf
    const auto nZero = edpe::decodeNormalRtv0(0.5f, 0.5f, 0.5f, 1.0f, edpe::GBufferNormalEncoding::BiasedRgb);
    expectTrue(!nZero.valid, "zero vector must be flagged invalid");
    expectTrue(std::isfinite(nZero.x) && std::isfinite(nZero.y) && std::isfinite(nZero.z),
               "zero vector must not produce NaN/Inf");
    expectTrue(!edpe::isNormalLengthInSpec(nZero.rawLength), "zero length must be out of spec");

    // NaN / Inf inputs must not produce NaN/Inf
    const float nanVal = std::numeric_limits<float>::quiet_NaN();
    const float infVal = std::numeric_limits<float>::infinity();
    const auto nNan = edpe::decodeNormalRtv0(nanVal, 0.5f, 1.0f, 1.0f, edpe::GBufferNormalEncoding::LambertAzimuthalGb);
    expectTrue(!nNan.valid && std::isfinite(nNan.x) && std::isfinite(nNan.z), "NaN normal must fail safely");
    const auto nInf = edpe::decodeNormalRtv0(infVal, 0.5f, 1.0f, 1.0f, edpe::GBufferNormalEncoding::OctahedralRg);
    expectTrue(!nInf.valid && std::isfinite(nInf.z), "Inf normal must fail safely");

    // Octahedral (0.5, 0.5) -> (0, 0, 1)
    const auto nOct = edpe::decodeNormalRtv0(0.5f, 0.5f, 0.0f, 1.0f, edpe::GBufferNormalEncoding::OctahedralRg);
    expectTrue(nOct.valid, "Octahedral center must be valid");
    expectNear(nOct.z, 1.0f, 1e-5f, "Octahedral center z");
    expectTrue(edpe::isNormalLengthInSpec(nOct.rawLength), "Octahedral center rawLength in spec");

    // Stereographic (0.5, 0.5) -> (0, 0, 1)
    const auto nStereo = edpe::decodeNormalRtv0(0.5f, 0.5f, 0.0f, 1.0f, edpe::GBufferNormalEncoding::StereographicRg);
    expectTrue(nStereo.valid, "Stereographic center must be valid");
    expectNear(nStereo.z, 1.0f, 1e-5f, "Stereographic center z");
    expectTrue(edpe::isNormalLengthInSpec(nStereo.rawLength), "Stereographic center rawLength in spec");

    // 3. DXBC-verified Cobra 4.5.x material decoding (RTV0.r roughness + RTV2.rgb F0 + RTV2.a AO)
    //    Dielectric wall: RTV0.r = 0.554, RTV2 = (0.039, 0.039, 0.039, 1.0)
    const auto mDiel = edpe::decodeMaterialCobra(0.554f, 0.039f, 0.039f, 0.039f, 1.0f);
    expectNear(mDiel.perceptualRoughness, 0.554f, 1e-5f, "dielectric perceptual roughness");
    expectNear(mDiel.linearRoughness, 0.554f * 0.554f, 1e-5f, "dielectric linear roughness alpha=r^2");
    expectNear(mDiel.specularF0, 0.039f, 1e-5f, "dielectric F0");
    expectNear(mDiel.metallic, 0.0f, 1e-5f, "dielectric metallic proxy == 0");
    expectNear(mDiel.ao, 1.0f, 1e-5f, "dielectric AO");

    //    Metallic surface: RTV0.r = 0.317, RTV2 = (0.573, 0.573, 0.573, 0.847)
    const auto mMetal = edpe::decodeMaterialCobra(0.317f, 0.573f, 0.573f, 0.573f, 0.847f);
    expectNear(mMetal.perceptualRoughness, 0.317f, 1e-5f, "metal perceptual roughness");
    expectNear(mMetal.specularF0, 0.573f, 1e-5f, "metal F0");
    expectTrue(mMetal.metallic > 0.5f && mMetal.metallic < 0.6f, "metal F0=0.573 yields elevated metallic proxy");
    expectNear(mMetal.ao, 0.847f, 1e-5f, "metal AO");

    //    Lower roughness clamp at 0.05 (DXBC `max r4.w, r5.x, l(0.05)`) & NaN safety
    const auto mClamp = edpe::decodeMaterialCobra(0.0f, nanVal, 1.5f, -0.2f, nanVal);
    expectNear(mClamp.perceptualRoughness, 0.05f, 1e-5f, "roughness clamped to >= 0.05");
    expectNear(mClamp.specularF0, 1.0f, 1e-5f, "F0 clamped to 1.0");
    expectNear(mClamp.metallic, 1.0f, 1e-5f, "metallic clamped to 1.0");
    expectNear(mClamp.ao, 1.0f, 1e-5f, "NaN AO falls back to 1.0");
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
