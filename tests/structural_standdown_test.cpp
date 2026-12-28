#include "structural_standdown.h"

#include <cstdio>

namespace {

int g_checks = 0;
int g_failures = 0;

#define CHECK(cond)                                                                      \
    do {                                                                                 \
        ++g_checks;                                                                      \
        if (!(cond)) {                                                                   \
            std::fprintf(stderr, "FAIL at line %d: %s\n", __LINE__, #cond);              \
            ++g_failures;                                                                \
        }                                                                                \
    } while (0)

void testTriggerThreshold() {
    edpe::StructuralStandDown sd;
    CHECK(sd.state() == edpe::StructuralStandDown::State::kActive);
    CHECK(!sd.isStoodDown());
    CHECK(sd.shouldAllowInspection(1000u));

    // Start refusal at t=1000ms.
    sd.recordOutcome(true, 1000u);
    CHECK(sd.state() == edpe::StructuralStandDown::State::kActive);
    CHECK(sd.shouldAllowInspection(1000u));

    // 4999ms continuous refusal -> still active.
    sd.recordOutcome(true, 5999u);
    CHECK(sd.state() == edpe::StructuralStandDown::State::kActive);
    CHECK(!sd.isStoodDown());
    CHECK(sd.shouldAllowInspection(5999u));
    CHECK(sd.standDownCount() == 0u);

    // 5000ms continuous refusal -> transition to stand-down.
    sd.recordOutcome(true, 6000u);
    CHECK(sd.state() == edpe::StructuralStandDown::State::kStandDown);
    CHECK(sd.isStoodDown());
    CHECK(sd.standDownCount() == 1u);
    CHECK(!sd.shouldAllowInspection(6000u));
}

void testProbeAndRecovery() {
    edpe::StructuralStandDown sd;
    sd.recordOutcome(true, 1000u);
    sd.recordOutcome(true, 6000u);
    CHECK(sd.isStoodDown());

    // Before 1500ms probe interval -> still blocked.
    CHECK(!sd.shouldAllowInspection(7499u));
    CHECK(sd.isStoodDown());
    CHECK(sd.probeCount() == 0u);

    // At 1500ms -> probe permitted.
    CHECK(sd.shouldAllowInspection(7500u));
    CHECK(sd.isProbing());
    CHECK(sd.probeCount() == 1u);
    CHECK(sd.shouldAllowInspection(7500u));

    // Failed probe -> returns to stand-down for another 1500ms.
    sd.recordOutcome(true, 7516u);
    CHECK(sd.isStoodDown());
    CHECK(!sd.shouldAllowInspection(9015u));

    // Next probe succeeds -> immediate recovery.
    CHECK(sd.shouldAllowInspection(9016u));
    CHECK(sd.isProbing());
    CHECK(sd.probeCount() == 2u);
    sd.recordOutcome(false, 9032u);
    CHECK(sd.state() == edpe::StructuralStandDown::State::kActive);
    CHECK(!sd.isStoodDown());
    CHECK(!sd.isProbing());
    CHECK(sd.recoveryCount() == 1u);
}

void testValidFrameResetsTimer() {
    edpe::StructuralStandDown sd;
    sd.recordOutcome(true, 1000u);
    sd.recordOutcome(true, 5500u);
    CHECK(!sd.isStoodDown());

    // Valid frame resets refusal timer.
    sd.recordOutcome(false, 5516u);
    CHECK(sd.state() == edpe::StructuralStandDown::State::kActive);

    // New refusal streak must last full 5000ms from 5600ms.
    sd.recordOutcome(true, 5600u);
    sd.recordOutcome(true, 10599u);
    CHECK(!sd.isStoodDown());
    sd.recordOutcome(true, 10600u);
    CHECK(sd.isStoodDown());
}

void testNonMonotonicTimestampGuard() {
    edpe::StructuralStandDown sd;
    sd.recordOutcome(true, 10000u);
    // Clock jump backwards must not underflow and trigger stand-down.
    sd.recordOutcome(true, 9000u);
    CHECK(!sd.isStoodDown());
    sd.recordOutcome(true, 13999u);
    CHECK(!sd.isStoodDown());
    sd.recordOutcome(true, 14000u);
    CHECK(sd.isStoodDown());
    // Backward clock while stood down does not trigger probe.
    CHECK(!sd.shouldAllowInspection(100u));
    CHECK(sd.isStoodDown());
}

void testFeatureMaskComputation() {
    // All features disabled -> 0u fast path.
    {
        edpe::DrawFeatureInputs in{};
        CHECK(edpe::computeActiveDrawFeatures(in) == edpe::kDrawFeatNone);
    }

    // Upscaler active -> enables holo, viewmodel, hud/ui, cb0vp (skinned only if clone enabled).
    {
        edpe::DrawFeatureInputs in{};
        in.upscaleActive = true;
        in.jitterActive = true;
        const uint32_t m = edpe::computeActiveDrawFeatures(in);
        CHECK((m & edpe::kDrawFeatLoadingHolo) != 0u);
        CHECK((m & edpe::kDrawFeatViewmodel) != 0u);
        CHECK((m & edpe::kDrawFeatHudUiCapture) != 0u);
        CHECK((m & edpe::kDrawFeatDeferredCb0Vp) != 0u);
        CHECK((m & edpe::kDrawFeatSkinnedMotion) == 0u);
        CHECK((m & edpe::kDrawFeatStationOpt) == 0u);
    }

    // Structural stand-down clears upscaler/CB/scene-inspection bits to 0.
    {
        edpe::DrawFeatureInputs in{};
        in.structuralStandDown = true;
        in.upscaleActive = true;
        in.fgMotionNeeded = true;
        in.skinnedMotionCloneEnabled = true;
        in.hudDrawProbeActive = true;
        in.jitterDebugView = true;
        in.hudDebugView = true;
        in.bloomDither = true;
        in.jitterActive = true;
        const uint32_t m = edpe::computeActiveDrawFeatures(in);
        CHECK(m == edpe::kDrawFeatNone);
    }

    // Stand-down preserves independent station_opt, explicit probes, and loading dancer.
    {
        edpe::DrawFeatureInputs in{};
        in.structuralStandDown = true;
        in.upscaleActive = true;
        in.stationOptActive = true;
        in.drawProbeActive = true;
        in.loadingDancerEnabled = true;
        const uint32_t m = edpe::computeActiveDrawFeatures(in);
        CHECK((m & edpe::kDrawFeatStationOpt) != 0u);
        CHECK((m & edpe::kDrawFeatHudUiCapture) != 0u);
        CHECK((m & edpe::kDrawFeatLoadingHolo) != 0u);
        CHECK((m & edpe::kDrawFeatViewmodel) == 0u);
        CHECK((m & edpe::kDrawFeatSkinnedMotion) == 0u);
        CHECK((m & edpe::kDrawFeatDeferredCb0Vp) == 0u);
        CHECK((m & edpe::kDrawFeatSpaceDust) == 0u);
    }

    // Opt-in space-dust toggle sets kDrawFeatSpaceDust independently of upscaler stand-down.
    {
        edpe::DrawFeatureInputs in{};
        in.structuralStandDown = true;
        in.disableSpaceDust = true;
        const uint32_t m = edpe::computeActiveDrawFeatures(in);
        CHECK((m & edpe::kDrawFeatSpaceDust) != 0u);
        CHECK((m & edpe::kDrawFeatHudUiCapture) == 0u);
    }
}

} // namespace

int main() {
    testTriggerThreshold();
    testProbeAndRecovery();
    testValidFrameResetsTimer();
    testNonMonotonicTimestampGuard();
    testFeatureMaskComputation();
    std::printf("structural_standdown_test: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
