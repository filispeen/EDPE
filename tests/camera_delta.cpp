#include "camera_delta.h"
#include "weapon_motion.h"

#include <cmath>

namespace {
edpe::CameraProjection identity() {
    return {{1, 0, 0, 0,
             0, 1, 0, 0,
             0, 0, 1, 0}, 0.974278629f, 1.73205101f, 0.025f};
}

edpe::CameraProjection yawed(float degrees) {
    auto camera = identity();
    const float a = degrees * 3.14159265f / 180.0f;
    camera.worldFromView[0] = camera.worldFromView[10] = std::cos(a);
    camera.worldFromView[2] = std::sin(a);
    camera.worldFromView[8] = -std::sin(a);
    return camera;
}
} // namespace

int main() {
    // Pure translation: distance only.
    auto moved = identity();
    moved.worldFromView[3] = 3;
    moved.worldFromView[11] = 4;
    auto d = edpe::cameraDelta(identity(), moved);
    if (std::fabs(d.translation - 5) > 1e-6 || d.rotationDeg > 1e-3 || d.projection != 0) return 1;

    // Pure yaw: angle only, either order.
    d = edpe::cameraDelta(identity(), yawed(10));
    if (std::fabs(d.rotationDeg - 10) > 1e-3 || d.translation != 0) return 2;
    d = edpe::cameraDelta(yawed(10), yawed(-5));
    if (std::fabs(d.rotationDeg - 15) > 1e-3) return 3;

    // FOV change shows as projection change.
    auto zoomed = identity();
    zoomed.scaleY = 2.0f;
    if (edpe::cameraDelta(identity(), zoomed).projection < 0.2) return 4;

    edpe::CameraDeltaTracker tracker;
    // First sample: nothing to compare, no flags.
    auto r = tracker.feed(10, true, identity());
    if (r.flags || r.haveDelta || r.logEvent) return 5;
    // Smooth motion below thresholds.
    r = tracker.feed(11, true, yawed(0.5f));
    if (r.flags || !r.haveDelta || r.gap != 1) return 6;
    // Skipped frames and a large turn.
    r = tracker.feed(14, true, yawed(30));
    if (r.flags != (edpe::kCameraDeltaGap | edpe::kCameraDeltaRotation) || r.gap != 3 || !r.logEvent)
        return 7;
    // Parser rejection after valid, then repeated rejection logs once.
    r = tracker.feed(15, false, {});
    if (r.flags != edpe::kCameraDeltaLost) return 8;
    r = tracker.feed(16, false, {});
    if (r.flags) return 9;
    // Regained, compared against the last valid camera (frame 14), with a jump.
    moved = yawed(30);
    moved.worldFromView[7] = 1000;
    r = tracker.feed(17, true, moved);
    if (r.flags != (edpe::kCameraDeltaRegained | edpe::kCameraDeltaGap | edpe::kCameraDeltaTranslation) ||
        r.gap != 3 || std::fabs(r.delta.translation - 1000) > 1e-3)
        return 10;
    const auto& w = tracker.window();
    if (w.samples != 6 || w.invalid != 2 || w.gaps != 2 || w.deltas != 3 || w.events != 3 ||
        w.firstFrame != 10 || w.lastFrame != 17 || std::fabs(w.maxRotationDeg - 29.5) > 1e-3)
        return 11;

    // Rate limit: at most kEventsPerWindow logged events, rest counted.
    tracker.reset();
    unsigned long long frame = 0;
    unsigned logged = 0;
    bool summary = false;
    for (unsigned i = 0; i < edpe::CameraDeltaTracker::kWindow; ++i) {
        r = tracker.feed(frame, true, yawed(i % 2 ? 20.0f : 0.0f));
        frame += 1;
        logged += r.logEvent;
        summary = r.summary;
    }
    if (logged != edpe::CameraDeltaTracker::kEventsPerWindow || !summary ||
        tracker.window().suppressed != edpe::CameraDeltaTracker::kWindow - 1 - logged)
        return 12;
    tracker.nextWindow();
    if (tracker.window().samples) return 13;
    // History survives the window boundary.
    r = tracker.feed(frame, true, yawed(0));
    if (!r.haveDelta || r.gap != 1) return 14;

    // Unit tests for isReflectionOrAuxiliaryCamera:
    // 1. Stationary identical camera is not auxiliary:
    if (edpe::isReflectionOrAuxiliaryCamera(identity(), identity())) return 15;

    // 2. High-speed straight forward flight (e.g. 5 meters along forward axis) is not auxiliary:
    auto forwardFlight = identity();
    forwardFlight.worldFromView[11] = 5.0f;
    if (edpe::isReflectionOrAuxiliaryCamera(forwardFlight, identity())) return 16;

    // 3. Stereo auxiliary eye / IPD probe (0.1364m lateral jump with identical rotation) MUST be identified as auxiliary:
    auto stereoProbe = identity();
    stereoProbe.worldFromView[3] = 0.1364f;
    if (!edpe::isReflectionOrAuxiliaryCamera(stereoProbe, identity())) return 17;

    // 4. Single eye probe (0.0682m lateral jump with identical rotation) MUST be identified as auxiliary:
    auto singleEyeProbe = identity();
    singleEyeProbe.worldFromView[3] = 0.0682f;
    if (!edpe::isReflectionOrAuxiliaryCamera(singleEyeProbe, identity())) return 18;

    // 5. Large sideways flight (> 0.40m, e.g. 1.0m) is not an IPD probe:
    auto largeSideways = identity();
    largeSideways.worldFromView[3] = 1.0f;
    if (edpe::isReflectionOrAuxiliaryCamera(largeSideways, identity())) return 19;

    // 6. Planar reflection camera (det < 0.5) MUST be identified as auxiliary:
    auto planarReflection = identity();
    planarReflection.worldFromView[0] = -1.0f;
    if (!edpe::isReflectionOrAuxiliaryCamera(planarReflection, identity())) return 20;

    // 7. FOV mismatch MUST be identified as auxiliary:
    if (!edpe::isReflectionOrAuxiliaryCamera(zoomed, identity())) return 21;

    // 8. Sudden orientation jump (> 45 deg) MUST be identified as auxiliary:
    if (!edpe::isReflectionOrAuxiliaryCamera(yawed(50), identity())) return 22;

    // 9. Lateral thruster strafe (Q/E) at 10 m/s with velocity history MUST NOT be identified as auxiliary:
    const edpe::Vec3 strafeVelocity{0.1667f, 0.0f, 0.0f}; // ~10 m/s at 60 FPS
    auto strafing = identity();
    strafing.worldFromView[3] = 0.1667f;
    if (edpe::isReflectionOrAuxiliaryCamera(strafing, identity(), strafeVelocity)) return 23;
    if (edpe::isStereoEyeOrIpdProbe(strafing, identity(), strafeVelocity)) return 24;

    // 10. Stereo auxiliary probe arriving during 10 m/s strafe MUST be identified as auxiliary probe:
    auto strafeWithProbe = identity();
    strafeWithProbe.worldFromView[3] = 0.1667f + 0.0682f;
    if (!edpe::isStereoEyeOrIpdProbe(strafeWithProbe, identity(), strafeVelocity)) return 25;
    if (!edpe::isReflectionOrAuxiliaryCamera(strafeWithProbe, identity(), strafeVelocity)) return 26;

    // 11. Supercruise high-speed forward flight at 50,000 m/s MUST NOT be identified as auxiliary:
    const edpe::Vec3 scVelocity{0.0f, 0.0f, 833.33f};
    auto scFlight = identity();
    scFlight.worldFromView[11] = 833.33f;
    if (edpe::isReflectionOrAuxiliaryCamera(scFlight, identity(), scVelocity)) return 27;
    if (edpe::isStereoEyeOrIpdProbe(scFlight, identity(), scVelocity)) return 28;

    // 12. Supercruise flight with 68.2 mm stereo probe jump MUST be identified as auxiliary probe:
    auto scWithProbe = identity();
    scWithProbe.worldFromView[3] = 0.0682f;
    scWithProbe.worldFromView[11] = 833.33f;
    if (!edpe::isStereoEyeOrIpdProbe(scWithProbe, identity(), scVelocity)) return 29;
    if (!edpe::isReflectionOrAuxiliaryCamera(scWithProbe, identity(), scVelocity)) return 30;

    // 13. Variable framerate (dtRatio = 2.0, e.g. 120 FPS -> 60 FPS) strafe test:
    const edpe::Vec3 halfVelocity{0.0833f, 0.0f, 0.0f};
    auto dtCand = identity();
    dtCand.worldFromView[3] = 0.0833f * 2.0f;
    if (edpe::isReflectionOrAuxiliaryCamera(dtCand, identity(), halfVelocity, 2.0f)) return 31;

    // 14. 4x IPD probe (0.2728m lateral jump) MUST be identified as auxiliary probe:
    auto quadEyeProbe = identity();
    quadEyeProbe.worldFromView[3] = 0.2728f;
    if (!edpe::isStereoEyeOrIpdProbe(quadEyeProbe, identity())) return 32;
    if (!edpe::isReflectionOrAuxiliaryCamera(quadEyeProbe, identity())) return 33;

    // 15. Stereo probe (0.1364m) with micro-FOV jitter (0.07% scaleX diff, inside old 1e-4..2% blind spot)
    // MUST still be caught as an auxiliary stereo probe:
    auto microFovProbe = identity();
    microFovProbe.worldFromView[3] = 0.1364f;
    microFovProbe.scaleX *= 1.0007f;
    if (!edpe::isStereoEyeOrIpdProbe(microFovProbe, identity())) return 34;
    if (!edpe::isReflectionOrAuxiliaryCamera(microFovProbe, identity())) return 35;

    // 16. Measured Cobra Odyssey cockpit head / canopy probe (0.1364m: dUp=0.1098m, dFwd=0.0809m, dRight=0.0000)
    // MUST be identified as auxiliary probe:
    auto cockpitHeadProbe = identity();
    cockpitHeadProbe.worldFromView[7] = 0.1098f;  // Up
    cockpitHeadProbe.worldFromView[11] = 0.0809f; // Forward
    if (!edpe::isStereoEyeOrIpdProbe(cockpitHeadProbe, identity())) return 36;
    if (!edpe::isReflectionOrAuxiliaryCamera(cockpitHeadProbe, identity())) return 37;

    // 17. matchesAnchorPrediction unit tests:
    const edpe::Vec3 anchorVel{0.05f, 0.0f, 0.0f};
    auto matchingCand = identity();
    matchingCand.worldFromView[3] = 0.05f;
    if (!edpe::matchesAnchorPrediction(matchingCand, identity(), anchorVel, 1.0f)) return 38;
    if (edpe::matchesAnchorPrediction(cockpitHeadProbe, identity(), anchorVel, 1.0f)) return 39;

    // 18. 180-deg rear-facing cockpit mirror probe (0.1364m, ~179.2 deg yaw):
    auto rearMirrorProbe = yawed(179.2f);
    rearMirrorProbe.worldFromView[7] = 0.1098f;
    rearMirrorProbe.worldFromView[11] = 0.0809f;
    if (!edpe::isRearOrAuxiliaryProbe(rearMirrorProbe, identity())) return 40;
    if (!edpe::isStereoEyeOrIpdProbe(rearMirrorProbe, identity())) return 41;
    if (!edpe::isReflectionOrAuxiliaryCamera(rearMirrorProbe, identity())) return 42;

    // 19. Pure 180-deg inverted view at same location (rotTrace ~ -1.0, dist = 0):
    auto invertedView = yawed(180.0f);
    if (!edpe::isRearOrAuxiliaryProbe(invertedView, identity())) return 43;
    if (!edpe::isStereoEyeOrIpdProbe(invertedView, identity())) return 44;

    // 20. Real 180-deg ship turnaround at 50m distance (MUST NOT be identified as rear/aux probe):
    auto shipTurnaround = yawed(180.0f);
    shipTurnaround.worldFromView[11] = 50.0f;
    if (edpe::isRearOrAuxiliaryProbe(shipTurnaround, identity())) return 45;

    // 21. On-foot hangar forward & diagonal run at IPD-matching speeds (0.0682m and 0.1364m/frame, rotTrace=3.0)
    // MUST NOT be rejected as rear/aux or stereo probes:
    for (float step : {0.0682f, 0.1364f}) {
        auto runForward = identity();
        runForward.worldFromView[11] = step;
        if (edpe::isRearOrAuxiliaryProbe(runForward, identity())) return 46;
        if (edpe::isStereoEyeOrIpdProbe(runForward, identity())) return 47;
        if (edpe::isReflectionOrAuxiliaryCamera(runForward, identity())) return 48;

        const float diagComponent = step * 0.70710678f;
        auto runDiagonal = identity();
        runDiagonal.worldFromView[3] = diagComponent;
        runDiagonal.worldFromView[11] = diagComponent;
        if (edpe::isRearOrAuxiliaryProbe(runDiagonal, identity())) return 49;
        if (edpe::isStereoEyeOrIpdProbe(runDiagonal, identity())) return 50;
        if (edpe::isReflectionOrAuxiliaryCamera(runDiagonal, identity())) return 51;
    }

    // 22. On-foot hangar strafe start (0.088m/frame from rest) and direction reversal (+0.088 -> -0.088)
    // MUST NOT be rejected as stereo/auxiliary probes:
    auto strafeStart = identity();
    strafeStart.worldFromView[3] = 0.088f;
    if (edpe::isStereoEyeOrIpdProbe(strafeStart, identity())) return 52;
    if (edpe::isReflectionOrAuxiliaryCamera(strafeStart, identity())) return 53;

    const edpe::Vec3 prevStrafeRight{0.088f, 0.0f, 0.0f};
    auto strafeReverse = identity();
    strafeReverse.worldFromView[3] = -0.088f;
    if (edpe::isStereoEyeOrIpdProbe(strafeReverse, identity(), prevStrafeRight)) return 54;
    if (edpe::isReflectionOrAuxiliaryCamera(strafeReverse, identity(), prevStrafeRight)) return 55;

    // 23. SceneSubpassTracker keeps Z-prepass, G-buffer, and post-deferred sub-pass jitter
    // decisions consistent per frame even when Z-prepass runs before the main world camera.
    edpe::SceneSubpassTracker tracker23;
    if (!tracker23.recordOrGet(10, 1.2935f, 2.300f, 0.0675f, true)) return 56;
    if (!tracker23.findJittered(10, 1.2935f, 2.300f, 0.0675f)) return 57;
    if (!tracker23.findJitteredByDepthB(10, 0.0675f)) return 58;
    // Different frame or wrong near plane must not match.
    if (tracker23.findJittered(10, 1.2935f, 2.300f, 0.025f)) return 59;
    // If Z-prepass locked false (e.g. fast flick/cut), G-buffer must also stay false on that frame.
    if (tracker23.recordOrGet(11, 1.2935f, 2.300f, 0.0675f, false)) return 60;
    if (tracker23.recordOrGet(11, 1.2935f, 2.300f, 0.0675f, true)) return 61;
    if (tracker23.findJittered(11, 1.2935f, 2.300f, 0.0675f)) return 62;
    // Next frame starts fresh and can accept again.
    if (!tracker23.recordOrGet(12, 1.2935f, 2.300f, 0.0675f, true)) return 63;

    // 24. isSamePoseSceneSubpass identifies a same-pose viewmodel sub-pass before world staging
    // so it is not misclassified as a camera cut, while still rejecting true cuts or mirrors.
    edpe::CameraProjection worldBase = identity();
    worldBase.scaleX = 1.0525f;
    worldBase.scaleY = 1.871f;
    worldBase.depthB = 0.025f;
    edpe::CameraProjection viewmodelSubpass = worldBase;
    viewmodelSubpass.scaleX = 1.2935f;
    viewmodelSubpass.scaleY = 2.300f;
    viewmodelSubpass.depthB = 0.0675f;
    if (!edpe::isSamePoseSceneSubpass(viewmodelSubpass, worldBase, 0.05f)) return 64;
    // Camera cut (large jump) must NOT be accepted as a same-pose sub-pass.
    edpe::CameraProjection farSubpass = viewmodelSubpass;
    farSubpass.worldFromView[3] = 50.0f;
    if (edpe::isSamePoseSceneSubpass(farSubpass, worldBase, 0.05f)) return 65;
    // Mirrored reflection (negative determinant) must be rejected.
    edpe::CameraProjection mirroredSubpass = viewmodelSubpass;
    mirroredSubpass.worldFromView[0] = -mirroredSubpass.worldFromView[0];
    mirroredSubpass.worldFromView[4] = -mirroredSubpass.worldFromView[4];
    mirroredSubpass.worldFromView[8] = -mirroredSubpass.worldFromView[8];
    if (edpe::isSamePoseSceneSubpass(mirroredSubpass, worldBase, 0.05f)) return 66;
    // Same-depthB camera (e.g. Camera Suite FOV change or world pass with depthB=0.025)
    // must NOT be classified as a scene sub-pass so it never blocks camera-cut latching
    // or poisons SceneSubpassTracker for late forward hair passes (EID 4379 / EID 4553).
    edpe::CameraProjection cameraSuiteFov = worldBase;
    cameraSuiteFov.scaleX = 1.428f;
    cameraSuiteFov.scaleY = 2.539f;
    cameraSuiteFov.depthB = 0.025f;
    if (edpe::isSamePoseSceneSubpass(cameraSuiteFov, worldBase, 15.0f)) return 67;
    // Viewmodel sub-pass before world staging while ship moves (predicted by velocity) must pass.
    edpe::CameraProjection movingViewmodel = viewmodelSubpass;
    movingViewmodel.worldFromView[11] = 2.5f;
    if (!edpe::isSamePoseSceneSubpass(movingViewmodel, worldBase, 0.25f, 1.0f, {0.0f, 0.0f, 2.5f})) return 68;

    // 25. Diagonal forward-right movement (e.g. 0.0506m right, 0.0293m fwd, |d|=0.0585m)
    // MUST NOT be misclassified as a lateral IPD probe:
    auto diagMove = identity();
    diagMove.worldFromView[3] = 0.0506f;
    diagMove.worldFromView[7] = 0.0001f;
    diagMove.worldFromView[11] = 0.0293f;
    if (edpe::isStereoEyeOrIpdProbe(diagMove, identity())) return 67;
    if (edpe::isReflectionOrAuxiliaryCamera(diagMove, identity())) return 68;

    // 26. Ship-frame cockpit head probe (+0.1098m ship-Up, +0.0809m ship-Fwd) MUST still be
    // identified when pilot head is yawed left/right and pitched up (e.g. 20 deg yaw + 20 deg pitch):
    auto pitchedYawedHead = [&]() {
        auto c = identity();
        const float y = 20.0f * 3.14159265f / 180.0f;
        const float p = -20.0f * 3.14159265f / 180.0f; // pitch up
        const float cy = std::cos(y), sy = std::sin(y);
        const float cp = std::cos(p), sp = std::sin(p);
        // R = Ry * Rx
        c.worldFromView[0] = cy;       c.worldFromView[1] = sy * sp; c.worldFromView[2]  = sy * cp;
        c.worldFromView[4] = 0.0f;     c.worldFromView[5] = cp;      c.worldFromView[6]  = -sp;
        c.worldFromView[8] = -sy;      c.worldFromView[9] = cy * sp; c.worldFromView[10] = cy * cp;
        return c;
    };
    auto turnedHeadBase = pitchedYawedHead();
    auto turnedHeadProbe = turnedHeadBase;
    turnedHeadProbe.worldFromView[7] += 0.1098f;
    turnedHeadProbe.worldFromView[11] += 0.0809f;
    if (!edpe::isStereoEyeOrIpdProbe(turnedHeadProbe, turnedHeadBase)) return 69;
    if (!edpe::isReflectionOrAuxiliaryCamera(turnedHeadProbe, turnedHeadBase)) return 70;

    // 27. preservePositionWithOrientation keeps rotated orientation + projection from a panning
    // probe-offset frame while preserving continuous eye position (preventing fallback yaw stalls).
    edpe::CameraProjection rotatedProbe = turnedHeadBase;
    const float panAngle = 0.6f * 3.14159265f / 180.0f;
    const float cp = std::cos(panAngle), sp = std::sin(panAngle);
    for (int row = 0; row < 3; ++row) {
        const float c0 = turnedHeadBase.worldFromView[row * 4 + 0];
        const float c2 = turnedHeadBase.worldFromView[row * 4 + 2];
        rotatedProbe.worldFromView[row * 4 + 0] = c0 * cp + c2 * sp;
        rotatedProbe.worldFromView[row * 4 + 2] = -c0 * sp + c2 * cp;
    }
    rotatedProbe.worldFromView[7] += 0.1098f;
    rotatedProbe.worldFromView[11] += 0.0809f;
    const edpe::Vec3 basePos = edpe::cameraPosition(turnedHeadBase);
    const edpe::CameraProjection recovered = edpe::preservePositionWithOrientation(rotatedProbe, basePos);
    const auto recDelta = edpe::cameraDelta(turnedHeadBase, recovered);
    if (recDelta.translation > 1e-5) return 71;
    if (std::fabs(recDelta.rotationDeg - 0.6) > 0.1) return 72;

    // 28. ADS viewmodel sub-pass shares depthB=0.025 with the ADS world camera
    // (scaleX=3.1901, scaleY=5.6713 vs world scaleX=1.2634, scaleY=2.2460) and is
    // accepted ONLY when knownSubpassFromCb1=true (preserving Camera Suite rejection when false).
    edpe::CameraProjection adsWorld = identity();
    adsWorld.scaleX = 1.2634f;
    adsWorld.scaleY = 2.2460f;
    adsWorld.depthB = 0.025f;
    edpe::CameraProjection adsViewmodel = adsWorld;
    adsViewmodel.scaleX = 3.1901f;
    adsViewmodel.scaleY = 5.6713f;
    adsViewmodel.depthB = 0.025f;
    if (!edpe::isSamePoseSceneSubpass(adsViewmodel, adsWorld, 0.05f, 1.0f, {0.0f, 0.0f, 0.0f}, true)) return 73;
    if (edpe::isSamePoseSceneSubpass(adsViewmodel, adsWorld, 0.05f, 1.0f, {0.0f, 0.0f, 0.0f}, false)) return 74;

    edpe::SceneSubpassTracker adsTracker;
    if (!adsTracker.recordOrGet(20, 1.2935f, 2.300f, 0.0675f, true)) return 75;
    if (!adsTracker.recordOrGet(20, 3.1901f, 5.6713f, 0.025f, true)) return 76;
    if (!adsTracker.findJittered(20, 1.2935f, 2.300f, 0.0675f)) return 77;
    if (!adsTracker.findJittered(20, 3.1901f, 5.6713f, 0.025f)) return 78;
    if (adsTracker.find(20, 1.2634f, 2.2460f, 0.025f)) return 79;

    // 29. Smooth ADS / FOV zoom (>2% but <=25% per frame) MUST NOT trigger
    // isCameraProjectionCut or isCommittedCameraDiscontinuity (so Debug View does
    // not falsely reset history during zoom transitions), while >25% jumps,
    // depthB changes, chirality flips, and >45 deg rotation cuts DO trigger.
    edpe::CameraProjection smoothAdsStep = worldBase;
    smoothAdsStep.scaleX = 1.2634f; // ~20% zoom step from 1.0525
    smoothAdsStep.scaleY = 2.2460f;
    if (edpe::isCameraProjectionCut(smoothAdsStep, worldBase)) return 80;
    if (edpe::isCommittedCameraDiscontinuity(smoothAdsStep, worldBase)) return 81;

    // Frame-time hitch + smooth movement must not falsely trigger Debug View reset:
    auto movingStep = smoothAdsStep;
    movingStep.worldFromView[3] = 0.0682f;
    if (edpe::isCommittedCameraDiscontinuity(movingStep, worldBase)) return 82;

    // True projection cut (>25% scale jump or depthB change):
    if (!edpe::isCameraProjectionCut(adsViewmodel, worldBase)) return 83;
    if (!edpe::isCommittedCameraDiscontinuity(adsViewmodel, worldBase)) return 84;
    if (!edpe::isCameraProjectionCut(viewmodelSubpass, worldBase)) return 85;
    // Large rotation cut (>45 deg, trace < 2.414) or mirrored reflection:
    if (!edpe::isCommittedCameraDiscontinuity(yawed(50.0f), identity())) return 86;
    if (!edpe::isCommittedCameraDiscontinuity(planarReflection, identity())) return 87;

    // 30. External on-foot local-origin rebase (~22.9m jump, 0 deg rotation, same FOV/depthB)
    // inside 4-MRT G-buffer for <5 frames must hold continuous position & keep jitter enabled;
    // >=5 frames or pre-G-buffer (!inMainScene) or large rotation/FOV cut must not hold.
    edpe::CameraProjection originRebase = worldBase;
    originRebase.worldFromView[3] = -0.0741f;
    originRebase.worldFromView[7] = -4.1486f;
    originRebase.worldFromView[11] = -22.5333f;
    const float rebaseJump = 22.912f;
    if (!edpe::isTransientOriginRebaseHoldEligible(originRebase, worldBase, rebaseJump, 1, true, false)) return 88;
    if (!edpe::isTransientOriginRebaseHoldEligible(originRebase, worldBase, rebaseJump, 4, true, false)) return 89;
    // Streak >= 5 accepts persistent teleport instead of holding forever:
    if (edpe::isTransientOriginRebaseHoldEligible(originRebase, worldBase, rebaseJump, 5, true, false)) return 90;
    // Pre-G-buffer (!inMainScene) hologram jumps must not stage:
    if (edpe::isTransientOriginRebaseHoldEligible(originRebase, worldBase, rebaseJump, 1, false, false)) return 91;
    // Real rotation cut (>45 deg) or projection cut at >15m must not hold as origin rebase:
    auto rotatedJump = yawed(50.0f);
    rotatedJump.worldFromView[11] = -22.5333f;
    if (edpe::isTransientOriginRebaseHoldEligible(rotatedJump, identity(), rebaseJump, 1, true, false)) return 92;
    // Planetary local-origin rebase (~425..520m) during smooth on-foot camera rotation (e.g. 20 deg)
    // inside the 4-MRT G-buffer MUST hold continuous position & keep jitter enabled:
    auto planetaryTurningRebase = yawed(20.0f);
    planetaryTurningRebase.scaleX = worldBase.scaleX;
    planetaryTurningRebase.scaleY = worldBase.scaleY;
    planetaryTurningRebase.depthB = worldBase.depthB;
    planetaryTurningRebase.worldFromView[3] = 260.494f;
    planetaryTurningRebase.worldFromView[7] = -118.427f;
    planetaryTurningRebase.worldFromView[11] = 373.924f;
    if (!edpe::isTransientOriginRebaseHoldEligible(
            planetaryTurningRebase, worldBase, 519.124f, 1, true, false)) {
        return 100;
    }
    if (edpe::isTransientOriginRebaseHoldEligible(
            planetaryTurningRebase, worldBase, 2500.0f, 1, true, false)) {
        return 101;
    }
    // Ship glide / fast flight (prevSpeed > 5.0 m/frame) MUST NOT hold old position:
    if (edpe::isTransientOriginRebaseHoldEligible(
            planetaryTurningRebase, worldBase, 519.124f, 1, true, false, 12.0f)) {
        return 136;
    }
    if (!edpe::isTransientOriginRebaseHoldEligible(
            planetaryTurningRebase, worldBase, 519.124f, 1, true, false, 0.1f)) {
        return 137;
    }

    // 31. Persistent unpredicted teleport (>15m beyond velocity prediction) triggers scene cut,
    // while smooth high-speed continuous flight / Orbital Glide (residual <= 15m, step <= 150m) does not.
    const edpe::Vec3 teleportDelta{-0.0741f, -4.1486f, -22.5333f};
    const edpe::Vec3 walkingVel{0.0f, 0.0f, 0.08f};
    if (!edpe::isUnpredictedPositionCut(teleportDelta, walkingVel)) return 93;
    const edpe::Vec3 flightStep{0.0f, 0.0f, 30.0f};
    if (edpe::isUnpredictedPositionCut(flightStep, flightStep)) return 94;
    const edpe::Vec3 glideStep{0.0f, 0.0f, 80.0f};
    if (edpe::isUnpredictedPositionCut(glideStep, glideStep)) return 95;
    if (!edpe::isUnpredictedPositionCut(glideStep, walkingVel)) return 138;
    const edpe::Vec3 over150Step{0.0f, 0.0f, 160.0f};
    if (!edpe::isUnpredictedPositionCut(over150Step, over150Step)) return 139;

    // 31b. Seated ship/SRV Orbital Glide steps (15..150 m/frame, continuous orientation)
    // must bypass the on-foot transient origin-rebase hold, while on-foot / pre-scene / >150m do not.
    auto glideCam = worldBase;
    glideCam.worldFromView[11] += 65.0f;
    if (!edpe::isContinuousHighSpeedFlightStep(glideCam, worldBase, 65.0f, true, false)) return 140;
    if (edpe::isContinuousHighSpeedFlightStep(glideCam, worldBase, 65.0f, true, true)) return 141;
    if (edpe::isContinuousHighSpeedFlightStep(glideCam, worldBase, 65.0f, false, false)) return 142;
    if (edpe::isContinuousHighSpeedFlightStep(glideCam, worldBase, 160.0f, true, false)) return 143;
    auto rotatedGlide = yawed(20.0f);
    rotatedGlide.scaleX = worldBase.scaleX;
    rotatedGlide.scaleY = worldBase.scaleY;
    rotatedGlide.depthB = worldBase.depthB;
    rotatedGlide.worldFromView[11] += 65.0f;
    if (edpe::isContinuousHighSpeedFlightStep(rotatedGlide, worldBase, 65.0f, true, false)) return 144;

    // 32. Viewmodel sub-pass during fast camera turn (>12.8 deg, <=45 deg) and
    // planetary origin-rebased sub-pass (cb1[35..38] verified, ~460m offset, same orientation).
    auto flickViewmodel = [&]() {
        auto base = yawed(25.0f);
        base.scaleX = 1.2935f;
        base.scaleY = 2.300f;
        base.depthB = 0.0675f;
        return base;
    }();
    if (!edpe::isSamePoseSceneSubpass(flickViewmodel, worldBase, 0.35f, 1.0f, {0.0f, 0.0f, 0.0f}, true)) {
        return 96;
    }
    auto cube90Probe = flickViewmodel;
    cube90Probe = yawed(90.0f);
    cube90Probe.scaleX = 1.2935f;
    cube90Probe.scaleY = 2.300f;
    cube90Probe.depthB = 0.0675f;
    if (edpe::isSamePoseSceneSubpass(cube90Probe, worldBase, 0.35f, 1.0f, {0.0f, 0.0f, 0.0f}, true)) {
        return 97;
    }
    edpe::CameraProjection rebasedViewmodel = viewmodelSubpass;
    rebasedViewmodel.worldFromView[3] = 260.494f;
    rebasedViewmodel.worldFromView[7] = -118.427f;
    rebasedViewmodel.worldFromView[11] = 373.924f;
    if (!edpe::isSamePoseSceneSubpass(rebasedViewmodel, worldBase, 0.35f, 1.0f, {0.0f, 0.0f, 0.0f}, true)) {
        return 98;
    }
    if (edpe::isSamePoseSceneSubpass(rebasedViewmodel, worldBase, 0.35f, 1.0f, {0.0f, 0.0f, 0.0f}, false)) {
        return 99;
    }

    // 33. Small-angle rotation precision via atan2(s, c) (< 0.02 deg where acos collapses).
    for (float smallDeg : {0.001f, 0.005f, 0.01f, 0.02f}) {
        const auto smallDelta = edpe::cameraDelta(identity(), yawed(smallDeg));
        if (std::fabs(smallDelta.rotationDeg - smallDeg) > 1e-4) return 102;
    }

    // 34. Floating-origin re-anchor (~5 km rebase pulling camera back near origin)
    // must be detected without requiring a full temporal history reset.
    auto prevFar = identity();
    prevFar.worldFromView[3] = 5000.0f;
    prevFar.worldFromView[11] = -250.0f;
    auto nowReanchored = yawed(0.5f); // < 1.15 deg turn during rebase
    nowReanchored.worldFromView[3] = 4.5f;
    nowReanchored.worldFromView[11] = -1.2f;
    double rebaseStep = 0.0;
    if (!edpe::isFloatingOriginReanchor(prevFar, nowReanchored, &rebaseStep)) return 103;
    if (rebaseStep < 4900.0) return 104;

    // Small step (< 50 m) is normal flight, not an origin re-anchor.
    auto normalStep = identity();
    normalStep.worldFromView[3] = 30.0f;
    auto normalPrev = identity();
    normalPrev.worldFromView[3] = 45.0f;
    if (edpe::isFloatingOriginReanchor(normalPrev, normalStep)) return 105;

    // Moving away from origin (nowLen >= prevLen) is not an origin re-anchor.
    if (edpe::isFloatingOriginReanchor(nowReanchored, prevFar)) return 106;

    // Large rotation (> ~1.15 deg, trace < 2.9996) rejects re-anchor.
    auto turnedReanchor = yawed(5.0f);
    turnedReanchor.worldFromView[3] = 4.5f;
    if (edpe::isFloatingOriginReanchor(prevFar, turnedReanchor)) return 107;

    // Projection cut (depthB or FOV jump > 25%) rejects re-anchor.
    auto cutReanchor = nowReanchored;
    cutReanchor.depthB = 0.0675f;
    if (edpe::isFloatingOriginReanchor(prevFar, cutReanchor)) return 108;

    // 35. Slope/stair walking at ~68.2mm/frame and vertical jetpack/thrust at ~272.8mm/frame
    // MUST NOT be misclassified as the 136.4mm cockpit head probe.
    auto slopeWalk = identity();
    slopeWalk.worldFromView[7] = 0.045f;
    slopeWalk.worldFromView[11] = 0.051f; // |d| ~= 0.0680m, dUp >= 0.40 * dist
    if (edpe::isStereoEyeOrIpdProbe(slopeWalk, identity())) return 109;
    auto verticalThrust = identity();
    verticalThrust.worldFromView[7] = 0.2728f;
    if (edpe::isStereoEyeOrIpdProbe(verticalThrust, identity())) return 110;

    // 36. isMainCameraGeometryValid: accepts 21:9 and 16:9 world cameras and rejects
    // 1:1 square spinning spotlights (depthB=0.1002), square viewports, bad chirality,
    // out-of-range depthB, and degenerate perspective W columns.
    const float validProj1080[16] = {
        0.7832f, 0.0f, 0.0f, 0.0f,
        0.0f, 1.8709f, 0.0f, 0.0f,
        0.0f, 0.0f, 0.0f, 1.0f,
        0.0f, 0.0f, 0.025f, 0.0f
    };
    edpe::CameraProjection cam21x9 = identity();
    cam21x9.scaleX = 0.7832f;
    cam21x9.scaleY = 1.87098f;
    cam21x9.depthB = 0.025f;
    if (!edpe::isMainCameraGeometryValid(cam21x9, validProj1080, 3440.0f, 1440.0f, 3440, 1440)) return 111;

    edpe::CameraProjection cam16x9 = identity();
    cam16x9.scaleX = 1.0525f;
    cam16x9.scaleY = 1.8709f;
    cam16x9.depthB = 0.025f;
    if (!edpe::isMainCameraGeometryValid(cam16x9, validProj1080, 2560.0f, 1440.0f, 2560, 1440)) return 112;

    edpe::CameraProjection squareSpotlight = identity();
    squareSpotlight.scaleX = 1.0f;
    squareSpotlight.scaleY = 1.0f;
    squareSpotlight.depthB = 0.1002f;
    if (edpe::isMainCameraGeometryValid(squareSpotlight, validProj1080, 3440.0f, 1440.0f, 3440, 1440)) return 113;

    if (edpe::isMainCameraGeometryValid(cam21x9, validProj1080, 1024.0f, 1024.0f, 3440, 1440)) return 114;
    if (edpe::isMainCameraGeometryValid(cam21x9, validProj1080, 32.0f, 32.0f, 3440, 1440)) return 115;

    edpe::CameraProjection reflected21x9 = cam21x9;
    reflected21x9.worldFromView[0] = -1.0f;
    if (edpe::isMainCameraGeometryValid(reflected21x9, validProj1080, 3440.0f, 1440.0f, 3440, 1440)) return 116;

    edpe::CameraProjection lowDepthB = cam21x9;
    lowDepthB.depthB = 0.005f;
    if (edpe::isMainCameraGeometryValid(lowDepthB, validProj1080, 3440.0f, 1440.0f, 3440, 1440)) return 117;

    edpe::CameraProjection highDepthB = cam21x9;
    highDepthB.depthB = 0.5f;
    if (edpe::isMainCameraGeometryValid(highDepthB, validProj1080, 3440.0f, 1440.0f, 3440, 1440)) return 118;

    const float degenerateProj1080[16]{};
    if (edpe::isMainCameraGeometryValid(cam21x9, degenerateProj1080, 3440.0f, 1440.0f, 3440, 1440)) return 119;

    // Relative 5% aspect tolerance on ultrawide (21:9 & 32:9):
    // 21:9 (3440x1440 => 2.3889) accepts camAspect=2.3333 (|diff|=0.0556 > 0.05 absolute, <= 5% relative).
    edpe::CameraProjection cam21x9SlightlyNarrow = cam21x9;
    cam21x9SlightlyNarrow.scaleX = 0.8000f;
    cam21x9SlightlyNarrow.scaleY = 0.8000f * (21.0f / 9.0f);
    if (!edpe::isMainCameraGeometryValid(cam21x9SlightlyNarrow, validProj1080, 3440.0f, 1440.0f, 3440, 1440)) return 132;

    // 32:9 (5120x1440 => 3.5556) accepts camAspect=3.42 (|diff|=0.1356 > 0.05 absolute, <= 5% relative),
    // while still rejecting 16:9 (1.7778) and 1:1 square spotlights.
    edpe::CameraProjection cam32x9 = cam21x9;
    cam32x9.scaleX = 0.5500f;
    cam32x9.scaleY = 0.5500f * 3.42f;
    if (!edpe::isMainCameraGeometryValid(cam32x9, validProj1080, 5120.0f, 1440.0f, 5120, 1440)) return 133;
    if (edpe::isMainCameraGeometryValid(cam16x9, validProj1080, 5120.0f, 1440.0f, 5120, 1440)) return 134;
    if (edpe::isMainCameraGeometryValid(squareSpotlight, validProj1080, 5120.0f, 1440.0f, 5120, 1440)) return 135;

    // 37. isSmoothWorldFovTransitionCandidate: accepts smooth ADS zoom-in/zoom-out ramps
    // (including turning and movement) while rejecting ADS viewmodels (~2.5x scale),
    // hip-fire viewmodels (depthB=0.0675), settlement beacons (depthB=0.1002 / distant),
    // and large rotation cuts.
    edpe::CameraProjection adsBase21x9 = cam21x9;
    adsBase21x9.scaleX = 0.7250f;
    adsBase21x9.scaleY = 0.7250f * (3440.0f / 1440.0f);

    edpe::CameraProjection adsStep1 = adsBase21x9;
    adsStep1.scaleX = 0.7605f;
    adsStep1.scaleY = 0.7605f * (3440.0f / 1440.0f);
    if (!edpe::isSmoothWorldFovTransitionCandidate(adsStep1, adsBase21x9, 0.7250f, 0.025f)) return 120;

    edpe::CameraProjection adsStep2 = adsBase21x9;
    adsStep2.scaleX = 0.7918f;
    adsStep2.scaleY = 0.7918f * (3440.0f / 1440.0f);
    if (!edpe::isSmoothWorldFovTransitionCandidate(adsStep2, adsStep1, 0.7250f, 0.025f)) return 121;

    edpe::CameraProjection zoomOutStart = cam21x9;
    zoomOutStart.scaleX = 1.05f;
    zoomOutStart.scaleY = 1.05f * (3440.0f / 1440.0f);
    edpe::CameraProjection zoomOutStep = cam21x9;
    zoomOutStep.scaleX = 0.92f;
    zoomOutStep.scaleY = 0.92f * (3440.0f / 1440.0f);
    if (!edpe::isSmoothWorldFovTransitionCandidate(zoomOutStep, zoomOutStart, 1.05f, 0.025f)) return 122;

    edpe::CameraProjection turningMovingZoom = yawed(20.0f);
    turningMovingZoom.scaleX = 0.7918f;
    turningMovingZoom.scaleY = 0.7918f * (3440.0f / 1440.0f);
    turningMovingZoom.depthB = 0.025f;
    turningMovingZoom.worldFromView[11] = 0.5f;
    if (!edpe::isSmoothWorldFovTransitionCandidate(turningMovingZoom, adsStep1, 0.7250f, 0.025f)) return 123;

    // ADS viewmodel sub-passes (~2.52x scaleX jump) must be rejected:
    edpe::CameraProjection vm21x9Base = cam21x9;
    vm21x9Base.scaleX = 0.94f;
    vm21x9Base.scaleY = 0.94f * (3440.0f / 1440.0f);
    edpe::CameraProjection vm21x9Sub = vm21x9Base;
    vm21x9Sub.scaleX = 2.3740f;
    vm21x9Sub.scaleY = 2.3740f * (3440.0f / 1440.0f);
    if (edpe::isSmoothWorldFovTransitionCandidate(vm21x9Sub, vm21x9Base, 0.94f, 0.025f)) return 124;

    if (edpe::isSmoothWorldFovTransitionCandidate(adsViewmodel, adsWorld, 1.2634f, 0.025f)) return 125;

    // Hip-fire viewmodel (depthB=0.0675) and settlement beacon (depthB=0.1002) must be rejected:
    if (edpe::isSmoothWorldFovTransitionCandidate(viewmodelSubpass, worldBase, worldBase.scaleX, 0.025f)) return 126;

    edpe::CameraProjection beaconAtOrigin = adsBase21x9;
    beaconAtOrigin.depthB = 0.1002f;
    if (edpe::isSmoothWorldFovTransitionCandidate(beaconAtOrigin, adsBase21x9, 0.7250f, 0.025f)) return 127;

    edpe::CameraProjection beaconFar = beaconAtOrigin;
    beaconFar.worldFromView[3] = 29.5f;
    if (edpe::isSmoothWorldFovTransitionCandidate(beaconFar, adsBase21x9, 0.7250f, 0.025f)) return 128;

    // Distant same-depthB auxiliary camera and >45 deg rotation cuts must be rejected:
    edpe::CameraProjection farWorld = adsStep1;
    farWorld.worldFromView[3] = 29.5f;
    if (edpe::isSmoothWorldFovTransitionCandidate(farWorld, adsBase21x9, 0.7250f, 0.025f)) return 129;

    edpe::CameraProjection rot50 = yawed(50.0f);
    rot50.scaleX = 0.7605f;
    rot50.scaleY = 0.7605f * (3440.0f / 1440.0f);
    rot50.depthB = 0.025f;
    if (edpe::isSmoothWorldFovTransitionCandidate(rot50, adsBase21x9, 0.7250f, 0.025f)) return 130;

    edpe::CameraProjection rot180 = yawed(180.0f);
    rot180.scaleX = 0.7605f;
    rot180.scaleY = 0.7605f * (3440.0f / 1440.0f);
    rot180.depthB = 0.025f;
    if (edpe::isSmoothWorldFovTransitionCandidate(rot180, adsBase21x9, 0.7250f, 0.025f)) return 131;

    // 38. TeleportHoldState: rejected mid-frame passes with jumpResidual <= 15m must never
    // wipe the streak to 0, and consecutive holds are capped at 4 frames so frame 5 commits
    // the new camera position and resets the streak cleanly.
    {
        edpe::CameraProjection committedCam = cam21x9;
        edpe::CameraProjection rebasedCam = cam21x9;
        rebasedCam.worldFromView[3] = 221.4f;

        edpe::TeleportHoldState hold;
        for (uint64_t f = 16170; f <= 16173; ++f) {
            hold.noteJumpCandidate(f, false);
            const unsigned eff = hold.effectiveStreak();
            if (!edpe::isTransientOriginRebaseHoldEligible(rebasedCam, committedCam, 221.4f, eff, true, false, 0.0f)) {
                return 136;
            }
            hold.onStagedWin(true, true);
            // Simulate a later non-scene or intra-frame pass with jumpResidual <= 15m being rejected:
            // onStagedWin is NOT called for rejected passes, so streak stays intact.
            if (!hold.canCommitHold()) return 137;
            hold.onCommit(true);
            if (hold.consecutiveHoldFrames != static_cast<unsigned>(f - 16169)) return 138;
        }
        // Frame 5 (16174): both effectiveStreak() >= 5 and !canCommitHold() force acceptance of new position.
        hold.noteJumpCandidate(16174, false);
        const unsigned eff5 = hold.effectiveStreak();
        if (eff5 < 5) return 139;
        if (edpe::isTransientOriginRebaseHoldEligible(rebasedCam, committedCam, 221.4f, eff5, true, false, 0.0f)) {
            return 140;
        }
        if (hold.canCommitHold()) return 141;
        hold.onCommit(false);
        if (hold.rejectionStreak != 0 || hold.consecutiveHoldFrames != 0) return 142;

        // A winning non-teleport in_main_scene pass within the same frame resets rejectionStreak.
        hold.noteJumpCandidate(16200, false);
        hold.onStagedWin(true, true);
        hold.onStagedWin(true, false);
        if (hold.rejectionStreak != 0) return 143;
        hold.onCommit(false);
        if (hold.consecutiveHoldFrames != 0) return 144;
    }

    // 39. Issue #30: isOnFootViewmodelSubpass recognizes both hip-fire (depthB=0.0675 > 0.025)
    // and ADS zoomed-FOV cb1 sub-passes (depthB=0.025 == worldNear, scaleX=3.19 vs 1.26), while
    // rejecting world-FOV passes and non-cb1 same-depthB passes.
    {
        if (!edpe::isOnFootViewmodelSubpass(0.0675f, 1.2935f, 0.025f, 1.0525f, true)) return 145;
        if (!edpe::isOnFootViewmodelSubpass(0.0675f, 1.2935f, 0.025f, 1.0525f, false)) return 146;
        // ADS viewmodel sub-pass: depthB == worldNearRef (0.025), zoomed scaleX (3.1901 vs 1.2634).
        if (!edpe::isOnFootViewmodelSubpass(0.025f, 3.1901f, 0.025f, 1.2634f, true)) return 147;
        // Without cb1 sub-pass confirmation, same-depthB zoomed probe is rejected.
        if (edpe::isOnFootViewmodelSubpass(0.025f, 3.1901f, 0.025f, 1.2634f, false)) return 148;
        // Same depthB and same FOV (within 2%) is the world pass, not a viewmodel sub-pass.
        if (edpe::isOnFootViewmodelSubpass(0.025f, 1.27f, 0.025f, 1.2634f, true)) return 149;
        // Invalid / out-of-range near planes are rejected.
        if (edpe::isOnFootViewmodelSubpass(0.25f, 3.1901f, 0.025f, 1.2634f, true)) return 150;
        if (edpe::isOnFootViewmodelSubpass(0.005f, 3.1901f, 0.025f, 1.2634f, true)) return 151;
    }

    // 40. Issue #30: makeWeaponResolveJitter keeps unjittered ADS viewmodel MVs at (0,0)
    // while world NPC pairs strip world jitter independently.
    {
        const auto vmUnjit = edpe::makeWeaponResolveJitter(0.25f, -0.33f, -0.25f, 0.16f, false, false);
        if (vmUnjit.apply || vmUnjit.nowX != 0.0f || vmUnjit.prevX != 0.0f) return 152;
        float mvX = 0.0f, mvY = 0.0f;
        edpe::unjitterWeaponMotion(mvX, mvY, vmUnjit.nowX, vmUnjit.nowY, vmUnjit.prevX, vmUnjit.prevY, vmUnjit.apply);
        if (std::fabs(mvX) > 1e-6f || std::fabs(mvY) > 1e-6f) return 153;

        const auto worldJit = edpe::makeWeaponResolveJitter(0.25f, -0.33f, -0.25f, 0.16f, true, true);
        if (!worldJit.apply || std::fabs(worldJit.nowX - 0.25f) > 1e-6f || std::fabs(worldJit.prevY - 0.16f) > 1e-6f) return 154;
        // Stationary jittered draw has raw clip-space delta -(jitterNow - jitterPrev);
        // unjitterWeaponMotion adds +(jitterNow - jitterPrev) to cancel it back to (0,0).
        float wMvX = -(0.25f - (-0.25f));
        float wMvY = -(-0.33f - 0.16f);
        edpe::unjitterWeaponMotion(wMvX, wMvY, worldJit.nowX, worldJit.nowY, worldJit.prevX, worldJit.prevY, worldJit.apply);
        if (std::fabs(wMvX) > 1e-6f || std::fabs(wMvY) > 1e-6f) return 155;

        // Transition frame (prev unjittered -> cur jittered) strips only current jitter.
        const auto transJit = edpe::makeWeaponResolveJitter(0.25f, -0.33f, -0.25f, 0.16f, true, false);
        if (!transJit.apply || std::fabs(transJit.nowX - 0.25f) > 1e-6f || transJit.prevX != 0.0f) return 156;
    }

    // 41. Pure vertical thruster lift (+0.1364m Up, 0 Fwd, 0 Right) must NOT be misclassified
    // as a cockpit head probe, while straight and 20-deg yaw/pitch head probes (+10.98cm Up, +8.09cm Fwd)
    // continue to be caught.
    {
        auto verticalLift = identity();
        verticalLift.worldFromView[7] = 0.1364f;
        if (edpe::isStereoEyeOrIpdProbe(verticalLift, identity())) return 157;
        if (edpe::isReflectionOrAuxiliaryCamera(verticalLift, identity())) return 158;

        auto straightHeadProbe = identity();
        straightHeadProbe.worldFromView[7] = 0.1098f;
        straightHeadProbe.worldFromView[11] = 0.0809f;
        if (!edpe::isStereoEyeOrIpdProbe(straightHeadProbe, identity())) return 159;
        if (!edpe::isReflectionOrAuxiliaryCamera(straightHeadProbe, identity())) return 160;
    }

    // 42. Longitudinal speed variation / dt jitter during fast diagonal ship flight
    // (speed ~ 5.8 m/frame, residual collinear with last_velocity at |res| == 0.1364m)
    // must NOT be misclassified as an orthogonal stereo/cockpit head probe, whereas an actual
    // cockpit head probe (+10.98cm Up, +8.09cm Fwd) during straight forward flight (5.0 m/frame)
    // continues to be caught.
    {
        const edpe::Vec3 diagShipVel{0.5f, -5.2f, 2.5f};
        const float diagSpeed = edpe::length(diagShipVel);
        const float resScale = 0.1364f / diagSpeed;
        auto decelFlight = identity();
        decelFlight.worldFromView[3] = diagShipVel.x * (1.0f - resScale);
        decelFlight.worldFromView[7] = diagShipVel.y * (1.0f - resScale);
        decelFlight.worldFromView[11] = diagShipVel.z * (1.0f - resScale);
        if (edpe::isStereoEyeOrIpdProbe(decelFlight, identity(), diagShipVel)) return 161;
        if (edpe::isReflectionOrAuxiliaryCamera(decelFlight, identity(), diagShipVel)) return 162;

        const edpe::Vec3 fwdFlightVel{0.0f, 0.0f, 5.0f};
        auto fwdWithHeadProbe = identity();
        fwdWithHeadProbe.worldFromView[7] = 0.1098f;
        fwdWithHeadProbe.worldFromView[11] = 5.0f + 0.0809f;
        if (!edpe::isStereoEyeOrIpdProbe(fwdWithHeadProbe, identity(), fwdFlightVel)) return 163;
        if (!edpe::isReflectionOrAuxiliaryCamera(fwdWithHeadProbe, identity(), fwdFlightVel)) return 164;
    }

    // 43. Moderate lateral strafe (0.30 m/frame >= 0.25 m/frame) with collinear IPD-sized
    // longitudinal speed jitter (0.0682 m or 0.1364 m) must NOT be flagged as an IPD probe.
    {
        const edpe::Vec3 lateralVel{0.30f, 0.0f, 0.0f};
        for (float jitterStep : {0.0682f, 0.1364f}) {
            auto strafeAccel = identity();
            strafeAccel.worldFromView[3] = 0.30f + jitterStep;
            if (edpe::isStereoEyeOrIpdProbe(strafeAccel, identity(), lateralVel)) return 165;
            if (edpe::isReflectionOrAuxiliaryCamera(strafeAccel, identity(), lateralVel)) return 166;
        }
    }

    // 44. decideHudFinalizeActions (Issue #59): decouple HUD-mask cleanup from
    // CB0/CB1 jitter-state reset so 0-draw frames before main camera commit keep
    // CB0 jitter tracking intact while never recording a 0-draw HUD mask as valid.
    {
        // Case 1: HUD mask not cleared -> clear both HUD state and jitter tracking; never record valid.
        const auto a1 = edpe::decideHudFinalizeActions(false, 0, false);
        if (!a1.clearHudState || !a1.clearJitterTracking || a1.recordValidHudMask) return 167;
        const auto a1b = edpe::decideHudFinalizeActions(false, 5, false);
        if (!a1b.clearHudState || !a1b.clearJitterTracking || a1b.recordValidHudMask) return 168;
        const auto a1c = edpe::decideHudFinalizeActions(false, 0, true);
        if (!a1c.clearHudState || !a1c.clearJitterTracking || a1c.recordValidHudMask) return 169;
        const auto a1d = edpe::decideHudFinalizeActions(false, 5, true);
        if (!a1d.clearHudState || !a1d.clearJitterTracking || a1d.recordValidHudMask) return 170;

        // Case 2: Key Issue #59 case — HUD mask cleared, 0 draws, main camera not committed this frame.
        // Must clear HUD state, MUST NOT clear CB0/CB1 jitter tracking, MUST NOT record valid HUD mask.
        const auto a2 = edpe::decideHudFinalizeActions(true, 0, false);
        if (!a2.clearHudState || a2.clearJitterTracking || a2.recordValidHudMask) return 171;

        // Case 3: HUD mask cleared, 0 draws, main camera committed this frame -> clear both, never record valid.
        const auto a3 = edpe::decideHudFinalizeActions(true, 0, true);
        if (!a3.clearHudState || !a3.clearJitterTracking || a3.recordValidHudMask) return 172;

        // Case 4: HUD mask cleared, draws > 0 -> record valid HUD mask regardless of mainCameraCommitted.
        const auto a4a = edpe::decideHudFinalizeActions(true, 12, false);
        if (a4a.clearHudState || a4a.clearJitterTracking || !a4a.recordValidHudMask) return 173;
        const auto a4b = edpe::decideHudFinalizeActions(true, 12, true);
        if (a4b.clearHudState || a4b.clearJitterTracking || !a4b.recordValidHudMask) return 174;
    }

    // 45. shouldResetTemporalEval: steady-state frame does not reset, while each
    // confirmed discontinuity (cameraReset, sceneCut, originReanchor, teleportHold,
    // cameraFallback / recovery) forces a temporal history reset.
    {
        if (edpe::shouldResetTemporalEval({false, false, false, false, false})) return 175;
        if (!edpe::shouldResetTemporalEval({true,  false, false, false, false})) return 176;
        if (!edpe::shouldResetTemporalEval({false, true,  false, false, false})) return 177;
        if (!edpe::shouldResetTemporalEval({false, false, true,  false, false})) return 178;
        if (!edpe::shouldResetTemporalEval({false, false, false, true,  false})) return 179;
        if (!edpe::shouldResetTemporalEval({false, false, false, false, true })) return 180;
    }

    // 46. hasFreshSceneJitter: upstream Cobra hook injections count as fresh jitter
    // even when cb1WritesThisEval == 0, while CB1/scene fallback rules remain intact
    // when upstreamInjectedDraws == 0.
    {
        if (!edpe::hasFreshSceneJitter(true,  0u, 0u, 63u)) return 181;
        if (!edpe::hasFreshSceneJitter(false, 0u, 0u,  1u)) return 182;
        if ( edpe::hasFreshSceneJitter(true,  0u, 5u,  0u)) return 183;
        if (!edpe::hasFreshSceneJitter(true,  2u, 0u,  0u)) return 184;
        if ( edpe::hasFreshSceneJitter(false, 2u, 0u,  0u)) return 185;
        if (!edpe::hasFreshSceneJitter(false, 0u, 3u,  0u)) return 186;
    }

    // 47. resolveOnFootActive: Status.json OnFoot always wins; valid ship/SRV clears stale
    // 300-frame visor history immediately; lagging/missing Status.json falls back to visor.
    {
        if (!edpe::resolveOnFootActive(true,  true,  false, false, false)) return 187;
        if (!edpe::resolveOnFootActive(true,  true,  true,  false, false)) return 188;
        if (!edpe::resolveOnFootActive(false, false, false, false, true )) return 189;
        if (!edpe::resolveOnFootActive(true,  false, false, false, true )) return 190;
        if ( edpe::resolveOnFootActive(true,  false, true,  false, true )) return 191;
        if ( edpe::resolveOnFootActive(true,  false, false, true,  true )) return 192;
        if ( edpe::resolveOnFootActive(false, false, false, false, false)) return 193;
    }

    return 0;
}
