#include "render_scale_sync.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <vector>

namespace {

int g_failures = 0;

void check(bool cond, const char* msg) {
    if (!cond) {
        std::fprintf(stderr, "FAIL: %s\n", msg);
        ++g_failures;
    }
}

bool near(float a, float b, float eps = 1.0e-4f) {
    return std::fabs(a - b) <= eps;
}

void testZeroDoubleScaling() {
    edpe::RenderScaleSync sync;
    constexpr uint32_t kWinW = 2560u;
    constexpr uint32_t kWinH = 1440u;

    // Initial state at 1.0x
    sync.onGameObserved(kWinW, kWinH, 1.0f, 1.0f);
    check(near(sync.activeScale(), 1.0f), "initial activeScale == 1.0");
    check(sync.renderSize().width == 2560u && sync.renderSize().height == 1440u, "initial renderSize 2560x1440");

    // Game menu lowers SSAA: 1.0x -> 0.75x -> 0.50x
    auto ev1 = sync.onGameObserved(kWinW, kWinH, 0.75f, 0.75f);
    check(ev1.changed && ev1.needsTemporalReset, "0.75x change emits reset");
    check(ev1.source == edpe::RenderScaleSource::kGameMenu, "0.75x source is game_menu");
    check(ev1.preset == edpe::RenderScalePreset::kCustom, "0.75x classifies as Custom");
    check(ev1.renderSize.width == 1920u && ev1.renderSize.height == 1080u, "0.75x of 2560x1440 is 1920x1080");

    auto ev2 = sync.onGameObserved(kWinW, kWinH, 0.50f, 0.50f);
    check(ev2.changed && ev2.needsTemporalReset, "0.50x change emits reset");
    check(ev2.preset == edpe::RenderScalePreset::kPerformance, "0.50x classifies as Performance");
    check(ev2.renderSize.width == 1280u && ev2.renderSize.height == 720u, "0.50x of 2560x1440 is 1280x720");

    // Now EDPE requests Quality (0.666667x). MUST compute from 2560x1440 (1706x960),
    // NOT from 1280x720 (853x480)!
    check(sync.requestScale(kWinW, kWinH, 0.666667f, edpe::RenderScaleSource::kEdpeUi), "request Quality accepted");
    float writeScale = 0.0f;
    edpe::RenderScaleSync::TransitionEvent applyEv{};
    check(sync.consumePendingApply(kWinW, kWinH, &writeScale, &applyEv), "consume Quality apply");
    check(near(writeScale, 0.666667f), "writeScale == 0.666667 (not multiplied by 0.5)");
    check(applyEv.renderSize.width == 1706u && applyEv.renderSize.height == 960u,
          "Quality on 2560x1440 is 1706x960 (no double scale)");

    // Ultra Performance (0.333333x) must be computed strictly from 2560x1440 -> 853x479.
    check(sync.requestScale(kWinW, kWinH, 0.333333f, edpe::RenderScaleSource::kDrs), "request UltraPerf accepted");
    check(sync.consumePendingApply(kWinW, kWinH, &writeScale, &applyEv), "consume UltraPerf apply");
    check(applyEv.source == edpe::RenderScaleSource::kDrs, "DRS source preserved");
    check(applyEv.renderSize.width == 853u && applyEv.renderSize.height == 479u,
          "UltraPerf on 2560x1440 is 853x479 (Cobra cvttss2si)");
}

void testBidirectionalSyncAndEchoSuppression() {
    edpe::RenderScaleSync sync;
    sync.onGameObserved(2560u, 1440u, 1.0f, 1.0f);

    // Invalid source rejected
    check(!sync.requestScale(2560u, 1440u, 0.5f, edpe::RenderScaleSource::kGameMenu),
          "requestScale rejects kGameMenu");
    check(!sync.requestScale(2560u, 1440u, 0.5f, edpe::RenderScaleSource::kNone),
          "requestScale rejects kNone");

    // EDPE sets 0.50x
    check(sync.requestScale(2560u, 1440u, 0.50f, edpe::RenderScaleSource::kEdpeUi), "request 0.50x");
    float writeScale = 0.0f;
    edpe::RenderScaleSync::TransitionEvent applyEv{};
    check(sync.consumePendingApply(2560u, 1440u, &writeScale, &applyEv), "consume 0.50x");
    check(sync.echoSuppressActive(), "echo suppression armed after apply");

    // Callback before Cobra updates active scale: no spurious game_menu event
    auto echo1 = sync.onGameObserved(2560u, 1440u, 0.50f, 1.0f);
    check(!echo1.changed, "pending echo does not emit game_menu event");
    check(sync.echoSuppressActive(), "echo suppression stays armed until active matches");

    // Callback after Cobra updates active scale: clears suppression, still no spurious event
    auto echo2 = sync.onGameObserved(2560u, 1440u, 0.50f, 0.50f);
    check(!echo2.changed, "confirmed echo does not emit game_menu event");
    check(!sync.echoSuppressActive(), "echo suppression cleared once active matches");

    // Duplicate EDPE request with same scale is a no-op
    check(!sync.requestScale(2560u, 1440u, 0.50f, edpe::RenderScaleSource::kEdpeUi),
          "duplicate EDPE scale request is no-op");

    // Now user changes scale in game menu during active echo suppression too
    check(sync.requestScale(2560u, 1440u, 0.666667f, edpe::RenderScaleSource::kEdpeUi), "request 0.667x");
    check(sync.consumePendingApply(2560u, 1440u, &writeScale, &applyEv), "consume 0.667x");
    auto userOverride = sync.onGameObserved(2560u, 1440u, 0.85f, 0.50f);
    check(userOverride.changed && userOverride.source == edpe::RenderScaleSource::kGameMenu,
          "genuine game menu change breaks echo suppression");
    check(!sync.echoSuppressActive(), "echo suppression cleared by game menu change");
    check(near(sync.activeScale(), 0.85f), "activeScale synced to 0.85");
    check(sync.syncedPreset() == edpe::RenderScalePreset::kCustom, "0.85 classified as Custom");
}

void testConsecutiveSwitchSequence() {
    const std::vector<float> seq = {
        1.000000f, 0.666667f, 0.500000f, 0.333333f, 0.750000f, 0.580000f,
        0.333333f, 0.850000f, 0.500000f, 1.000000f, 0.333333f, 1.000000f
    };
    struct Res { uint32_t w; uint32_t h; };
    const std::vector<Res> resolutions = {
        { 1920u, 1080u },
        { 2560u, 1440u },
        { 3840u, 2160u },
    };

    for (const auto& res : resolutions) {
        edpe::RenderScaleSync sync;
        sync.onGameObserved(res.w, res.h, seq[0], seq[0]);
        for (size_t i = 1; i < seq.size(); ++i) {
            const float target = seq[i];
            check(sync.requestScale(res.w, res.h, target, edpe::RenderScaleSource::kEdpeUi),
                  "sequence requestScale succeeded");
            float ws = 0.0f;
            edpe::RenderScaleSync::TransitionEvent ev{};
            check(sync.consumePendingApply(res.w, res.h, &ws, &ev), "sequence consume succeeded");
            check(ev.changed && ev.needsTemporalReset, "sequence sets needsTemporalReset");
            const uint32_t expectedW = static_cast<uint32_t>(static_cast<float>(res.w) * target);
            const uint32_t expectedH = static_cast<uint32_t>(static_cast<float>(res.h) * target);
            check(ev.renderSize.width == expectedW && ev.renderSize.height == expectedH,
                  "sequence matches exact Cobra cvttss2si");
            check(edpe::isMainSceneDepthSizeValid(ev.renderSize.width, ev.renderSize.height, res.w, res.h),
                  "isMainSceneDepthSizeValid accepts Cobra truncated size including 0.333333x");
            auto echo = sync.onGameObserved(res.w, res.h, ws, ws);
            check(!echo.changed, "sequence echo suppressed");
        }
    }

    // Specific truncated UltraPerf checks
    const auto p1080 = edpe::computeCobraRenderSize(1920u, 1080u, 0.333333f);
    check(p1080.width == 639u && p1080.height == 359u, "1080p*0.333333 == 639x359");
    check(edpe::isMainSceneDepthSizeValid(639u, 359u, 1920u, 1080u), "639x359 accepted at 1080p");

    const auto p1440 = edpe::computeCobraRenderSize(2560u, 1440u, 0.333333f);
    check(p1440.width == 853u && p1440.height == 479u, "1440p*0.333333 == 853x479");
    check(edpe::isMainSceneDepthSizeValid(853u, 479u, 2560u, 1440u), "853x479 accepted at 1440p");

    const auto p4k = edpe::computeCobraRenderSize(3840u, 2160u, 0.333333f);
    check(p4k.width == 1279u && p4k.height == 719u, "4K*0.333333 == 1279x719");
    check(edpe::isMainSceneDepthSizeValid(1279u, 719u, 3840u, 2160u), "1279x719 accepted at 4K");

    // 25% quarter-res reflection/probe buffers must STILL be rejected!
    check(!edpe::isMainSceneDepthSizeValid(640u, 360u, 2560u, 1440u), "25% probe buffer rejected at 1440p");
    check(!edpe::isMainSceneDepthSizeValid(480u, 270u, 1920u, 1080u), "25% probe buffer rejected at 1080p");
    check(!edpe::isMainSceneDepthSizeValid(1024u, 1024u, 2560u, 1440u), "square cubemap rejected at 1440p");
}

void testInvalidAndExtremeInputs() {
    check(near(edpe::clampRenderScale(std::numeric_limits<float>::quiet_NaN()), 1.0f), "NaN clamps to 1.0");
    check(near(edpe::clampRenderScale(std::numeric_limits<float>::infinity()), 1.0f), "+Inf clamps to 1.0");
    check(near(edpe::clampRenderScale(-std::numeric_limits<float>::infinity()), 1.0f), "-Inf clamps to 1.0");
    check(near(edpe::clampRenderScale(0.0f), 1.0f), "0.0 clamps to 1.0");
    check(near(edpe::clampRenderScale(-1.0f), 1.0f), "-1.0 clamps to 1.0");
    check(near(edpe::clampRenderScale(0.01f), edpe::kRenderScaleMin), "0.01 clamps to min");
    check(near(edpe::clampRenderScale(10.0f), edpe::kRenderScaleMax), "10.0 clamps to max");

    // Small window floor: 640x360 at 0.333333x would be 213x119 -> lifted so >= 256x144
    const auto smallSz = edpe::computeCobraRenderSize(640u, 360u, 0.333333f);
    check(smallSz.width >= edpe::kRenderMinWidth && smallSz.height >= edpe::kRenderMinHeight,
          "small window lifts scale to keep >= 256x144");

    const auto zeroSz = edpe::computeCobraRenderSize(0u, 0u, 0.5f);
    check(zeroSz.width == 0u && zeroSz.height == 0u, "0x0 window returns 0x0");
}

void testSupersamplingGuardrails() {
    using R = edpe::SupersamplingGuardrailReason;
    // Extreme low: 0.25 and 0.49 clamp up to 0.50
    {
        const auto r025 = edpe::evaluateSupersamplingGuardrail(0.25f, 0.25f, 2560u, 1440u, true);
        check(near(r025.safeScale, 0.50f) && r025.clamped && !r025.failOpen && r025.reason == R::kClampedBelowMin,
              "0.25 clamped to 0.50");
        const auto r049 = edpe::evaluateSupersamplingGuardrail(0.49f, 0.49f, 2560u, 1440u, true);
        check(near(r049.safeScale, 0.50f) && r049.clamped && !r049.failOpen && r049.reason == R::kClampedBelowMin,
              "0.49 clamped to 0.50");
    }
    // Boundary accepted values: 0.50 and 2.00
    {
        const auto r050 = edpe::evaluateSupersamplingGuardrail(0.50f, 0.50f, 2560u, 1440u, true);
        check(near(r050.safeScale, 0.50f) && !r050.clamped && !r050.failOpen && r050.reason == R::kOk,
              "0.50 accepted unchanged");
        const auto r200 = edpe::evaluateSupersamplingGuardrail(2.00f, 2.00f, 2560u, 1440u, true);
        check(near(r200.safeScale, 2.00f) && !r200.clamped && !r200.failOpen && r200.reason == R::kOk,
              "2.00 accepted unchanged");
    }
    // Extreme high: 3.00 clamps down to 2.00
    {
        const auto r300 = edpe::evaluateSupersamplingGuardrail(3.00f, 3.00f, 2560u, 1440u, true);
        check(near(r300.safeScale, 2.00f) && r300.clamped && !r300.failOpen && r300.reason == R::kClampedAboveMax,
              "3.00 clamped to 2.00");
    }
    // Anisotropic ratio: fail-open to 1.0
    {
        const auto rAniso = edpe::evaluateSupersamplingGuardrail(0.75f, 1.00f, 2560u, 1440u, true);
        check(near(rAniso.safeScale, 1.0f) && rAniso.clamped && rAniso.failOpen && rAniso.reason == R::kAnisotropicRatio,
              "anisotropic scale fails open to 1.0");
        const auto rSzAniso = edpe::evaluateSupersamplingRatioFromSizes(1920u, 1440u, 2560u, 1440u, true);
        check(near(rSzAniso.safeScale, 1.0f) && rSzAniso.failOpen && rSzAniso.reason == R::kAnisotropicRatio,
              "anisotropic render/output sizes fail open to 1.0");
    }
    // Invalid inputs: NaN, +Inf, -Inf, 0.0, negative, zero dimensions
    {
        const float nan = std::numeric_limits<float>::quiet_NaN();
        const float inf = std::numeric_limits<float>::infinity();
        const float badVals[] = { nan, inf, -inf, 0.0f, -0.5f };
        for (float v : badVals) {
            const auto rOn = edpe::evaluateSupersamplingGuardrail(v, 1.0f, 2560u, 1440u, true);
            const auto rOff = edpe::evaluateSupersamplingGuardrail(v, 1.0f, 2560u, 1440u, false);
            check(near(rOn.safeScale, 1.0f) && rOn.failOpen && rOn.reason == R::kInvalidInput,
                  "invalid scale fails open with guardrails on");
            check(near(rOff.safeScale, 1.0f) && rOff.failOpen && rOff.reason == R::kInvalidInput,
                  "invalid scale fails open even with guardrails off");
        }
        const auto z0 = edpe::evaluateSupersamplingRatioFromSizes(0u, 1440u, 2560u, 1440u, true);
        const auto z1 = edpe::evaluateSupersamplingRatioFromSizes(1280u, 720u, 0u, 1440u, true);
        check(z0.failOpen && z0.reason == R::kInvalidInput && z1.failOpen && z1.reason == R::kInvalidInput,
              "zero dimensions fail open safely");
    }
    // Guardrails disabled: 0.333333 passes through without clamping to 0.50
    {
        const auto rOff = edpe::evaluateSupersamplingGuardrail(0.333333f, 0.333333f, 2560u, 1440u, false);
        check(near(rOff.safeScale, 0.333333f) && !rOff.clamped && !rOff.failOpen && rOff.reason == R::kOk,
              "guardrails disabled preserves 0.333333");
    }
}

} // namespace

int main() {
    testZeroDoubleScaling();
    testBidirectionalSyncAndEchoSuppression();
    testConsecutiveSwitchSequence();
    testInvalidAndExtremeInputs();
    testSupersamplingGuardrails();
    if (g_failures > 0) {
        std::fprintf(stderr, "render_scale_sync_test: %d failure(s)\n", g_failures);
        return 1;
    }
    std::printf("render_scale_sync_test: ALL PASSED\n");
    return 0;
}
