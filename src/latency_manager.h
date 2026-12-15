#pragma once

#include "fg_backend.h"
#include "frame_limiter.h"

#include <atomic>
#include <cstdint>

namespace edpe {

// Triggers when frame deltas stay below 15 FPS (> 66.67 ms) continuously for >= 1000 ms.
class LatencyWatchdog {
public:
    static constexpr float kLowFpsThresholdMs = 1000.0f / 15.0f;
    static constexpr float kSustainedWindowMs = 1000.0f;
    static constexpr float kMaxReasonableDeltaMs = 10000.0f;

    bool updateLowFps(float frameDeltaMs) {
        if (frameDeltaMs > kLowFpsThresholdMs && frameDeltaMs < kMaxReasonableDeltaMs) {
            lowFpsAccumMs_ += frameDeltaMs;
            if (lowFpsAccumMs_ >= kSustainedWindowMs) {
                triggered_ = true;
            }
        } else if (frameDeltaMs > 0.0f && frameDeltaMs <= kLowFpsThresholdMs) {
            lowFpsAccumMs_ = 0.0f;
            triggered_ = false;
        }
        return triggered_;
    }

    void reset() {
        lowFpsAccumMs_ = 0.0f;
        triggered_ = false;
    }

    bool isTriggered() const { return triggered_; }
    float accumulatedMs() const { return lowFpsAccumMs_; }

private:
    float lowFpsAccumMs_ = 0.0f;
    bool triggered_ = false;
};

enum class PacingOwner : uint8_t {
    StandDown = 0,
    StreamlineReflex = 1,
    FsrFgFrameLimiter = 2,
    VendorD3D11Backend = 3,
    CpuFrameLimiter = 4,
    Uncapped = 5,
};

inline const char* pacingOwnerName(PacingOwner owner) {
    switch (owner) {
    case PacingOwner::StandDown:          return "Stand-Down";
    case PacingOwner::StreamlineReflex:   return "Streamline Reflex";
    case PacingOwner::FsrFgFrameLimiter:  return "FSR-FG FrameLimiter";
    case PacingOwner::VendorD3D11Backend: return "Vendor Low-Latency";
    case PacingOwner::CpuFrameLimiter:    return "CPU FrameLimiter";
    case PacingOwner::Uncapped:
    default:                              return "Uncapped";
    }
}

struct PacingFrameContext {
    bool isPresentTest = false;
    bool isOccluded = false;
    bool standDownOnLoading = true;
    bool isEliteProcess = true;
    bool hasPrimarySceneDepth = true;
    bool isPauseOrModalMenu = false;
    bool isLoadingHologram = false;
    bool lowFpsWatchdogTriggered = false;

    bool presentedViaFgProxy = false;
    FrameGenerationBackend activeFgBackend = FrameGenerationBackend::Off;
    uint32_t fgMultiplier = 1;
    bool dynamicMfg = false;

    int requestedLatencyMode = 0; // 0=Off, 1=On, 2=On+Boost
    bool vendorBackendAvailable = false;

    float manualGameFpsLimit = 0.0f;
    bool vrrAutoCap = false;
    float displayRefreshHz = 0.0f;
};

struct PacingDecision {
    PacingOwner owner = PacingOwner::Uncapped;
    bool standDown = false;
    bool runCpuFrameLimiter = false;
    bool runVendorSleep = false;
    bool suppressStandaloneVendor = true;
    bool suppressPlat03 = false;
    bool vrrCapActive = false;
    float vrrPresentedCap = 0.0f;
    float effectiveGameFpsCap = 0.0f;
    float dynamicMfgTargetFps = 0.0f;
};

// Authoritative single-owner pacing arbiter (Invariant #1: Zero Double-Sleep).
class LatencyManager {
public:
    static LatencyManager& instance();

    LatencyManager() = default;
    ~LatencyManager() = default;

    LatencyManager(const LatencyManager&) = delete;
    LatencyManager& operator=(const LatencyManager&) = delete;

    // Pure deterministic state-machine arbitration (testable without GPU/DXGI).
    static PacingDecision arbitrate(const PacingFrameContext& ctx);

    // Runtime post-Present step: updates watchdog, arbitrates, updates PLAT-03 & FrameLimiter,
    // and executes at most ONE sleep owner per frame.
    PacingDecision onPostPresent(const PacingFrameContext& ctx, float frameDeltaMs);

    void onResizeOrFgTransition();
    PacingDecision lastDecision() const;
    bool isWatchdogTriggered() const { return watchdogTriggered_.load(std::memory_order_acquire); }

private:
    LatencyWatchdog watchdog_{};
    std::atomic<bool> watchdogTriggered_{false};
    std::atomic<uint8_t> lastOwner_{static_cast<uint8_t>(PacingOwner::Uncapped)};
    std::atomic<bool> lastStandDown_{false};
    std::atomic<bool> lastVrrCapActive_{false};
    std::atomic<float> lastEffectiveCap_{0.0f};
    std::atomic<float> lastVrrPresentedCap_{0.0f};
    std::atomic<bool> lastSuppressPlat03_{false};
};

} // namespace edpe
