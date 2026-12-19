#include "shadow_cascade_amortize.h"

#include <cstdio>
#include <limits>

static int g_failures = 0;

#define CHECK(cond)                                                              \
    do {                                                                         \
        if (!(cond)) {                                                           \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            ++g_failures;                                                        \
        }                                                                        \
    } while (0)

namespace {

using namespace edpe::gpu05;

ShadowCascadeAtlasDesc makeValidAtlas(
    uint32_t width = 3072u,
    uint32_t height = 1024u,
    uint32_t dxgiFormat = 39u,
    uintptr_t texPtr = 0x1000u) {
    ShadowCascadeAtlasDesc d{};
    d.width = width;
    d.height = height;
    d.dxgiFormat = dxgiFormat;
    d.sampleCount = 1u;
    d.mipLevels = 1u;
    d.arraySize = 1u;
    d.texPtr = texPtr;
    return d;
}

CameraMotionSample makeCamera(float rotDeg, float moveDist) {
    CameraMotionSample s{};
    s.valid = true;
    s.rotDeg = rotDeg;
    s.moveDist = moveDist;
    return s;
}

// Helper that runs one full-render frame and saves C2 into cache.
void runFullFrameAndSave(
    ShadowCascadeAmortizeController& ctrl,
    const ShadowCascadeAtlasDesc& atlas,
    const CameraMotionSample& cam,
    int c2Draws = 10) {
    ctrl.onCameraSample(cam);
    CHECK(ctrl.onSunShadowClear(atlas, true, true, false) == ClearDecision::None);
    CHECK(!ctrl.shouldSkipDraw(ShadowCascadeBucket::C0));
    CHECK(!ctrl.shouldSkipDraw(ShadowCascadeBucket::C1));
    for (int i = 0; i < c2Draws; ++i) {
        CHECK(!ctrl.shouldSkipDraw(ShadowCascadeBucket::C2));
    }
    if (c2Draws > 0) {
        CHECK(ctrl.onLeaveSunShadow() == SaveDecision::SaveC2ToCache);
        ctrl.confirmSaveSucceeded(atlas);
    } else {
        CHECK(ctrl.onLeaveSunShadow() == SaveDecision::None);
    }
    ctrl.onFrameEnd();
}

} // namespace

