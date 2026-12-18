#pragma once

#include "fg_backend.h"
#include "frame_limiter.h"
#include "latency_backend.h"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>

struct ID3D11Device;

namespace edpe {

// Free helper safe to call from DirectInput / Win32 input hooks without vendor headers.
void NotifyLatencyInputSample();

// Triggers when frame deltas stay below 15 FPS (> 66.67 ms) continuously for >= 1000 ms
// across at least 3 consecutive frames.
class LatencyWatchdog {
public:
    static constexpr float kLowFpsThresholdMs = 1000.0f / 15.0f;
    static constexpr float kSustainedWindowMs = 1000.0f;
    static constexpr float kMaxReasonableDeltaMs = 10000.0f;
    static constexpr uint32_t kMinConsecutiveLowFrames = 3u;

    bool updateLowFps(float frameDeltaMs, float activeCapFps = 0.0f) {
        float thresholdMs = kLowFpsThresholdMs;
        if (activeCapFps >= FrameLimiter::kMinTargetFps && activeCapFps < 15.0f) {
            thresholdMs = (std::max)(kLowFpsThresholdMs, (1000.0f / activeCapFps) * 1.25f);
        }
        if (frameDeltaMs > thresholdMs && frameDeltaMs < kMaxReasonableDeltaMs) {
            ++consecutiveLowFrames_;
            lowFpsAccumMs_ += frameDeltaMs;
            if (consecutiveLowFrames_ >= kMinConsecutiveLowFrames && lowFpsAccumMs_ >= kSustainedWindowMs) {
                triggered_ = true;
            }
        } else if (frameDeltaMs > 0.0f && frameDeltaMs <= thresholdMs) {
            lowFpsAccumMs_ = 0.0f;
            consecutiveLowFrames_ = 0;
            triggered_ = false;
        }
        return triggered_;
    }

    void reset() {
        lowFpsAccumMs_ = 0.0f;
        consecutiveLowFrames_ = 0;
        triggered_ = false;
    }

    bool isTriggered() const { return triggered_; }
    float accumulatedMs() const { return lowFpsAccumMs_; }

private:
    float lowFpsAccumMs_ = 0.0f;
    uint32_t consecutiveLowFrames_ = 0;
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
    bool fgAntiLag2Dx12Available = false;
    bool waitableSwapChainActive = false;

    float manualGameFpsLimit = 0.0f;
    bool vrrAutoCap = false;
    float displayRefreshHz = 0.0f;
};

struct PacingDecision {
    PacingOwner owner = PacingOwner::Uncapped;
    bool standDown = false;
    bool runCpuFrameLimiter = false;
    bool runVendorSleep = false;
    bool runFgAntiLag2Dx12Sleep = false;
    bool runWaitableSwapChainWait = false;
    bool suppressStandaloneVendor = true;
    bool suppressPlat03 = false;
    bool vrrCapActive = false;
    float vrrPresentedCap = 0.0f;
    float effectiveGameFpsCap = 0.0f;
    float dynamicMfgTargetFps = 0.0f;
};

// Authoritative single-owner pacing arbiter & standalone vendor latency coordinator.
// Guarantees zero double-sleep (Invariant #1) and lock-free off-thread InputSample safety.
class LatencyManager {
public:
    static LatencyManager& instance();

    LatencyManager() = default;
    ~LatencyManager();

    LatencyManager(const LatencyManager&) = delete;
    LatencyManager& operator=(const LatencyManager&) = delete;

    // Pure deterministic state-machine arbitration (testable without GPU/DXGI).
    static PacingDecision arbitrate(const PacingFrameContext& ctx);

    // Initializes vendor backend (NVIDIA Reflex D3D11 or AMD Anti-Lag 2 DX11) for primary D3D11 device.
    bool initialize(ID3D11Device* d3d11Dev);
    void shutdown();
    void onProcessExit();

