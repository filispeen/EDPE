#pragma once

#include <cstdint>

namespace edpe {

// Single relaxed-atomic bitmask guarding hot-path work inside observedDraw*.
// When load(relaxed) == 0, observedDraw* executes one branch directly to forward(...).
enum DrawFeatureBits : uint32_t {
    kDrawFeatNone = 0u,
    kDrawFeatLoadingHolo = 1u << 0,   // Loading-screen hologram observer & dancer replacer
    kDrawFeatViewmodel = 1u << 1,     // Dynamic viewmodel / weapon motion capture
    kDrawFeatStationOpt = 1u << 2,    // station_opt sun/shadow gate, concourse diag, GPU-05 amortizer/probe
    kDrawFeatSkinnedMotion = 1u << 3, // SkinnedMotionTracker clone override
    kDrawFeatHudUiCapture = 1u << 4,  // HUD/UI replay, Pass 52/53 tonemap intercept, draw probe, motion pair, AA blocker
    kDrawFeatDeferredCb0Vp = 1u << 5, // DeferredCb0ViewportJitterScope while projection jitter is active
    kDrawFeatSpaceDust = 1u << 6,     // Opt-in space-dust draw skip (MEM-05; default off)
};

struct DrawFeatureInputs {
    bool structuralStandDown = false;
    bool upscaleActive = false;
    bool fgMotionNeeded = false;
    bool loadingDancerEnabled = false;
    bool loadingDiagEnabled = false;
    bool drsEnabled = false;
    bool frameLimiterEnabled = false;
    bool stationOptActive = false;
    bool skinnedMotionCloneEnabled = false;
    bool motionPairActive = false;
    bool drawProbeActive = false;
    bool hudDrawProbeActive = false;
    bool jitterDebugView = false;
    bool hudDebugView = false;
    bool bloomDither = false;
    bool jitterActive = false;
    bool disableSpaceDust = false;
};

// Pure computation of s_active_draw_features. When structuralStandDown is true,
// all upscaler/CB/scene-inspection bits are cleared to 0 while independent
// station_opt, explicit probes, and loading-dancer replacement retain their own gates.
inline constexpr uint32_t computeActiveDrawFeatures(const DrawFeatureInputs& in) noexcept {
    uint32_t mask = kDrawFeatNone;
    const bool loadingNeeded = in.loadingDancerEnabled ||
        (!in.structuralStandDown &&
         (in.upscaleActive || in.drsEnabled || in.frameLimiterEnabled || in.loadingDiagEnabled));
    if (loadingNeeded) {
        mask |= kDrawFeatLoadingHolo;
    }
    if (!in.structuralStandDown && (in.upscaleActive || in.fgMotionNeeded)) {
        mask |= kDrawFeatViewmodel;
    }
    if (in.stationOptActive) {
        mask |= kDrawFeatStationOpt;
    }
    if (!in.structuralStandDown && (in.upscaleActive || in.fgMotionNeeded) &&
        in.skinnedMotionCloneEnabled) {
        mask |= kDrawFeatSkinnedMotion;
    }
    const bool explicitProbe = in.motionPairActive || in.drawProbeActive;
    const bool hudForRecon = !in.structuralStandDown &&
        (in.upscaleActive || in.jitterDebugView || in.hudDebugView ||
         (in.bloomDither && in.hudDrawProbeActive));
    if (explicitProbe || hudForRecon) {
        mask |= kDrawFeatHudUiCapture;
    }
    if (!in.structuralStandDown && in.jitterActive) {
        mask |= kDrawFeatDeferredCb0Vp;
    }
    if (in.disableSpaceDust) {
        mask |= kDrawFeatSpaceDust;
    }
    return mask;
}

// Timed structural stand-down state machine (CPU-02).
// Triggers stand-down after kTriggerMs of continuous refusal (e.g. incompatible post-chain
// or render-target format blocking upscaling). While stood down, no scene/CB state is
// mutated; one probe is allowed every kProbeIntervalMs for automatic recovery.
class StructuralStandDown {
public:
    static constexpr uint64_t kTriggerMs = 5000u;
    static constexpr uint64_t kProbeIntervalMs = 1500u;

    enum class State : uint8_t {
        kActive = 0,
        kStandDown = 1,
        kProbing = 2,
    };

    void reset() noexcept {
        state_ = State::kActive;
        refusing_ = false;
        refusalStartMs_ = 0u;
        lastProbeMs_ = 0u;
        transitionsToStandDown_ = 0u;
        probesAttempted_ = 0u;
        recoveries_ = 0u;
    }

    State state() const noexcept { return state_; }
    bool isStoodDown() const noexcept { return state_ == State::kStandDown; }
    bool isProbing() const noexcept { return state_ == State::kProbing; }
    uint32_t standDownCount() const noexcept { return transitionsToStandDown_; }
    uint32_t probeCount() const noexcept { return probesAttempted_; }
    uint32_t recoveryCount() const noexcept { return recoveries_; }

    bool shouldAllowInspection(uint64_t nowMs) noexcept {
        if (state_ == State::kActive || state_ == State::kProbing) {
            return true;
        }
        if (nowMs >= lastProbeMs_ && (nowMs - lastProbeMs_) >= kProbeIntervalMs) {
            state_ = State::kProbing;
            lastProbeMs_ = nowMs;
            ++probesAttempted_;
            return true;
        }
        return false;
    }

    void recordOutcome(bool refused, uint64_t nowMs) noexcept {
        if (!refused) {
            if (state_ != State::kActive) {
                ++recoveries_;
            }
            state_ = State::kActive;
            refusing_ = false;
            refusalStartMs_ = 0u;
            return;
        }

        if (state_ == State::kActive) {
            if (!refusing_ || nowMs < refusalStartMs_) {
                refusing_ = true;
                refusalStartMs_ = nowMs;
            } else if ((nowMs - refusalStartMs_) >= kTriggerMs) {
                state_ = State::kStandDown;
                lastProbeMs_ = nowMs;
                ++transitionsToStandDown_;
            }
        } else if (state_ == State::kProbing) {
            state_ = State::kStandDown;
            lastProbeMs_ = nowMs;
        }
    }

private:
    State state_ = State::kActive;
    bool refusing_ = false;
    uint64_t refusalStartMs_ = 0u;
    uint64_t lastProbeMs_ = 0u;
    uint32_t transitionsToStandDown_ = 0u;
    uint32_t probesAttempted_ = 0u;
    uint32_t recoveries_ = 0u;
};

} // namespace edpe