int main() {
    using namespace edpe::gpu05;

    // 1. Disabled by default -> always None on clear/leave, never skips C2.
    {
        ShadowCascadeAmortizeController ctrl;
        CHECK(!ctrl.isEnabled());
        const auto atlas = makeValidAtlas();
        for (int f = 0; f < 5; ++f) {
            ctrl.onCameraSample(makeCamera(0.0f, 0.0f));
            CHECK(ctrl.onSunShadowClear(atlas, true, true, false) == ClearDecision::None);
            CHECK(!ctrl.shouldSkipDraw(ShadowCascadeBucket::C0));
            CHECK(!ctrl.shouldSkipDraw(ShadowCascadeBucket::C1));
            CHECK(!ctrl.shouldSkipDraw(ShadowCascadeBucket::C2));
            CHECK(ctrl.onLeaveSunShadow() == SaveDecision::None);
            ctrl.onFrameEnd();
        }
        CHECK(!ctrl.isCacheValid());
        const auto sum = ctrl.takeSummary();
        CHECK(sum.totalFrames == 5u);
        CHECK(sum.skippedFrames == 0u);
        CHECK(sum.fullFrames == 5u);
        CHECK(sum.c2DrawsSkipped == 0u);
        CHECK(sum.c2DrawsRendered == 5u);
        CHECK(sum.saves == 0u);
        CHECK(sum.restores == 0u);
    }

    // 2. Atlas validation: 3072x1024 and 6144x2048 valid; invalid shapes/flags fail-open.
    {
        CHECK(makeValidAtlas(3072u, 1024u, 39u, 0x1000u).isValidHorizontalStrip());
        CHECK(makeValidAtlas(6144u, 2048u, 53u, 0x2000u).isValidHorizontalStrip());

        CHECK(!makeValidAtlas(3072u, 3072u).isValidHorizontalStrip());
        CHECK(!makeValidAtlas(1024u, 1024u).isValidHorizontalStrip());
        CHECK(!makeValidAtlas(0u, 0u).isValidHorizontalStrip());
        CHECK(!makeValidAtlas(3072u, 0u).isValidHorizontalStrip());
        CHECK(!makeValidAtlas(3072u, 1024u, 0u, 0x1000u).isValidHorizontalStrip());
        CHECK(!makeValidAtlas(3072u, 1024u, 39u, 0u).isValidHorizontalStrip());

        auto msaa = makeValidAtlas();
        msaa.sampleCount = 4u;
        CHECK(!msaa.isValidHorizontalStrip());

        auto mips = makeValidAtlas();
        mips.mipLevels = 2u;
        CHECK(!mips.isValidHorizontalStrip());

        auto arr = makeValidAtlas();
        arr.arraySize = 2u;
        CHECK(!arr.isValidHorizontalStrip());

        auto oversized = makeValidAtlas(30720u, 10240u);
        CHECK(!oversized.isValidHorizontalStrip());

        // Controller fails open when given an invalid atlas.
        ShadowCascadeAmortizeController ctrl;
        ctrl.setEnabled(true);
        ctrl.onCameraSample(makeCamera(0.0f, 0.0f));
        CHECK(ctrl.onSunShadowClear(msaa, true, true, false) == ClearDecision::None);
        CHECK(!ctrl.shouldSkipDraw(ShadowCascadeBucket::C2));
        CHECK(ctrl.onLeaveSunShadow() == SaveDecision::None);
        ctrl.onFrameEnd();
    }

    // 3. Full Half_1of2 cycle (slow movement): Full+Save -> Restore+Skip -> Full+Save.
    {
        ShadowCascadeAmortizeController ctrl;
        ctrl.setEnabled(true);
        const auto atlas = makeValidAtlas();
        const auto slowCam = makeCamera(0.10f, 0.01f); // >= 0.04 deg, < 0.35 deg -> Half_1of2

        // Frame 0: full render + save.
        runFullFrameAndSave(ctrl, atlas, slowCam, 4);
        CHECK(ctrl.isCacheValid());

        // Frame 1: restore + skip C2 (C0, C1, Other still pass).
        ctrl.onCameraSample(slowCam);
        CHECK(ctrl.onSunShadowClear(atlas, true, true, false) == ClearDecision::RestoreC2FromCache);
        ctrl.confirmRestoreSucceeded();
        CHECK(ctrl.isSkipActiveThisFrame());
        CHECK(!ctrl.shouldSkipDraw(ShadowCascadeBucket::C0));
        CHECK(!ctrl.shouldSkipDraw(ShadowCascadeBucket::C1));
        CHECK(!ctrl.shouldSkipDraw(ShadowCascadeBucket::Other));
        CHECK(ctrl.shouldSkipDraw(ShadowCascadeBucket::C2));
        CHECK(ctrl.shouldSkipDraw(ShadowCascadeBucket::C2));
        CHECK(ctrl.onLeaveSunShadow() == SaveDecision::None);
        ctrl.onFrameEnd();

        // Frame 2: full render + save again.
        runFullFrameAndSave(ctrl, atlas, slowCam, 4);

        const auto sum = ctrl.takeSummary();
        CHECK(sum.totalFrames == 3u);
        CHECK(sum.fullFrames == 2u);
        CHECK(sum.skippedFrames == 1u);
        CHECK(sum.cadenceHalfFrames == 3u);
        CHECK(sum.c2DrawsRendered == 8u);
        CHECK(sum.c2DrawsSkipped == 2u);
        CHECK(sum.saves == 2u);
        CHECK(sum.restores == 1u);
    }

    // 4. Full Quarter_1of4 cycle (static camera): 1 Full -> 3 Skip -> 1 Full.
    {
        ShadowCascadeAmortizeController ctrl;
        ctrl.setEnabled(true);
        const auto atlas = makeValidAtlas();
        const auto staticCam = makeCamera(0.01f, 0.01f); // < 0.04 deg and < 0.05 dist -> Quarter_1of4

        // Frame 0: full + save.
        runFullFrameAndSave(ctrl, atlas, staticCam, 5);

        // Frames 1, 2, 3: skip.
        for (int f = 1; f <= 3; ++f) {
            ctrl.onCameraSample(staticCam);
            CHECK(ctrl.onSunShadowClear(atlas, true, true, false) == ClearDecision::RestoreC2FromCache);
            ctrl.confirmRestoreSucceeded();
            CHECK(!ctrl.shouldSkipDraw(ShadowCascadeBucket::C0));
            CHECK(!ctrl.shouldSkipDraw(ShadowCascadeBucket::C1));
            CHECK(ctrl.shouldSkipDraw(ShadowCascadeBucket::C2));
            CHECK(ctrl.onLeaveSunShadow() == SaveDecision::None);
            ctrl.onFrameEnd();
        }

        // Frame 4: full + save.
        runFullFrameAndSave(ctrl, atlas, staticCam, 5);

        const auto sum = ctrl.takeSummary();
        CHECK(sum.totalFrames == 5u);
        CHECK(sum.fullFrames == 2u);
        CHECK(sum.skippedFrames == 3u);
        CHECK(sum.cadenceQuarterFrames == 5u);
        CHECK(sum.restores == 3u);
        CHECK(sum.saves == 2u);
    }

    // 5. Adaptive fast motion reaction: rotDeg >= 0.35 or moveDist >= 0.80 -> immediate Full_1of1.
    {
        ShadowCascadeAmortizeController ctrl;
        ctrl.setEnabled(true);
        const auto atlas = makeValidAtlas();

        // Prime cache in static mode.
        runFullFrameAndSave(ctrl, atlas, makeCamera(0.0f, 0.0f), 3);
        CHECK(ctrl.isCacheValid());

        // Fast rotation -> immediate Full_1of1 (no skip).
        ctrl.onCameraSample(makeCamera(0.35f, 0.0f));
        CHECK(ctrl.onSunShadowClear(atlas, true, true, false) == ClearDecision::None);
        CHECK(ctrl.lastTargetCadence() == C2CadenceTier::Full_1of1);
        CHECK(!ctrl.shouldSkipDraw(ShadowCascadeBucket::C2));
        CHECK(ctrl.onLeaveSunShadow() == SaveDecision::SaveC2ToCache);
        ctrl.confirmSaveSucceeded(atlas);
        ctrl.onFrameEnd();

        // Fast translation -> immediate Full_1of1 (no skip).
        ctrl.onCameraSample(makeCamera(0.0f, 0.80f));
        CHECK(ctrl.onSunShadowClear(atlas, true, true, false) == ClearDecision::None);
        CHECK(ctrl.lastTargetCadence() == C2CadenceTier::Full_1of1);
        CHECK(!ctrl.shouldSkipDraw(ShadowCascadeBucket::C2));
        ctrl.onFrameEnd();
    }

    // 6. Cache invalidation on camera anomalies, NaN/Inf, atlas change, stationOpt, !drawHooksArmed, stale camera.
    {
        const auto atlas = makeValidAtlas();
        const auto staticCam = makeCamera(0.0f, 0.0f);

        auto prime = [&](ShadowCascadeAmortizeController& ctrl) {
            ctrl.reset();
            ctrl.setEnabled(true);
            runFullFrameAndSave(ctrl, atlas, staticCam, 3);
            CHECK(ctrl.isCacheValid());
        };

        ShadowCascadeAmortizeController ctrl;

        // sceneCut
        prime(ctrl);
        auto cut = staticCam;
        cut.sceneCut = true;
        ctrl.onCameraSample(cut);
        CHECK(!ctrl.isCacheValid());

        // teleportHold
        prime(ctrl);
        auto tp = staticCam;
        tp.teleportHold = true;
        ctrl.onCameraSample(tp);
        CHECK(!ctrl.isCacheValid());

        // originReanchor
        prime(ctrl);
        auto re = staticCam;
        re.originReanchor = true;
        ctrl.onCameraSample(re);
        CHECK(!ctrl.isCacheValid());

        // cameraFallback
        prime(ctrl);
        auto fb = staticCam;
        fb.cameraFallback = true;
        ctrl.onCameraSample(fb);
        CHECK(!ctrl.isCacheValid());

        // cameraReset
        prime(ctrl);
        auto rst = staticCam;
        rst.cameraReset = true;
        ctrl.onCameraSample(rst);
        CHECK(!ctrl.isCacheValid());

        // NaN / Inf / negative camera deltas
        prime(ctrl);
        ctrl.onCameraSample(makeCamera(std::numeric_limits<float>::quiet_NaN(), 0.0f));
        CHECK(!ctrl.isCacheValid());

        prime(ctrl);
        ctrl.onCameraSample(makeCamera(0.0f, std::numeric_limits<float>::infinity()));
        CHECK(!ctrl.isCacheValid());

        prime(ctrl);
        ctrl.onCameraSample(makeCamera(-0.1f, 0.0f));
        CHECK(!ctrl.isCacheValid());

        // texPtr change
        prime(ctrl);
        const auto otherPtr = makeValidAtlas(3072u, 1024u, 39u, 0x9999u);
        ctrl.onCameraSample(staticCam);
        CHECK(ctrl.onSunShadowClear(otherPtr, true, true, false) == ClearDecision::None);
        CHECK(!ctrl.isCacheValid());

        // dxgiFormat change
        prime(ctrl);
        const auto otherFmt = makeValidAtlas(3072u, 1024u, 53u, 0x1000u);
        ctrl.onCameraSample(staticCam);
        CHECK(ctrl.onSunShadowClear(otherFmt, true, true, false) == ClearDecision::None);
        CHECK(!ctrl.isCacheValid());

        // stationOptSkipping == true
        prime(ctrl);
        ctrl.onCameraSample(staticCam);
        CHECK(ctrl.onSunShadowClear(atlas, true, true, true) == ClearDecision::None);
        CHECK(!ctrl.isCacheValid());

        // !drawHooksArmed
        prime(ctrl);
        ctrl.onCameraSample(staticCam);
        CHECK(ctrl.onSunShadowClear(atlas, true, false, false) == ClearDecision::None);
        CHECK(!ctrl.isCacheValid());

        // staleCameraFrames >= 2
        prime(ctrl);
        // Frame 1 without camera sample: still tolerated (stale becomes 1 at frame end).
        CHECK(ctrl.onSunShadowClear(atlas, true, true, false) == ClearDecision::RestoreC2FromCache);
        ctrl.confirmRestoreSucceeded();
        ctrl.onFrameEnd();
        CHECK(ctrl.isCacheValid());
        // Frame 2 without camera sample: at frame end stale becomes 2 -> invalidates cache.
        CHECK(ctrl.onSunShadowClear(atlas, true, true, false) == ClearDecision::RestoreC2FromCache);
        ctrl.confirmRestoreSucceeded();
        ctrl.onFrameEnd();
        CHECK(!ctrl.isCacheValid());
        // Frame 3 without camera sample: forced Full_1of1.
        CHECK(ctrl.onSunShadowClear(atlas, true, true, false) == ClearDecision::None);
        CHECK(ctrl.lastTargetCadence() == C2CadenceTier::Full_1of1);
        ctrl.onFrameEnd();
    }

    // 7. Missing confirmRestoreSucceeded() or onRestoreFailed() -> never skips C2.
    {
        ShadowCascadeAmortizeController ctrl;
        ctrl.setEnabled(true);
        const auto atlas = makeValidAtlas();
        const auto staticCam = makeCamera(0.0f, 0.0f);

        runFullFrameAndSave(ctrl, atlas, staticCam, 3);

        // Case A: caller never calls confirmRestoreSucceeded().
        ctrl.onCameraSample(staticCam);
        CHECK(ctrl.onSunShadowClear(atlas, true, true, false) == ClearDecision::RestoreC2FromCache);
        CHECK(!ctrl.isSkipActiveThisFrame());
        CHECK(!ctrl.shouldSkipDraw(ShadowCascadeBucket::C2));
        ctrl.onFrameEnd();

        // Case B: caller reports onRestoreFailed().
        runFullFrameAndSave(ctrl, atlas, staticCam, 3);
        ctrl.onCameraSample(staticCam);
        CHECK(ctrl.onSunShadowClear(atlas, true, true, false) == ClearDecision::RestoreC2FromCache);
        ctrl.onRestoreFailed();
        CHECK(!ctrl.isSkipActiveThisFrame());
        CHECK(!ctrl.isCacheValid());
        CHECK(!ctrl.shouldSkipDraw(ShadowCascadeBucket::C2));
        ctrl.onFrameEnd();

        const auto sum = ctrl.takeSummary();
        CHECK(sum.fallbackCount == 1u);
        CHECK(sum.c2DrawsSkipped == 0u);
    }

    // 8. Frame with c2DrawsThisFrame == 0 -> onLeaveSunShadow() returns None, cache remains invalid.
    {
        ShadowCascadeAmortizeController ctrl;
        ctrl.setEnabled(true);
        const auto atlas = makeValidAtlas();
        const auto staticCam = makeCamera(0.0f, 0.0f);

        runFullFrameAndSave(ctrl, atlas, staticCam, 0);
        CHECK(!ctrl.isCacheValid());
        const auto sum = ctrl.takeSummary();
        CHECK(sum.saves == 0u);
    }

    // 9. Live disable setEnabled(false) invalidates cache; re-enable starts with full render.
    {
        ShadowCascadeAmortizeController ctrl;
        ctrl.setEnabled(true);
        const auto atlas = makeValidAtlas();
        const auto staticCam = makeCamera(0.0f, 0.0f);

        runFullFrameAndSave(ctrl, atlas, staticCam, 3);
        CHECK(ctrl.isCacheValid());

        ctrl.setEnabled(false);
        CHECK(!ctrl.isCacheValid());

        ctrl.setEnabled(true);
        ctrl.onCameraSample(staticCam);
        CHECK(ctrl.onSunShadowClear(atlas, true, true, false) == ClearDecision::None);
        CHECK(!ctrl.shouldSkipDraw(ShadowCascadeBucket::C2));
        CHECK(ctrl.onLeaveSunShadow() == SaveDecision::SaveC2ToCache);
        ctrl.confirmSaveSucceeded(atlas);
        ctrl.onFrameEnd();
        CHECK(ctrl.isCacheValid());
    }

    // 10. 300-frame takeSummary() accuracy and window reset.
    {
        ShadowCascadeAmortizeController ctrl;
        ctrl.setEnabled(true);
        const auto atlas = makeValidAtlas();

        // 100 frames fast (1/1), 100 frames slow (1/2), 100 frames static (1/4).
        for (int f = 0; f < 300; ++f) {
            CameraMotionSample cam{};
            if (f < 100) {
                cam = makeCamera(1.0f, 0.0f);
            } else if (f < 200) {
                cam = makeCamera(0.10f, 0.0f);
            } else {
                cam = makeCamera(0.0f, 0.0f);
            }
            ctrl.onCameraSample(cam);
            const auto dec = ctrl.onSunShadowClear(atlas, true, true, false);
            if (dec == ClearDecision::RestoreC2FromCache) {
                ctrl.confirmRestoreSucceeded();
            }
            ctrl.shouldSkipDraw(ShadowCascadeBucket::C0);
            ctrl.shouldSkipDraw(ShadowCascadeBucket::C1);
            ctrl.shouldSkipDraw(ShadowCascadeBucket::C2);
            if (ctrl.onLeaveSunShadow() == SaveDecision::SaveC2ToCache) {
                ctrl.confirmSaveSucceeded(atlas);
            }
            ctrl.onFrameEnd();
        }

        CHECK(ctrl.windowFrameCount() == 300u);
        const auto s = ctrl.takeSummary();
        CHECK(s.totalFrames == 300u);
        CHECK(s.skippedFrames + s.fullFrames == 300u);
        CHECK(s.cadenceFullFrames == 100u);
        CHECK(s.cadenceHalfFrames == 100u);
        CHECK(s.cadenceQuarterFrames == 100u);
        CHECK(s.c2DrawsSkipped == s.skippedFrames);
        CHECK(s.c2DrawsRendered == s.fullFrames);
        CHECK(s.restores == s.skippedFrames);
        CHECK(s.saves == s.fullFrames);
        CHECK(s.skippedFrames > 100u); // ~50 from Half + ~75 from Quarter = ~125

        // Window must be cleared after takeSummary().
        CHECK(ctrl.windowFrameCount() == 0u);
        const auto empty = ctrl.takeSummary();
        CHECK(empty.totalFrames == 0u);
        CHECK(empty.skippedFrames == 0u);
        CHECK(empty.fullFrames == 0u);
        CHECK(empty.c2DrawsSkipped == 0u);
        CHECK(empty.c2DrawsRendered == 0u);
    }

    if (g_failures != 0) {
        std::fprintf(stderr, "shadow_cascade_amortize_test: %d failure(s)\n", g_failures);
        return 1;
    }
    std::printf("shadow_cascade_amortize_test: PASS\n");
    return 0;
}
