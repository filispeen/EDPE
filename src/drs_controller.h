#pragma once

#include "render_scale_sync.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <mutex>

namespace edpe {

// ============================================================================
// Pure Dynamic Resolution Scaling (DRS) Controller
// Zero <windows.h> / D3D dependencies for full cross-platform unit testing.
//
// Design constraints grounded in EliteDangerous64.exe build 337764 telemetry:
// 1. Live RebuildRenderTargets costs ~24-29 ms on RTX 3060 (2560x1440), so DRS
//    steps across a discrete scale ladder rather than continuous per-frame
//    micro-adjustments and ignores kDrsPostSwitchSettleFrames after any switch.
// 2. Target FPS always represents rendered (simulation/game) FPS, never
//    Frame Generation interpolated presented FPS.
// 3. FrameLimiter wait time is subtracted from frameDeltaMs so an intentional
//    FPS cap never tricks DRS into misreading idle wait as GPU overload.
// 4. Single source of truth for render size is windowW x windowH via
//    computeCobraRenderSize() — double-scaling is impossible.
// ============================================================================

inline constexpr float kDrsScaleLadder[] = {
    0.333333f, 0.400000f, 0.450000f, 0.500000f, 0.580000f,
    0.666667f, 0.750000f, 0.850000f, 1.000000f
};
inline constexpr size_t kDrsScaleLadderCount = sizeof(kDrsScaleLadder) / sizeof(kDrsScaleLadder[0]);

inline constexpr float    kDrsScaleMin                  = kRenderScaleMin;
inline constexpr float    kDrsScaleMax                  = 1.000000f;
inline constexpr float    kDrsMinTargetFps              = 30.0f;
inline constexpr float    kDrsMaxTargetFps              = 360.0f;
inline constexpr float    kDrsDefaultFallbackFps        = 60.0f;
inline constexpr float    kDrsRungMatchTolerance        = 0.005f;

inline constexpr uint32_t kDrsPostSwitchSettleFrames    = 6u;
inline constexpr float    kDrsMinValidFrameMs           = 0.5f;
inline constexpr float    kDrsMaxValidFrameMs           = 250.0f;
inline constexpr float    kDrsEmaAlphaDown              = 0.20f;
inline constexpr float    kDrsEmaAlphaUp                = 0.10f;
inline constexpr float    kDrsDownTriggerRatio          = 1.05f;
inline constexpr float    kDrsSevereDownTriggerRatio    = 1.35f;
inline constexpr float    kDrsUpTriggerRatio            = 0.80f;
inline constexpr float    kDrsDownSustainSec            = 0.50f;
inline constexpr float    kDrsUpSustainSec              = 2.00f;
inline constexpr float    kDrsBaseDownCooldownSec       = 1.50f;
inline constexpr float    kDrsBaseUpCooldownSec         = 3.00f;
inline constexpr float    kDrsMaxUpCooldownSec          = 10.00f;
inline constexpr float    kDrsExternalChangeCooldownSec = 3.00f;
inline constexpr float    kDrsPingPongWindowSec         = 6.00f;
inline constexpr float    kDrsCpuBoundEvalSec           = 0.50f;
inline constexpr float    kDrsCpuBoundMinGainRatio      = 0.03f;
inline constexpr float    kDrsCpuBoundHoldSec           = 8.00f;

enum class DrsPauseReason : uint8_t {
    kNone               = 0,
    kDisabled           = 1,
    kHookInactive       = 2,
    kUnsupportedBackend = 3,
    kMenuOrLoading      = 4,
    kOccluded           = 5,
    kNoScene            = 6,
    kMapMode            = 7,
    kCpuBoundHold       = 8,
};

inline constexpr const char* drsPauseReasonName(DrsPauseReason r) noexcept {
    switch (r) {
    case DrsPauseReason::kNone:               return "active";
    case DrsPauseReason::kDisabled:           return "disabled";
    case DrsPauseReason::kHookInactive:       return "live scale hook inactive";
    case DrsPauseReason::kUnsupportedBackend: return "requires SR upscaler";
    case DrsPauseReason::kMenuOrLoading:      return "menu or loading";
    case DrsPauseReason::kOccluded:           return "occluded";
    case DrsPauseReason::kNoScene:            return "no primary scene";
    case DrsPauseReason::kMapMode:            return "map mode";
    case DrsPauseReason::kCpuBoundHold:       return "CPU-bound hold";
    default:                                  return "paused";
    }
}

struct DrsConfig {
    bool enabled    = false;
    float targetFps = 0.0f;  // 0 = Auto (refresh/cap-derived rendered FPS), else [30, 360]
    float minScale  = 0.50f; // [0.333333, 1.00]
    float maxScale  = 1.00f; // [minScale, 1.00]
};

inline DrsConfig sanitizeDrsConfig(DrsConfig cfg) noexcept {
    if (!std::isfinite(cfg.targetFps) || cfg.targetFps <= 0.0f) {
        cfg.targetFps = 0.0f;
    } else {
        cfg.targetFps = std::clamp(cfg.targetFps, kDrsMinTargetFps, kDrsMaxTargetFps);
    }
    if (!std::isfinite(cfg.minScale)) {
        cfg.minScale = 0.50f;
    }
    cfg.minScale = std::clamp(cfg.minScale, kDrsScaleMin, kDrsScaleMax);
    if (!std::isfinite(cfg.maxScale)) {
        cfg.maxScale = kDrsScaleMax;
    }
    cfg.maxScale = std::clamp(cfg.maxScale, cfg.minScale, kDrsScaleMax);
    return cfg;
}

// Always returns rendered (pre-FG) FPS, never FG-interpolated presented FPS.
inline float resolveDrsTargetFps(
    float configuredTargetFps,
    float effectiveGameCapFps,
    float displayRefreshHz,
    bool fgActive,
    uint32_t fgMultiplier) noexcept {
    if (std::isfinite(configuredTargetFps) && configuredTargetFps > 0.0f) {
        return std::clamp(configuredTargetFps, kDrsMinTargetFps, kDrsMaxTargetFps);
    }
    if (std::isfinite(effectiveGameCapFps) && effectiveGameCapFps >= kDrsMinTargetFps) {
        return std::clamp(effectiveGameCapFps, kDrsMinTargetFps, kDrsMaxTargetFps);
    }
    if (std::isfinite(displayRefreshHz) && displayRefreshHz >= 48.0f) {
        float baseFps = displayRefreshHz;
        if (fgActive && fgMultiplier >= 2u) {
            baseFps = displayRefreshHz / static_cast<float>(std::clamp(fgMultiplier, 2u, 4u));
        }
        return std::clamp(baseFps, kDrsMinTargetFps, kDrsMaxTargetFps);
    }
    return kDrsDefaultFallbackFps;
}

struct DrsFrameInput {
    float frameDeltaMs             = 0.0f;
    float limiterWaitMs            = 0.0f;
    float observedScale            = 1.0f;
    RenderScaleSource observedSource = RenderScaleSource::kNone;
    uint32_t observedSwitchCount   = 0u;
    uint32_t windowW               = 0u;
    uint32_t windowH               = 0u;
    float effectiveGameCapFps      = 0.0f;
    float displayRefreshHz         = 0.0f;
    bool fgActive                  = false;
    uint32_t fgMultiplier          = 1u;
    bool liveHookActive            = false;
    bool layoutValidated           = false;
    bool srBackendSupported        = false;
    bool hasPrimarySceneDepth      = false;
    bool isPauseOrModalMenu        = false;
    bool isLoadingHologram         = false;
    bool isMapMode                 = false;
    bool isPresentTest             = false;
    bool isOccluded                = false;
};

struct DrsDiagnostics {
    bool active                  = false;
    bool paused                  = true;
    DrsPauseReason pauseReason   = DrsPauseReason::kDisabled;
    float effectiveTargetFps     = kDrsDefaultFallbackFps;
    float budgetMs               = 1000.0f / kDrsDefaultFallbackFps;
    float emaWorkMs              = 0.0f;
    float currentScale           = 1.0f;
    float minScale               = 0.50f;
    float maxScale               = 1.00f;
    bool cpuBoundHold            = false;
    uint32_t switchesDown        = 0u;
    uint32_t switchesUp          = 0u;
};

struct DrsDecision {
    bool requestScaleChange    = false;
    float targetScale          = 1.0f;
    RenderSize targetRenderSize{};
    DrsDiagnostics diag{};
};

class DrsController {
public:
    void reset() noexcept {
        hasEma_ = false;
        emaWorkMs_ = 0.0f;
        settleFramesRemaining_ = 0u;
        overBudgetSec_ = 0.0f;
        underBudgetSec_ = 0.0f;
        downCooldownRemainingSec_ = 0.0f;
        upCooldownRemainingSec_ = 0.0f;
        effectiveUpCooldownSec_ = kDrsBaseUpCooldownSec;
        hasScaledUpOnce_ = false;
        timeSinceLastUpSec_ = 60.0f;
        pendingCpuBoundEval_ = false;
        preDropEmaWorkMs_ = 0.0f;
        cpuBoundEvalElapsedSec_ = 0.0f;
        cpuBoundHoldRemainingSec_ = 0.0f;
        hasObservedSwitchCount_ = false;
        lastObservedSwitchCount_ = 0u;
        awaitingDrsSwitchAck_ = false;
        switchesDown_ = 0u;
        switchesUp_ = 0u;
        lastDiag_ = {};
    }

