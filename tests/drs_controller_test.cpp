#include "drs_controller.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>

namespace {

int g_failures = 0;

void check(bool cond, const char* msg) {
    if (!cond) {
        std::fprintf(stderr, "FAIL: %s\n", msg);
        ++g_failures;
    }
}

bool near(float a, float b, float eps = 1.0e-3f) {
    return std::fabs(a - b) <= eps;
}

edpe::DrsFrameInput makeBaseInput() {
    edpe::DrsFrameInput in{};
    in.frameDeltaMs = 16.667f;
    in.limiterWaitMs = 0.0f;
    in.observedScale = 1.0f;
    in.observedSource = edpe::RenderScaleSource::kNone;
    in.observedSwitchCount = 0u;
    in.windowW = 2560u;
    in.windowH = 1440u;
    in.effectiveGameCapFps = 0.0f;
    in.displayRefreshHz = 60.0f;
    in.fgActive = false;
    in.fgMultiplier = 1u;
    in.liveHookActive = true;
    in.layoutValidated = true;
    in.srBackendSupported = true;
    in.hasPrimarySceneDepth = true;
    in.isPauseOrModalMenu = false;
    in.isLoadingHologram = false;
    in.isMapMode = false;
    in.isPresentTest = false;
    in.isOccluded = false;
    return in;
}

edpe::DrsConfig makeBaseConfig() {
    edpe::DrsConfig cfg{};
    cfg.enabled = true;
    cfg.targetFps = 60.0f;
    cfg.minScale = 0.50f;
    cfg.maxScale = 1.00f;
    return cfg;
}

void simulateDrsAck(edpe::DrsFrameInput& in, const edpe::DrsDecision& dec) {
    if (dec.requestScaleChange) {
        in.observedScale = dec.targetScale;
        in.observedSource = edpe::RenderScaleSource::kDrs;
        ++in.observedSwitchCount;
    }
}

void test_target_fps_resolution() {
    check(near(edpe::resolveDrsTargetFps(90.0f, 120.0f, 144.0f, false, 1u), 90.0f),
        "manual target overrides cap/refresh");
    check(near(edpe::resolveDrsTargetFps(10.0f, 0.0f, 144.0f, false, 1u), 30.0f),
        "manual target clamps min to 30");
    check(near(edpe::resolveDrsTargetFps(999.0f, 0.0f, 144.0f, false, 1u), 360.0f),
        "manual target clamps max to 360");
    check(near(edpe::resolveDrsTargetFps(0.0f, 72.0f, 144.0f, true, 2u), 72.0f),
        "auto prefers effectiveGameCapFps (already FG-adjusted)");
    check(near(edpe::resolveDrsTargetFps(0.0f, 0.0f, 144.0f, false, 1u), 144.0f),
        "auto uses display refresh when FG is off");
    check(near(edpe::resolveDrsTargetFps(0.0f, 0.0f, 120.0f, true, 2u), 60.0f),
        "auto divides refresh by FG 2x to target rendered FPS");
    check(near(edpe::resolveDrsTargetFps(0.0f, 0.0f, 180.0f, true, 3u), 60.0f),
        "auto divides refresh by FG 3x to target rendered FPS");
    check(near(edpe::resolveDrsTargetFps(0.0f, 0.0f, 160.0f, true, 4u), 40.0f),
        "auto divides refresh by FG 4x to target rendered FPS");
    check(near(edpe::resolveDrsTargetFps(0.0f, 0.0f, 0.0f, false, 1u), 60.0f),
        "auto falls back to 60 FPS when no cap/refresh known");
}

void test_rebuild_spike_immunity() {
    edpe::DrsController ctrl;
    auto cfg = makeBaseConfig();
    auto in = makeBaseInput();

    // Prime controller with normal 16 ms frames, then trigger one down-step at 19 ms.
    in.frameDeltaMs = 19.0f;
    bool dropped = false;
    for (int i = 0; i < 60; ++i) {
        const auto dec = ctrl.update(cfg, in);
        if (dec.requestScaleChange) {
            dropped = true;
            simulateDrsAck(in, dec);
            break;
        }
    }
    check(dropped, "overload should trigger initial scale down");
    const float scaleAfterDrop = in.observedScale;

    // Feed 6 settle frames with severe 30 ms RebuildRenderTargets spikes.
    in.frameDeltaMs = 30.0f;
    for (uint32_t i = 0; i < edpe::kDrsPostSwitchSettleFrames; ++i) {
        const auto dec = ctrl.update(cfg, in);
        check(!dec.requestScaleChange, "must not switch during post-switch settle window");
    }

    // Resume normal 16.0 ms frames; EMA must NOT have been poisoned by 30 ms spikes.
    in.frameDeltaMs = 16.0f;
    for (int i = 0; i < 120; ++i) {
        const auto dec = ctrl.update(cfg, in);
        check(!dec.requestScaleChange, "rebuild spikes must not cause cascade scale down");
    }
    check(near(in.observedScale, scaleAfterDrop), "scale stayed stable after settle immunity");
}

void test_frame_limiter_sleep_subtraction() {
    edpe::DrsController ctrl;
    auto cfg = makeBaseConfig();
    auto in = makeBaseInput();
    in.observedScale = 0.666667f;
    in.frameDeltaMs = 16.667f;
    in.limiterWaitMs = 8.0f; // real work is ~8.67 ms (< 0.80 * 16.667 = 13.33 ms)

    bool scaledUp = false;
    for (int i = 0; i < 200; ++i) {
        const auto dec = ctrl.update(cfg, in);
        if (dec.requestScaleChange) {
            scaledUp = (dec.targetScale > in.observedScale);
            simulateDrsAck(in, dec);
            break;
        }
    }
    check(scaledUp, "FrameLimiter sleep must be subtracted so DRS sees real headroom and scales up");
    check(ctrl.diagnostics().emaWorkMs < 10.0f, "EMA work ms reflects real work (~8.67 ms), not capped frame delta");
}

void test_gpu_overload_scale_down_moderate_and_severe() {
    // Moderate overload: > 1.05x budget (17.5 ms at 60 FPS) -> 1 rung down (1.00 -> 0.85)
    {
        edpe::DrsController ctrl;
        auto cfg = makeBaseConfig();
        auto in = makeBaseInput();
        in.frameDeltaMs = 19.0f;
        bool switched = false;
        for (int i = 0; i < 60; ++i) {
            const auto dec = ctrl.update(cfg, in);
            if (dec.requestScaleChange) {
                switched = true;
                check(near(dec.targetScale, 0.85f), "moderate overload steps down 1 rung (1.00 -> 0.85)");
                break;
            }
        }
        check(switched, "moderate overload triggers switch");
    }

    // Severe overload: > 1.35x budget (22.5 ms at 60 FPS) -> 2 rungs down (1.00 -> 0.75)
    {
        edpe::DrsController ctrl;
        auto cfg = makeBaseConfig();
        cfg.minScale = 0.50f;
        auto in = makeBaseInput();
        in.frameDeltaMs = 26.0f;
        bool switched = false;
        for (int i = 0; i < 60; ++i) {
            const auto dec = ctrl.update(cfg, in);
            if (dec.requestScaleChange) {
                switched = true;
                check(near(dec.targetScale, 0.75f), "severe overload steps down 2 rungs (1.00 -> 0.75)");
                break;
            }
        }
        check(switched, "severe overload triggers switch");
    }

    // Respects minScale floor strictly
    {
        edpe::DrsController ctrl;
        auto cfg = makeBaseConfig();
        cfg.minScale = 0.58f;
        auto in = makeBaseInput();
        in.observedScale = 0.58f;
        in.frameDeltaMs = 30.0f;
        for (int i = 0; i < 120; ++i) {
            const auto dec = ctrl.update(cfg, in);
            check(!dec.requestScaleChange, "must never drop below minScale");
        }
    }
}

void test_headroom_scale_up_and_deadband_stability() {
    // Deadband [0.80x, 1.05x] => [13.33 ms, 17.50 ms] at 60 FPS produces zero switches.
    {
        edpe::DrsController ctrl;
        auto cfg = makeBaseConfig();
        auto in = makeBaseInput();
        in.observedScale = 0.75f;
        in.frameDeltaMs = 15.5f;
        for (int i = 0; i < 600; ++i) {
            const auto dec = ctrl.update(cfg, in);
            check(!dec.requestScaleChange, "deadband must produce zero switches over 600 frames");
        }
    }

    // Sustained headroom < 0.80x budget steps up 1 rung up to maxScale.
    {
        edpe::DrsController ctrl;
        auto cfg = makeBaseConfig();
        cfg.maxScale = 0.85f;
        auto in = makeBaseInput();
        in.observedScale = 0.75f;
        in.frameDeltaMs = 10.0f;
        bool switchedUp = false;
        for (int i = 0; i < 300; ++i) {
            const auto dec = ctrl.update(cfg, in);
            if (dec.requestScaleChange) {
                switchedUp = true;
                check(near(dec.targetScale, 0.85f), "headroom steps up 1 rung to maxScale (0.75 -> 0.85)");
                simulateDrsAck(in, dec);
                break;
            }
        }
        check(switchedUp, "headroom triggers scale up");
        for (int i = 0; i < 400; ++i) {
            const auto dec = ctrl.update(cfg, in);
            check(!dec.requestScaleChange, "must never scale above maxScale");
        }
    }
}

void test_cpu_bound_diminishing_returns_lockout() {
    edpe::DrsController ctrl;
    auto cfg = makeBaseConfig();
    auto in = makeBaseInput();
    in.frameDeltaMs = 22.0f;

    uint32_t drops = 0u;
    for (int i = 0; i < 60; ++i) {
        const auto dec = ctrl.update(cfg, in);
        if (dec.requestScaleChange) {
            ++drops;
            simulateDrsAck(in, dec);
            break;
        }
    }
    check(drops == 1u, "first drop occurs on overload");

    // Simulate CPU-bound concourse: resolution dropped but frame time improved < 3% (22.0 -> 21.7 ms).
    in.frameDeltaMs = 21.7f;
    bool held = false;
    for (int i = 0; i < 200; ++i) {
        const auto dec = ctrl.update(cfg, in);
        if (dec.requestScaleChange) {
            ++drops;
            simulateDrsAck(in, dec);
        }
        if (dec.diag.cpuBoundHold && dec.diag.pauseReason == edpe::DrsPauseReason::kCpuBoundHold) {
            held = true;
        }
    }
    check(drops == 1u, "CPU-bound diminishing returns must block further drops during hold");
    check(held, "diagnostics must report kCpuBoundHold");
}

void test_ping_pong_backoff() {
    edpe::DrsController ctrl;
    auto cfg = makeBaseConfig();
    auto in = makeBaseInput();
    in.observedScale = 0.75f;

    // Step 1: scale UP from 0.75 -> 0.85
    in.frameDeltaMs = 10.0f;
    bool up1 = false;
    for (int i = 0; i < 300; ++i) {
        const auto dec = ctrl.update(cfg, in);
        if (dec.requestScaleChange && dec.targetScale > in.observedScale) {
            up1 = true;
            simulateDrsAck(in, dec);
            break;
        }
    }
    check(up1, "initial scale up occurs");

    // Step 2: overload within 6 s triggers scale DOWN (0.85 -> 0.75), doubling up-cooldown to 6.0 s.
    in.frameDeltaMs = 19.0f;
    bool down1 = false;
    for (int i = 0; i < 150; ++i) {
        const auto dec = ctrl.update(cfg, in);
        if (dec.requestScaleChange && dec.targetScale < in.observedScale) {
            down1 = true;
            simulateDrsAck(in, dec);
            break;
        }
    }
    check(down1, "reverse down-step triggers ping-pong backoff");

    // Step 3: immediate headroom for 4.0 s must NOT scale up yet (backed off to 6.0 s).
    in.frameDeltaMs = 10.0f;
    for (int i = 0; i < 400; ++i) {
        const auto dec = ctrl.update(cfg, in);
        check(!dec.requestScaleChange, "backed-off up-cooldown blocks rapid re-oscillation at 4s");
    }

    // Step 4: continuing headroom past 6.0 s eventually allows scale up again.
    bool up2 = false;
    for (int i = 0; i < 400; ++i) {
        const auto dec = ctrl.update(cfg, in);
        if (dec.requestScaleChange && dec.targetScale > in.observedScale) {
            up2 = true;
            simulateDrsAck(in, dec);
            break;
        }
    }
    check(up2, "scale up succeeds after ping-pong backoff expires");
}

void test_stand_down_and_external_menu_sync() {
    auto cfg = makeBaseConfig();
    auto in = makeBaseInput();
    in.frameDeltaMs = 25.0f;

    // Disabled
    {
        edpe::DrsController ctrl;
        auto offCfg = cfg;
        offCfg.enabled = false;
        const auto dec = ctrl.update(offCfg, in);
        check(!dec.requestScaleChange && dec.diag.pauseReason == edpe::DrsPauseReason::kDisabled,
            "disabled pauses with kDisabled");
    }
    // Hook inactive
    {
        edpe::DrsController ctrl;
        auto bad = in;
        bad.liveHookActive = false;
        const auto dec = ctrl.update(cfg, bad);
        check(!dec.requestScaleChange && dec.diag.pauseReason == edpe::DrsPauseReason::kHookInactive,
            "inactive hook pauses with kHookInactive");
    }
    // Unsupported backend
    {
        edpe::DrsController ctrl;
        auto bad = in;
        bad.srBackendSupported = false;
        const auto dec = ctrl.update(cfg, bad);
        check(!dec.requestScaleChange && dec.diag.pauseReason == edpe::DrsPauseReason::kUnsupportedBackend,
            "unsupported backend pauses with kUnsupportedBackend");
    }
    // Pause / modal menu
    {
        edpe::DrsController ctrl;
        auto bad = in;
        bad.isPauseOrModalMenu = true;
        const auto dec = ctrl.update(cfg, bad);
        check(!dec.requestScaleChange && dec.diag.pauseReason == edpe::DrsPauseReason::kMenuOrLoading,
            "menu pauses with kMenuOrLoading");
    }
    // Loading hologram
    {
        edpe::DrsController ctrl;
        auto bad = in;
        bad.isLoadingHologram = true;
        const auto dec = ctrl.update(cfg, bad);
        check(!dec.requestScaleChange && dec.diag.pauseReason == edpe::DrsPauseReason::kMenuOrLoading,
            "loading pauses with kMenuOrLoading");
    }
    // Map mode
    {
        edpe::DrsController ctrl;
        auto bad = in;
        bad.isMapMode = true;
        const auto dec = ctrl.update(cfg, bad);
        check(!dec.requestScaleChange && dec.diag.pauseReason == edpe::DrsPauseReason::kMapMode,
            "map mode pauses with kMapMode");
    }
    // Occluded
    {
        edpe::DrsController ctrl;
        auto bad = in;
        bad.isOccluded = true;
        const auto dec = ctrl.update(cfg, bad);
        check(!dec.requestScaleChange && dec.diag.pauseReason == edpe::DrsPauseReason::kOccluded,
            "occluded pauses with kOccluded");
    }
    // No primary scene depth
    {
        edpe::DrsController ctrl;
        auto bad = in;
        bad.hasPrimarySceneDepth = false;
        const auto dec = ctrl.update(cfg, bad);
        check(!dec.requestScaleChange && dec.diag.pauseReason == edpe::DrsPauseReason::kNoScene,
            "missing scene depth pauses with kNoScene");
    }

    // External game_menu change re-anchors cleanly and enforces 3.0 s cooldown.
    {
        edpe::DrsController ctrl;
        auto m = makeBaseInput();
        m.frameDeltaMs = 16.0f;
        (void)ctrl.update(cfg, m);

        m.observedScale = 0.666667f;
        m.observedSource = edpe::RenderScaleSource::kGameMenu;
        ++m.observedSwitchCount;
        m.frameDeltaMs = 25.0f;
        for (int i = 0; i < 80; ++i) { // 2.0 s < 3.0 s cooldown
            const auto dec = ctrl.update(cfg, m);
            check(!dec.requestScaleChange, "external game_menu change enforces 3s cooldown");
        }
    }
}

void test_zero_double_scaling_invariant() {
    edpe::DrsController ctrl;
    auto cfg = makeBaseConfig();
    cfg.minScale = 0.333333f;
    cfg.maxScale = 1.00f;
    auto in = makeBaseInput();
    in.windowW = 2560u;
    in.windowH = 1440u;

    uint32_t transitions = 0u;
    in.frameDeltaMs = 26.0f;
    for (int i = 0; i < 600; ++i) {
        const auto dec = ctrl.update(cfg, in);
        if (dec.requestScaleChange) {
            const auto expected = edpe::computeCobraRenderSize(2560u, 1440u, dec.targetScale);
            check(dec.targetRenderSize == expected,
                "targetRenderSize must always be computed strictly from windowW x windowH");
            simulateDrsAck(in, dec);
            ++transitions;
        }
    }
    in.frameDeltaMs = 9.0f;
    for (int i = 0; i < 1200; ++i) {
        const auto dec = ctrl.update(cfg, in);
        if (dec.requestScaleChange) {
            const auto expected = edpe::computeCobraRenderSize(2560u, 1440u, dec.targetScale);
            check(dec.targetRenderSize == expected,
                "targetRenderSize on scale-up must always be computed strictly from windowW x windowH");
            simulateDrsAck(in, dec);
            ++transitions;
        }
    }
    check(transitions >= 4u, "multi-step down/up sequence exercised multiple transitions");
}

} // namespace

int main() {
    test_target_fps_resolution();
    test_rebuild_spike_immunity();
    test_frame_limiter_sleep_subtraction();
    test_gpu_overload_scale_down_moderate_and_severe();
    test_headroom_scale_up_and_deadband_stability();
    test_cpu_bound_diminishing_returns_lockout();
    test_ping_pong_backoff();
    test_stand_down_and_external_menu_sync();
    test_zero_double_scaling_invariant();

    if (g_failures != 0) {
        std::fprintf(stderr, "drs_controller_test FAILED (%d failures)\n", g_failures);
        return EXIT_FAILURE;
    }
    std::printf("drs_controller_test PASSED (9/9 groups)\n");
    return EXIT_SUCCESS;
}