    // Test hook: injects a custom mock ILatencyBackend and initializes it on d3d11Dev.
    bool initializeWithBackendForTest(std::unique_ptr<ILatencyBackend> backend, ID3D11Device* d3d11Dev);

    bool isInitialized() const { return initialized_.load(std::memory_order_acquire); }
    bool isBackendAvailable() const;
    LatencyBackendKind backendKind() const;
    const wchar_t* backendUnavailableReason() const;

    // Runtime marker & pacing lifecycle:
    void onRenderSubmitStart();
    void onPrePresent(bool presentedViaFgProxy, bool isPresentTest);
    PacingDecision onPostPresent(const PacingFrameContext& ctx, float frameDeltaMs);

    // Lock-free off-thread input marker (deduplicated once per published frameId).
    void notifyInputSample();

    // Registers an FG-coupled external lock-free input marker handler (e.g. Streamline PCL
    // eInputSample) invoked when standalone D3D11 backend is inactive. Never locks a mutex
    // on the input thread; clearing waits for any in-flight input marker call to drain.
    using ExternalInputSampleFn = void(*)(void*);
    void setExternalInputSampleHandler(ExternalInputSampleFn fn, void* ctx);
    void clearExternalInputSampleHandler(bool forProcessExit = false);

    // DEV=1 Reflex Flash Indicator trigger (WM_LBUTTONDOWN) and 1-frame UI draw latch.
    void triggerFlashIndicator();
    bool consumeFlashBoxActive();

    // Immediately stands down any active standalone D3D11 backend (e.g. Anti-Lag 2 DX11)
    // before an FG-coupled D3D12 backend (Anti-Lag 2 DX12 / Streamline Reflex) activates.
    void standDownStandaloneForFg();

    void onResizeOrFgTransition();
    PacingDecision lastDecision() const;
    LatencyTelemetry queryTelemetry() const;
    bool isWatchdogTriggered() const { return watchdogTriggered_.load(std::memory_order_acquire); }

private:
    void waitDrainInFlightMarkers();

    mutable std::mutex lifecycleMutex_;
    std::atomic<ID3D11Device*> initializedDevice_{nullptr};
    std::unique_ptr<ILatencyBackend> backend_;
    std::atomic<ILatencyBackend*> activeBackendPtr_{nullptr};
    std::atomic<bool> initialized_{false};
    std::atomic<bool> shuttingDown_{false};
    std::atomic<bool> processExiting_{false};
    mutable std::atomic<uint32_t> inFlightInputMarkers_{0};
    std::atomic<LatencyBackendKind> detectedKind_{LatencyBackendKind::None};

    LatencyWatchdog watchdog_{};
    std::atomic<bool> watchdogTriggered_{false};

    uint64_t frameCounter_ = 0;
    uint64_t activeFrameId_ = 0;
    bool renderSubmitStarted_ = false;
    bool presentStartEmitted_ = false;

    std::atomic<uint64_t> publishedFrameId_{0};
    std::atomic<uint64_t> lastInputSampledFrameId_{0};
    std::atomic<ExternalInputSampleFn> externalInputSampleFn_{nullptr};
    std::atomic<void*> externalInputSampleCtx_{nullptr};
    std::atomic<bool> flashBoxPending_{false};

    std::atomic<uint8_t> lastOwner_{static_cast<uint8_t>(PacingOwner::Uncapped)};
    std::atomic<bool> lastStandDown_{false};
    std::atomic<bool> lastVrrCapActive_{false};
    std::atomic<float> lastEffectiveCap_{0.0f};
    std::atomic<float> lastVrrPresentedCap_{0.0f};
    std::atomic<bool> lastSuppressPlat03_{false};
    std::atomic<bool> lastRunFgAntiLag2Dx12Sleep_{false};
    std::atomic<bool> lastRunWaitableSwapChainWait_{false};
    std::atomic<int> lastRequestedMode_{0};
};

} // namespace edpe