    void onSwapchainOrFgTransition() noexcept {
        settleFramesRemaining_ = std::max(settleFramesRemaining_, kDrsPostSwitchSettleFrames);
        overBudgetSec_ = 0.0f;
        underBudgetSec_ = 0.0f;
        pendingCpuBoundEval_ = false;
        preDropEmaWorkMs_ = 0.0f;
        cpuBoundEvalElapsedSec_ = 0.0f;
    }

    DrsDiagnostics diagnostics() const noexcept {
        return lastDiag_;
    }

    DrsDecision update(const DrsConfig& rawCfg, const DrsFrameInput& in) noexcept {
        const DrsConfig cfg = sanitizeDrsConfig(rawCfg);
        const float targetFps = resolveDrsTargetFps(
            cfg.targetFps,
            in.effectiveGameCapFps,
            in.displayRefreshHz,
            in.fgActive,
            in.fgMultiplier);
        const float budgetMs = 1000.0f / targetFps;
        const float observedScale = (std::isfinite(in.observedScale) && in.observedScale > 0.0f)
            ? std::clamp(in.observedScale, kDrsScaleMin, kSupersamplingGuardrailMax)
            : 1.0f;

        DrsDecision dec{};
        dec.targetScale = observedScale;
        dec.diag.effectiveTargetFps = targetFps;
        dec.diag.budgetMs = budgetMs;
        dec.diag.emaWorkMs = emaWorkMs_;
        dec.diag.currentScale = observedScale;
        dec.diag.minScale = cfg.minScale;
        dec.diag.maxScale = cfg.maxScale;
        dec.diag.cpuBoundHold = (cpuBoundHoldRemainingSec_ > 0.0f);
        dec.diag.switchesDown = switchesDown_;
        dec.diag.switchesUp = switchesUp_;

        if (!cfg.enabled) {
            reset();
            dec.diag.effectiveTargetFps = targetFps;
            dec.diag.budgetMs = budgetMs;
            dec.diag.currentScale = observedScale;
            dec.diag.minScale = cfg.minScale;
            dec.diag.maxScale = cfg.maxScale;
            dec.diag.active = false;
            dec.diag.paused = true;
            dec.diag.pauseReason = DrsPauseReason::kDisabled;
            lastDiag_ = dec.diag;
            return dec;
        }

        auto softPause = [&](DrsPauseReason reason) noexcept -> DrsDecision {
            overBudgetSec_ = 0.0f;
            underBudgetSec_ = 0.0f;
            settleFramesRemaining_ = std::max(settleFramesRemaining_, 2u);
            dec.diag.active = false;
            dec.diag.paused = true;
            dec.diag.pauseReason = reason;
            lastDiag_ = dec.diag;
            return dec;
        };

        if (!in.liveHookActive || !in.layoutValidated || in.windowW == 0u || in.windowH == 0u) {
            return softPause(DrsPauseReason::kHookInactive);
        }
        if (!in.srBackendSupported) {
            return softPause(DrsPauseReason::kUnsupportedBackend);
        }
        if (in.isPresentTest || in.isOccluded) {
            return softPause(DrsPauseReason::kOccluded);
        }
        if (in.isPauseOrModalMenu || in.isLoadingHologram) {
            return softPause(DrsPauseReason::kMenuOrLoading);
        }
        if (in.isMapMode) {
            return softPause(DrsPauseReason::kMapMode);
        }
        if (!in.hasPrimarySceneDepth) {
            return softPause(DrsPauseReason::kNoScene);
        }

        // Bidirectional sync detection: if the game menu or manual UI switched scale,
        // re-anchor cleanly with a cooldown rather than fighting the user.
        if (!hasObservedSwitchCount_) {
            hasObservedSwitchCount_ = true;
            lastObservedSwitchCount_ = in.observedSwitchCount;
        } else if (in.observedSwitchCount != lastObservedSwitchCount_) {
            lastObservedSwitchCount_ = in.observedSwitchCount;
            if (awaitingDrsSwitchAck_ && in.observedSource == RenderScaleSource::kDrs) {
                awaitingDrsSwitchAck_ = false;
            } else {
                settleFramesRemaining_ = std::max(settleFramesRemaining_, kDrsPostSwitchSettleFrames);
                downCooldownRemainingSec_ = std::max(downCooldownRemainingSec_, kDrsExternalChangeCooldownSec);
                upCooldownRemainingSec_ = std::max(upCooldownRemainingSec_, kDrsExternalChangeCooldownSec);
                overBudgetSec_ = 0.0f;
                underBudgetSec_ = 0.0f;
                pendingCpuBoundEval_ = false;
                preDropEmaWorkMs_ = 0.0f;
                cpuBoundEvalElapsedSec_ = 0.0f;
                awaitingDrsSwitchAck_ = false;
            }
        }

        dec.diag.active = true;
        dec.diag.paused = false;
        dec.diag.pauseReason = DrsPauseReason::kNone;

        // Reject invalid/outlier frame deltas (loading stalls, alt-tab, first frame).
        if (!std::isfinite(in.frameDeltaMs) ||
            in.frameDeltaMs < kDrsMinValidFrameMs ||
            in.frameDeltaMs > kDrsMaxValidFrameMs) {
            dec.diag.emaWorkMs = emaWorkMs_;
            dec.diag.cpuBoundHold = (cpuBoundHoldRemainingSec_ > 0.0f);
            lastDiag_ = dec.diag;
            return dec;
        }

        const float dtSec = in.frameDeltaMs * 0.001f;
        downCooldownRemainingSec_ = std::max(0.0f, downCooldownRemainingSec_ - dtSec);
        upCooldownRemainingSec_ = std::max(0.0f, upCooldownRemainingSec_ - dtSec);
        cpuBoundHoldRemainingSec_ = std::max(0.0f, cpuBoundHoldRemainingSec_ - dtSec);
        timeSinceLastUpSec_ = std::min(60.0f, timeSinceLastUpSec_ + dtSec);

        // Post-switch settle immunity: ignore Cobra's ~25 ms RebuildRenderTargets stall.
        if (settleFramesRemaining_ > 0u) {
            --settleFramesRemaining_;
            dec.diag.emaWorkMs = emaWorkMs_;
            dec.diag.cpuBoundHold = (cpuBoundHoldRemainingSec_ > 0.0f);
            lastDiag_ = dec.diag;
            return dec;
        }

        // Subtract FrameLimiter sleep so intentional pacing never masquerades as GPU load.
        const float waitMs = (std::isfinite(in.limiterWaitMs) && in.limiterWaitMs > 0.0f)
            ? in.limiterWaitMs
            : 0.0f;
        const float workMs = std::max(kDrsMinValidFrameMs, in.frameDeltaMs - waitMs);
        if (!hasEma_) {
            emaWorkMs_ = workMs;
            hasEma_ = true;
        } else {
            const float alpha = (workMs > emaWorkMs_) ? kDrsEmaAlphaDown : kDrsEmaAlphaUp;
            emaWorkMs_ += alpha * (workMs - emaWorkMs_);
        }

        // CPU-bound diminishing-returns check after a scale-down settles.
        if (pendingCpuBoundEval_) {
            cpuBoundEvalElapsedSec_ += dtSec;
            if (cpuBoundEvalElapsedSec_ >= kDrsCpuBoundEvalSec) {
                pendingCpuBoundEval_ = false;
                if (preDropEmaWorkMs_ > 0.0f &&
                    emaWorkMs_ > preDropEmaWorkMs_ * (1.0f - kDrsCpuBoundMinGainRatio)) {
                    cpuBoundHoldRemainingSec_ = kDrsCpuBoundHoldSec;
                }
                preDropEmaWorkMs_ = 0.0f;
                cpuBoundEvalElapsedSec_ = 0.0f;
            }
        }

        // Build active ladder constrained to [cfg.minScale, cfg.maxScale].
        std::array<float, kDrsScaleLadderCount + 2u> ladder{};
        size_t ladderLen = 0u;
        auto pushRung = [&](float v) noexcept {
            if (ladderLen > 0u && std::fabs(v - ladder[ladderLen - 1u]) <= kDrsRungMatchTolerance) {
                return;
            }
            ladder[ladderLen++] = v;
        };
        pushRung(cfg.minScale);
        for (size_t i = 0; i < kDrsScaleLadderCount; ++i) {
            const float r = kDrsScaleLadder[i];
            if (r > cfg.minScale + kDrsRungMatchTolerance &&
                r < cfg.maxScale - kDrsRungMatchTolerance) {
                pushRung(r);
            }
        }
        pushRung(cfg.maxScale);

        // If user tightened [minScale, maxScale] around the current scale, clamp smoothly.
        const bool belowMin = (observedScale < cfg.minScale - kDrsRungMatchTolerance);
        const bool aboveMax = (observedScale > cfg.maxScale + kDrsRungMatchTolerance);
        if ((belowMin || aboveMax) &&
            downCooldownRemainingSec_ <= 0.0f &&
            upCooldownRemainingSec_ <= 0.0f) {
            const float nextScale = belowMin ? cfg.minScale : cfg.maxScale;
            dec.requestScaleChange = true;
            dec.targetScale = nextScale;
            dec.targetRenderSize = computeCobraRenderSize(in.windowW, in.windowH, nextScale);
            settleFramesRemaining_ = kDrsPostSwitchSettleFrames;
            downCooldownRemainingSec_ = kDrsBaseDownCooldownSec;
            upCooldownRemainingSec_ = kDrsBaseDownCooldownSec;
            overBudgetSec_ = 0.0f;
            underBudgetSec_ = 0.0f;
            pendingCpuBoundEval_ = false;
            awaitingDrsSwitchAck_ = true;
            if (belowMin) {
                ++switchesUp_;
            } else {
                ++switchesDown_;
            }
        } else {
            const bool overBudget = (emaWorkMs_ > budgetMs * kDrsDownTriggerRatio);
            const bool underBudget = (emaWorkMs_ < budgetMs * kDrsUpTriggerRatio);
            if (overBudget) {
                overBudgetSec_ += dtSec;
                underBudgetSec_ = 0.0f;
            } else if (underBudget) {
                underBudgetSec_ += dtSec;
                overBudgetSec_ = 0.0f;
            } else {
                overBudgetSec_ = 0.0f;
                underBudgetSec_ = 0.0f;
            }

            if (overBudgetSec_ >= kDrsDownSustainSec && downCooldownRemainingSec_ <= 0.0f) {
                if (cpuBoundHoldRemainingSec_ > 0.0f) {
                    dec.diag.cpuBoundHold = true;
                    dec.diag.pauseReason = DrsPauseReason::kCpuBoundHold;
                } else {
                    size_t lowerIdx = ladderLen;
                    for (size_t i = ladderLen; i > 0u; --i) {
                        if (ladder[i - 1u] < observedScale - kDrsRungMatchTolerance) {
                            lowerIdx = i - 1u;
                            break;
                        }
                    }
                    if (lowerIdx < ladderLen) {
                        const bool severe = (emaWorkMs_ > budgetMs * kDrsSevereDownTriggerRatio);
                        if (severe && lowerIdx > 0u) {
                            --lowerIdx;
                        }
                        const float nextScale = ladder[lowerIdx];
                        if (hasScaledUpOnce_ && timeSinceLastUpSec_ <= kDrsPingPongWindowSec) {
                            effectiveUpCooldownSec_ = std::min(
                                effectiveUpCooldownSec_ * 2.0f,
                                kDrsMaxUpCooldownSec);
                        }
                        pendingCpuBoundEval_ = true;
                        preDropEmaWorkMs_ = emaWorkMs_;
                        cpuBoundEvalElapsedSec_ = 0.0f;

                        dec.requestScaleChange = true;
                        dec.targetScale = nextScale;
                        dec.targetRenderSize = computeCobraRenderSize(in.windowW, in.windowH, nextScale);
                        settleFramesRemaining_ = kDrsPostSwitchSettleFrames;
                        downCooldownRemainingSec_ = kDrsBaseDownCooldownSec;
                        upCooldownRemainingSec_ = std::max(upCooldownRemainingSec_, effectiveUpCooldownSec_);
                        overBudgetSec_ = 0.0f;
                        underBudgetSec_ = 0.0f;
                        awaitingDrsSwitchAck_ = true;
                        ++switchesDown_;
                    }
                }
            } else if (underBudgetSec_ >= kDrsUpSustainSec && upCooldownRemainingSec_ <= 0.0f) {
                size_t higherIdx = ladderLen;
                for (size_t i = 0u; i < ladderLen; ++i) {
                    if (ladder[i] > observedScale + kDrsRungMatchTolerance) {
                        higherIdx = i;
                        break;
                    }
                }
                if (higherIdx < ladderLen) {
                    if (hasScaledUpOnce_ && timeSinceLastUpSec_ > kDrsPingPongWindowSec) {
                        effectiveUpCooldownSec_ = std::max(
                            kDrsBaseUpCooldownSec,
                            effectiveUpCooldownSec_ * 0.5f);
                    }
                    const float nextScale = ladder[higherIdx];
                    dec.requestScaleChange = true;
                    dec.targetScale = nextScale;
                    dec.targetRenderSize = computeCobraRenderSize(in.windowW, in.windowH, nextScale);
                    settleFramesRemaining_ = kDrsPostSwitchSettleFrames;
                    upCooldownRemainingSec_ = effectiveUpCooldownSec_;
                    downCooldownRemainingSec_ = std::max(downCooldownRemainingSec_, 1.0f);
                    overBudgetSec_ = 0.0f;
                    underBudgetSec_ = 0.0f;
                    awaitingDrsSwitchAck_ = true;
                    hasScaledUpOnce_ = true;
                    timeSinceLastUpSec_ = 0.0f;
                    ++switchesUp_;
                }
            }
        }

        dec.diag.emaWorkMs = emaWorkMs_;
        dec.diag.currentScale = dec.requestScaleChange ? dec.targetScale : observedScale;
        dec.diag.cpuBoundHold = (cpuBoundHoldRemainingSec_ > 0.0f);
        dec.diag.switchesDown = switchesDown_;
        dec.diag.switchesUp = switchesUp_;
        lastDiag_ = dec.diag;
        return dec;
    }

private:
    bool hasEma_ = false;
    float emaWorkMs_ = 0.0f;
    uint32_t settleFramesRemaining_ = 0u;
    float overBudgetSec_ = 0.0f;
    float underBudgetSec_ = 0.0f;
    float downCooldownRemainingSec_ = 0.0f;
    float upCooldownRemainingSec_ = 0.0f;
    float effectiveUpCooldownSec_ = kDrsBaseUpCooldownSec;
    bool hasScaledUpOnce_ = false;
    float timeSinceLastUpSec_ = 60.0f;
    bool pendingCpuBoundEval_ = false;
    float preDropEmaWorkMs_ = 0.0f;
    float cpuBoundEvalElapsedSec_ = 0.0f;
    float cpuBoundHoldRemainingSec_ = 0.0f;
    bool hasObservedSwitchCount_ = false;
    uint32_t lastObservedSwitchCount_ = 0u;
    bool awaitingDrsSwitchAck_ = false;
    uint32_t switchesDown_ = 0u;
    uint32_t switchesUp_ = 0u;
    DrsDiagnostics lastDiag_{};
};

class DrsRuntime {
public:
    static DrsRuntime& instance() noexcept {
        static DrsRuntime s_instance;
        return s_instance;
    }

    DrsDecision update(const DrsConfig& cfg, const DrsFrameInput& in) noexcept {
        std::lock_guard<std::mutex> lock(mtx_);
        return controller_.update(cfg, in);
    }

    void onSwapchainOrFgTransition() noexcept {
        std::lock_guard<std::mutex> lock(mtx_);
        controller_.onSwapchainOrFgTransition();
    }

    void reset() noexcept {
        std::lock_guard<std::mutex> lock(mtx_);
        controller_.reset();
    }

    DrsDiagnostics diagnostics() const noexcept {
        std::lock_guard<std::mutex> lock(mtx_);
        return controller_.diagnostics();
    }

private:
    DrsRuntime() = default;
    mutable std::mutex mtx_;
    DrsController controller_{};
};

} // namespace edpe
