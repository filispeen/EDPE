#include "latency_manager.h"
#include "max_frame_latency.h"

namespace edpe {

LatencyManager& LatencyManager::instance() {
    static LatencyManager s_mgr;
    return s_mgr;
}

PacingDecision LatencyManager::arbitrate(const PacingFrameContext& ctx) {
    PacingDecision out{};

    const VrrCapResolution cap = FrameLimiter::computeEffectiveCap(
        ctx.manualGameFpsLimit,
        ctx.vrrAutoCap,
        ctx.displayRefreshHz,
        ctx.presentedViaFgProxy,
        ctx.fgMultiplier,
        ctx.dynamicMfg);

    out.vrrCapActive = cap.vrrCapActive;
    out.vrrPresentedCap = cap.vrrPresentedCap;
    out.dynamicMfgTargetFps = cap.dynamicMfgTargetFps;

    const bool loadingOrMenuStandDown = ctx.standDownOnLoading && ctx.isEliteProcess &&
        (!ctx.hasPrimarySceneDepth || ctx.isPauseOrModalMenu || ctx.isLoadingHologram);

    // 1. Stand-Down Override (Highest Priority): zero sleep, zero CPU cap.
    if (ctx.isPresentTest || ctx.isOccluded || loadingOrMenuStandDown || ctx.lowFpsWatchdogTriggered) {
        out.owner = PacingOwner::StandDown;
        out.standDown = true;
        out.runCpuFrameLimiter = false;
        out.runVendorSleep = false;
        out.suppressStandaloneVendor = true;
        out.suppressPlat03 = ctx.presentedViaFgProxy;
        out.effectiveGameFpsCap = 0.0f;
        return out;
    }

    out.effectiveGameFpsCap = cap.effectiveGameFps;

    // 2. DLSS-G Active: Streamline sl.reflex owns sleep & frameLimitUs.
    if (ctx.presentedViaFgProxy && ctx.activeFgBackend == FrameGenerationBackend::NvidiaDlssG) {
        out.owner = PacingOwner::StreamlineReflex;
        out.standDown = false;
        out.runCpuFrameLimiter = false;
        out.runVendorSleep = false;
        out.suppressStandaloneVendor = true;
        out.suppressPlat03 = true;
        return out;
    }

    // 3. FSR-FG Active: CPU FrameLimiter owns FPS cap (AntiLag2-SDK#3 ignores maxFPS).
    if (ctx.presentedViaFgProxy && ctx.activeFgBackend == FrameGenerationBackend::AmdFsrFg) {
        out.owner = PacingOwner::FsrFgFrameLimiter;
        out.standDown = false;
        out.runCpuFrameLimiter = (cap.effectiveGameFps >= FrameLimiter::kMinTargetFps);
        out.runVendorSleep = false;
        out.suppressStandaloneVendor = true;
        out.suppressPlat03 = true;
        return out;
    }

    // 4. No-FG Active:
    // 4a. Standalone vendor D3D11 low-latency backend (NVAPI Reflex or AMD Anti-Lag 2 DX11).
    if (ctx.requestedLatencyMode > 0 && ctx.vendorBackendAvailable) {
        out.owner = PacingOwner::VendorD3D11Backend;
        out.standDown = false;
        out.runCpuFrameLimiter = false;
        out.runVendorSleep = true;
        out.suppressStandaloneVendor = false;
        out.suppressPlat03 = true;
        return out;
    }

    // 4b. Fallback: PLAT-03 + CPU FrameLimiter.
    out.suppressStandaloneVendor = true;
    out.suppressPlat03 = false;
    out.runVendorSleep = false;
    out.runCpuFrameLimiter = (cap.effectiveGameFps >= FrameLimiter::kMinTargetFps);
    out.owner = out.runCpuFrameLimiter ? PacingOwner::CpuFrameLimiter : PacingOwner::Uncapped;
    return out;
}

PacingDecision LatencyManager::onPostPresent(const PacingFrameContext& ctx, float frameDeltaMs) {
    PacingFrameContext effectiveCtx = ctx;
    if (!ctx.isPresentTest && !ctx.isOccluded) {
        const bool triggered = watchdog_.updateLowFps(frameDeltaMs);
        watchdogTriggered_.store(triggered, std::memory_order_release);
        effectiveCtx.lowFpsWatchdogTriggered = ctx.lowFpsWatchdogTriggered || triggered;
    }

    const PacingDecision dec = arbitrate(effectiveCtx);

    lastOwner_.store(static_cast<uint8_t>(dec.owner), std::memory_order_release);
    lastStandDown_.store(dec.standDown, std::memory_order_release);
    lastVrrCapActive_.store(dec.vrrCapActive, std::memory_order_release);
    lastEffectiveCap_.store(dec.effectiveGameFpsCap, std::memory_order_release);
    lastVrrPresentedCap_.store(dec.vrrPresentedCap, std::memory_order_release);
    lastSuppressPlat03_.store(dec.suppressPlat03, std::memory_order_release);

    MaxFrameLatencyController::instance().setSuppressed(dec.suppressPlat03);

    auto& limiter = FrameLimiter::instance();
    limiter.setStandDown(dec.standDown);
    limiter.setVrrAutoCapActive(dec.vrrCapActive);
    if (!dec.standDown) {
        limiter.configure(dec.effectiveGameFpsCap);
    }

    if (dec.runCpuFrameLimiter && !dec.runVendorSleep) {
        limiter.waitForNextFrame();
    }

    return dec;
}

void LatencyManager::onResizeOrFgTransition() {
    watchdog_.reset();
    watchdogTriggered_.store(false, std::memory_order_release);
    FrameLimiter::instance().reset();
}

PacingDecision LatencyManager::lastDecision() const {
    PacingDecision d{};
    d.owner = static_cast<PacingOwner>(lastOwner_.load(std::memory_order_acquire));
    d.standDown = lastStandDown_.load(std::memory_order_acquire);
    d.vrrCapActive = lastVrrCapActive_.load(std::memory_order_acquire);
    d.effectiveGameFpsCap = lastEffectiveCap_.load(std::memory_order_acquire);
    d.vrrPresentedCap = lastVrrPresentedCap_.load(std::memory_order_acquire);
    d.suppressPlat03 = lastSuppressPlat03_.load(std::memory_order_acquire);
    d.runCpuFrameLimiter = (d.owner == PacingOwner::CpuFrameLimiter || d.owner == PacingOwner::FsrFgFrameLimiter) &&
                           (d.effectiveGameFpsCap >= FrameLimiter::kMinTargetFps);
    d.runVendorSleep = (d.owner == PacingOwner::VendorD3D11Backend);
    d.suppressStandaloneVendor = !d.runVendorSleep;
    return d;
}

} // namespace edpe
