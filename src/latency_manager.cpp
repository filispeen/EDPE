#include "latency_manager.h"
#include "amd_antilag2_backend.h"
#include "config.h"
#include "gpu_vendor.h"
#include "max_frame_latency.h"
#include "nvapi_reflex_backend.h"

#include <d3d11.h>
#include <dxgi.h>
#include <wrl/client.h>

#include <cwchar>
#include <windows.h>

namespace edpe {

void NotifyLatencyInputSample() {
    LatencyManager::instance().notifyInputSample();
}

LatencyManager& LatencyManager::instance() {
    static LatencyManager s_mgr;
    return s_mgr;
}

LatencyManager::~LatencyManager() {
    if (processExiting_.load(std::memory_order_acquire)) {
        return;
    }
    shutdown();
}

bool LatencyManager::initialize(ID3D11Device* d3d11Dev) {
    if (!d3d11Dev) return false;
    if (initialized_.load(std::memory_order_acquire) &&
        initializedDevice_.load(std::memory_order_acquire) == d3d11Dev) {
        return isBackendAvailable();
    }

    GpuVendor vendor = GpuVendor::Unknown;
    {
        Microsoft::WRL::ComPtr<IDXGIDevice> dxgiDev;
        Microsoft::WRL::ComPtr<IDXGIAdapter> adapter;
        if (SUCCEEDED(d3d11Dev->QueryInterface(__uuidof(IDXGIDevice), reinterpret_cast<void**>(dxgiDev.GetAddressOf()))) &&
            dxgiDev &&
            SUCCEEDED(dxgiDev->GetAdapter(&adapter)) &&
            adapter) {
            DXGI_ADAPTER_DESC desc{};
            if (SUCCEEDED(adapter->GetDesc(&desc))) {
                vendor = classifyGpuVendor(desc.VendorId, desc.DeviceId, desc.Description, isRunningUnderWine());
            }
        }
    }

    std::unique_ptr<ILatencyBackend> candidate;
    if (vendor == GpuVendor::Nvidia) {
        candidate = std::make_unique<NvidiaReflexD3D11Backend>();
    } else if (vendor == GpuVendor::Amd) {
        candidate = std::make_unique<AmdAntiLag2D3D11Backend>();
    }

    return initializeWithBackendForTest(std::move(candidate), d3d11Dev);
}

bool LatencyManager::initializeWithBackendForTest(std::unique_ptr<ILatencyBackend> backend, ID3D11Device* d3d11Dev) {
    if (!d3d11Dev) return false;
    shutdown();

    std::lock_guard<std::mutex> lock(lifecycleMutex_);
    processExiting_.store(false, std::memory_order_release);
    shuttingDown_.store(false, std::memory_order_seq_cst);
    initializedDevice_.store(d3d11Dev, std::memory_order_release);
    frameCounter_ = 0;
    activeFrameId_ = 0;
    renderSubmitStarted_ = false;
    presentStartEmitted_ = false;
    publishedFrameId_.store(0, std::memory_order_release);
    lastInputSampledFrameId_.store(0, std::memory_order_release);
    flashBoxPending_.store(false, std::memory_order_release);

    backend_ = std::move(backend);
    bool avail = false;
    if (backend_) {
        detectedKind_.store(backend_->kind(), std::memory_order_release);
        avail = backend_->initialize(d3d11Dev, nullptr);
        if (avail) {
            activeBackendPtr_.store(backend_.get(), std::memory_order_release);
        } else {
            activeBackendPtr_.store(nullptr, std::memory_order_release);
        }
    } else {
        detectedKind_.store(LatencyBackendKind::None, std::memory_order_release);
        activeBackendPtr_.store(nullptr, std::memory_order_release);
    }

    initialized_.store(true, std::memory_order_release);
    return avail;
}

void LatencyManager::waitDrainInFlightMarkers() {
    while (inFlightInputMarkers_.load(std::memory_order_seq_cst) > 0) {
        YieldProcessor();
    }
}

void LatencyManager::shutdown() {
    std::lock_guard<std::mutex> lock(lifecycleMutex_);
    shuttingDown_.store(true, std::memory_order_seq_cst);
    publishedFrameId_.store(0, std::memory_order_release);
    activeBackendPtr_.store(nullptr, std::memory_order_seq_cst);
    externalInputSampleFn_.store(nullptr, std::memory_order_seq_cst);
    waitDrainInFlightMarkers();
    externalInputSampleCtx_.store(nullptr, std::memory_order_release);

    if (backend_) {
        backend_->shutdown();
        backend_.reset();
    }

    initialized_.store(false, std::memory_order_release);
    initializedDevice_.store(nullptr, std::memory_order_release);
    detectedKind_.store(LatencyBackendKind::None, std::memory_order_release);
    activeFrameId_ = 0;
    renderSubmitStarted_ = false;
    presentStartEmitted_ = false;
    flashBoxPending_.store(false, std::memory_order_release);
}

void LatencyManager::onProcessExit() {
    processExiting_.store(true, std::memory_order_seq_cst);
    shuttingDown_.store(true, std::memory_order_seq_cst);
    publishedFrameId_.store(0, std::memory_order_release);
    activeBackendPtr_.store(nullptr, std::memory_order_seq_cst);
    externalInputSampleFn_.store(nullptr, std::memory_order_seq_cst);
    externalInputSampleCtx_.store(nullptr, std::memory_order_release);
    initialized_.store(false, std::memory_order_release);
    initializedDevice_.store(nullptr, std::memory_order_release);
    detectedKind_.store(LatencyBackendKind::None, std::memory_order_release);
    flashBoxPending_.store(false, std::memory_order_release);

    std::unique_lock<std::mutex> lock(lifecycleMutex_, std::try_to_lock);
    if (backend_) {
        backend_->abandonForProcessExit();
    }
}

bool LatencyManager::isBackendAvailable() const {
    inFlightInputMarkers_.fetch_add(1, std::memory_order_seq_cst);
    bool avail = false;
    if (!shuttingDown_.load(std::memory_order_seq_cst)) {
        ILatencyBackend* b = activeBackendPtr_.load(std::memory_order_acquire);
        avail = (b != nullptr && b->isAvailable());
    }
    inFlightInputMarkers_.fetch_sub(1, std::memory_order_release);
    return avail;
}

LatencyBackendKind LatencyManager::backendKind() const {
    return detectedKind_.load(std::memory_order_acquire);
}

const wchar_t* LatencyManager::backendUnavailableReason() const {
    std::lock_guard<std::mutex> lock(lifecycleMutex_);
    if (backend_) {
        return backend_->unavailableReason();
    }
    return L"No supported NVIDIA Reflex or AMD Anti-Lag 2 GPU detected";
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

    // 3. FSR-FG Active: AmdAntiLag2D3D12 owns sleep (maxFPS=0 per AntiLag2-SDK#3),
    //    and CPU FrameLimiter retains FPS-cap ownership.
    if (ctx.presentedViaFgProxy && ctx.activeFgBackend == FrameGenerationBackend::AmdFsrFg) {
        out.owner = PacingOwner::FsrFgFrameLimiter;
        out.standDown = false;
        out.runCpuFrameLimiter = (cap.effectiveGameFps >= FrameLimiter::kMinTargetFps);
        out.runVendorSleep = false;
        out.runFgAntiLag2Dx12Sleep = (ctx.requestedLatencyMode > 0 && ctx.fgAntiLag2Dx12Available);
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

    // 4b. Fallback: PLAT-03 (or Borderless Waitable SwapChain when uncapped) + CPU FrameLimiter.
    // Enforce Invariant #1 (Zero Double-Sleep): never wait on Waitable SwapChain when CpuFrameLimiter sleeps.
    out.suppressStandaloneVendor = true;
    out.runVendorSleep = false;
    out.runCpuFrameLimiter = (cap.effectiveGameFps >= FrameLimiter::kMinTargetFps);
    out.runWaitableSwapChainWait =
        ctx.waitableSwapChainActive && !ctx.presentedViaFgProxy && !out.runCpuFrameLimiter;
    out.suppressPlat03 = ctx.waitableSwapChainActive && !ctx.presentedViaFgProxy;
    out.owner = out.runCpuFrameLimiter ? PacingOwner::CpuFrameLimiter : PacingOwner::Uncapped;
    return out;
}

void LatencyManager::notifyInputSample() {
    inFlightInputMarkers_.fetch_add(1, std::memory_order_seq_cst);
    if (shuttingDown_.load(std::memory_order_seq_cst)) {
        inFlightInputMarkers_.fetch_sub(1, std::memory_order_release);
        return;
    }

    ILatencyBackend* backend = activeBackendPtr_.load(std::memory_order_acquire);
    const uint64_t fid = publishedFrameId_.load(std::memory_order_acquire);
    if (backend && fid != 0 && backend->isAvailable()) {
        uint64_t prev = lastInputSampledFrameId_.load(std::memory_order_acquire);
        while (prev < fid) {
            if (lastInputSampledFrameId_.compare_exchange_weak(
                    prev, fid, std::memory_order_acq_rel, std::memory_order_acquire)) {
                backend->setMarker(LatencyMarker::InputSample, fid);
                break;
            }
        }
    } else if (ExternalInputSampleFn extFn = externalInputSampleFn_.load(std::memory_order_seq_cst)) {
        void* extCtx = externalInputSampleCtx_.load(std::memory_order_acquire);
        extFn(extCtx);
    }

    inFlightInputMarkers_.fetch_sub(1, std::memory_order_release);
}

void LatencyManager::setExternalInputSampleHandler(ExternalInputSampleFn fn, void* ctx) {
    if (!fn) {
        clearExternalInputSampleHandler(false);
        return;
    }
    // Clear fn first, store ctx, then publish fn with release semantics.
    externalInputSampleFn_.store(nullptr, std::memory_order_seq_cst);
    waitDrainInFlightMarkers();
    externalInputSampleCtx_.store(ctx, std::memory_order_release);
    externalInputSampleFn_.store(fn, std::memory_order_release);
}

void LatencyManager::clearExternalInputSampleHandler(bool forProcessExit) {
    externalInputSampleFn_.store(nullptr, std::memory_order_seq_cst);
    if (!forProcessExit) {
        waitDrainInFlightMarkers();
    }
    externalInputSampleCtx_.store(nullptr, std::memory_order_release);
}

void LatencyManager::triggerFlashIndicator() {
    flashBoxPending_.store(true, std::memory_order_release);

    inFlightInputMarkers_.fetch_add(1, std::memory_order_seq_cst);
    if (!shuttingDown_.load(std::memory_order_seq_cst)) {
        ILatencyBackend* backend = activeBackendPtr_.load(std::memory_order_acquire);
        const uint64_t fid = publishedFrameId_.load(std::memory_order_acquire);
        if (backend && fid != 0 && backend->isAvailable()) {
            backend->setMarker(LatencyMarker::TriggerFlash, fid);
        }
    }
    inFlightInputMarkers_.fetch_sub(1, std::memory_order_release);
}

bool LatencyManager::consumeFlashBoxActive() {
    return flashBoxPending_.exchange(false, std::memory_order_acq_rel);
}

void LatencyManager::onRenderSubmitStart() {
    ILatencyBackend* backend = activeBackendPtr_.load(std::memory_order_acquire);
    const uint64_t fid = activeFrameId_;
    if (!backend || fid == 0 || renderSubmitStarted_ || !backend->isAvailable()) {
        return;
    }
    renderSubmitStarted_ = true;
    backend->setMarker(LatencyMarker::SimulationEnd, fid);
    backend->setMarker(LatencyMarker::RenderSubmitStart, fid);
}

void LatencyManager::onPrePresent(bool presentedViaFgProxy, bool isPresentTest) {
    if (presentedViaFgProxy || isPresentTest) {
        return;
    }
    ILatencyBackend* backend = activeBackendPtr_.load(std::memory_order_acquire);
    const uint64_t fid = activeFrameId_;
    if (!backend || fid == 0 || presentStartEmitted_ || !backend->isAvailable()) {
        return;
    }
    if (!renderSubmitStarted_) {
        renderSubmitStarted_ = true;
        backend->setMarker(LatencyMarker::SimulationEnd, fid);
        backend->setMarker(LatencyMarker::RenderSubmitStart, fid);
    }
    presentStartEmitted_ = true;
    backend->setMarker(LatencyMarker::RenderSubmitEnd, fid);
    backend->setMarker(LatencyMarker::PresentStart, fid);
}

PacingDecision LatencyManager::onPostPresent(const PacingFrameContext& ctx, float frameDeltaMs) {
    if (ctx.isPresentTest) {
        return arbitrate(ctx);
    }

    ILatencyBackend* backend = activeBackendPtr_.load(std::memory_order_acquire);

    if (presentStartEmitted_) {
        if (backend && activeFrameId_ != 0 && !ctx.presentedViaFgProxy && backend->isAvailable()) {
            backend->setMarker(LatencyMarker::PresentEnd, activeFrameId_);
        }
        presentStartEmitted_ = false;
    }
    renderSubmitStarted_ = false;

    PacingFrameContext effectiveCtx = ctx;
    const bool loadingOrMenuPre = ctx.standDownOnLoading && ctx.isEliteProcess &&
        (!ctx.hasPrimarySceneDepth || ctx.isPauseOrModalMenu || ctx.isLoadingHologram);
    const VrrCapResolution preCap = FrameLimiter::computeEffectiveCap(
        ctx.manualGameFpsLimit,
        ctx.vrrAutoCap,
        ctx.displayRefreshHz,
        ctx.presentedViaFgProxy,
        ctx.fgMultiplier,
        ctx.dynamicMfg);
    if (ctx.isOccluded || loadingOrMenuPre) {
        watchdog_.reset();
        watchdogTriggered_.store(false, std::memory_order_release);
    } else {
        const bool triggered = watchdog_.updateLowFps(frameDeltaMs, preCap.effectiveGameFps);
        watchdogTriggered_.store(triggered, std::memory_order_release);
        effectiveCtx.lowFpsWatchdogTriggered = ctx.lowFpsWatchdogTriggered || triggered;
    }
    effectiveCtx.vendorBackendAvailable = effectiveCtx.vendorBackendAvailable &&
        (backend != nullptr && backend->isAvailable());

    PacingDecision dec = arbitrate(effectiveCtx);
    lastRequestedMode_.store(effectiveCtx.requestedLatencyMode, std::memory_order_release);

    const uint64_t nextFrameId = ++frameCounter_;
    bool vendorPacedThisFrame = false;

    if (dec.runVendorSleep && backend && backend->isAvailable()) {
        const LatencyMode mode = (effectiveCtx.requestedLatencyMode == 2)
            ? LatencyMode::OnBoost
            : LatencyMode::On;
        backend->configure(mode, dec.effectiveGameFpsCap, /*fgActive=*/false);
        if (backend->isAvailable()) {
            backend->sleep(nextFrameId);
        }
        if (backend->isAvailable()) {
            backend->setMarker(LatencyMarker::SimulationStart, nextFrameId);
            activeFrameId_ = nextFrameId;
            // Publish frameId strictly AFTER Sleep + SimulationStart (release order).
            publishedFrameId_.store(nextFrameId, std::memory_order_release);
            vendorPacedThisFrame = true;
        } else {
            // Backend failed open mid-session: immediately re-arbitrate to fallback!
            activeBackendPtr_.store(nullptr, std::memory_order_release);
            publishedFrameId_.store(0, std::memory_order_release);
            activeFrameId_ = 0;
            effectiveCtx.vendorBackendAvailable = false;
            dec = arbitrate(effectiveCtx);
        }
    } else {
        publishedFrameId_.store(0, std::memory_order_release);
        activeFrameId_ = 0;
        if (backend && backend->isAvailable() && dec.suppressStandaloneVendor) {
            backend->configure(LatencyMode::Off, 0.0f, effectiveCtx.presentedViaFgProxy);
            if (!backend->isAvailable()) {
                activeBackendPtr_.store(nullptr, std::memory_order_release);
            }
        }
    }

    lastOwner_.store(static_cast<uint8_t>(dec.owner), std::memory_order_release);
    lastStandDown_.store(dec.standDown, std::memory_order_release);
    lastVrrCapActive_.store(dec.vrrCapActive, std::memory_order_release);
    lastEffectiveCap_.store(dec.effectiveGameFpsCap, std::memory_order_release);
    lastVrrPresentedCap_.store(dec.vrrPresentedCap, std::memory_order_release);
    lastSuppressPlat03_.store(dec.suppressPlat03, std::memory_order_release);
    lastRunFgAntiLag2Dx12Sleep_.store(dec.runFgAntiLag2Dx12Sleep, std::memory_order_release);
    lastRunWaitableSwapChainWait_.store(dec.runWaitableSwapChainWait, std::memory_order_release);

    MaxFrameLatencyController::instance().setSuppressed(dec.suppressPlat03);

    auto& limiter = FrameLimiter::instance();
    limiter.setStandDown(dec.standDown);
    limiter.setVrrAutoCapActive(dec.vrrCapActive);
    if (!dec.standDown) {
        limiter.configure((dec.runCpuFrameLimiter && !vendorPacedThisFrame) ? dec.effectiveGameFpsCap : 0.0f);
    }

    if (dec.runCpuFrameLimiter && !vendorPacedThisFrame) {
        limiter.waitForNextFrame();
    }

    return dec;
}

void LatencyManager::standDownStandaloneForFg() {
    inFlightInputMarkers_.fetch_add(1, std::memory_order_seq_cst);
    if (!shuttingDown_.load(std::memory_order_seq_cst)) {
        publishedFrameId_.store(0, std::memory_order_release);
        activeFrameId_ = 0;
        ILatencyBackend* backend = activeBackendPtr_.load(std::memory_order_acquire);
        if (backend && backend->isAvailable()) {
            backend->configure(LatencyMode::Off, 0.0f, /*fgActive=*/true);
            if (!backend->isAvailable()) {
                activeBackendPtr_.store(nullptr, std::memory_order_release);
            }
        }
    }
    inFlightInputMarkers_.fetch_sub(1, std::memory_order_release);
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
    d.runFgAntiLag2Dx12Sleep = lastRunFgAntiLag2Dx12Sleep_.load(std::memory_order_acquire);
    d.runWaitableSwapChainWait = lastRunWaitableSwapChainWait_.load(std::memory_order_acquire);
    d.suppressStandaloneVendor = !d.runVendorSleep;
    return d;
}

LatencyTelemetry LatencyManager::queryTelemetry() const {
    LatencyTelemetry tel{};
    tel.activeBackend = detectedKind_.load(std::memory_order_acquire);
    tel.available = false;
    tel.active = false;

    inFlightInputMarkers_.fetch_add(1, std::memory_order_seq_cst);
    if (!shuttingDown_.load(std::memory_order_seq_cst)) {
        ILatencyBackend* b = activeBackendPtr_.load(std::memory_order_acquire);
        if (b && b->isAvailable()) {
            tel = b->queryTelemetry();
        }
    }
    inFlightInputMarkers_.fetch_sub(1, std::memory_order_release);
    return tel;
}

} // namespace edpe
