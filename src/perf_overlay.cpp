#include "perf_overlay.h"
#include "gpu_vendor.h"
#include "upscaler_backend.h"
#include "d3d11_proxy.h"
#include "fg_integration.h"
#include "frame_limiter.h"
#include "latency_manager.h"
#include "max_frame_latency.h"
#include "context_census.h"
#include "ngx_context.h"
#include "config.h"
#include "profiler.h"
#include "ui.h"
#include "log.h"

#include <imgui.h>
#include <imgui_internal.h>
#include <wrl/client.h>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cfloat>
#include <cstdio>
#include <windows.h>

namespace edpe {

PerfTracker& PerfTracker::instance() {
    static PerfTracker s_tracker;
    return s_tracker;
}

PerfTracker::PerfTracker() {
    QueryPerformanceFrequency(&perfFreq_);
    initNvml();
}

PerfTracker::~PerfTracker() {
    shutdown();
}

void PerfTracker::shutdown() {
    AcquireSRWLockExclusive(&nvmlLock_);
    nvmlRunning_.store(false, std::memory_order_release);
    ReleaseSRWLockExclusive(&nvmlLock_);
    WakeAllConditionVariable(&nvmlCv_);
    if (nvmlWorkerThread_.joinable()) {
        nvmlWorkerThread_.join();
    }
    if (nvmlModule_) {
        auto nvmlShutdown = reinterpret_cast<NvmlShutdown_t>(GetProcAddress(nvmlModule_, "nvmlShutdown"));
        if (nvmlShutdown) {
            nvmlShutdown();
        }
        FreeLibrary(nvmlModule_);
        nvmlModule_ = nullptr;
    }
    nvmlAvailable_ = false;
    nvmlDevice_ = nullptr;
    nvmlGetUtil_ = nullptr;
    nvmlGetMem_ = nullptr;
    abFrameWindow_.reset();
    resetAdapterCache();
}

void PerfTracker::resetAdapterCache() {
    cachedAdapter3_.Reset();
    cachedSwapChain_ = nullptr;
    adapter3Unavailable_ = false;
    nonLocalUnavailable_ = false;
    gpuInfoCached_ = false;
    telemetry_.vramUsedBytes = 0;
    telemetry_.vramBudgetBytes = 0;
    telemetry_.vramBudgetAvailable = false;
    telemetry_.sharedVramUsedBytes = 0;
    telemetry_.sharedVramAvailable = false;
}

void PerfTracker::initNvml() {
    if (nvmlModule_) return;
    nvmlModule_ = LoadLibraryW(L"nvml.dll");
    if (!nvmlModule_) return;

    auto nvmlInit = reinterpret_cast<NvmlInit_t>(GetProcAddress(nvmlModule_, "nvmlInit_v2"));
    auto nvmlGetHandle = reinterpret_cast<NvmlGetHandle_t>(GetProcAddress(nvmlModule_, "nvmlDeviceGetHandleByIndex_v2"));
    nvmlGetUtil_ = reinterpret_cast<NvmlGetUtil_t>(GetProcAddress(nvmlModule_, "nvmlDeviceGetUtilizationRates"));
    nvmlGetMem_ = reinterpret_cast<NvmlGetMem_t>(GetProcAddress(nvmlModule_, "nvmlDeviceGetMemoryInfo"));

    if (nvmlInit && nvmlGetHandle && nvmlGetUtil_ && nvmlInit() == 0) {
        if (nvmlGetHandle(0, &nvmlDevice_) == 0) {
            nvmlAvailable_ = true;
            nvmlRunning_.store(true, std::memory_order_relaxed);
            nvmlWorkerThread_ = std::thread([this]() {
                while (true) {
                    AcquireSRWLockExclusive(&nvmlLock_);
                    if (nvmlRunning_.load(std::memory_order_acquire)) {
                        SleepConditionVariableSRW(&nvmlCv_, &nvmlLock_, 500, 0);
                    }
                    const bool keepRunning = nvmlRunning_.load(std::memory_order_acquire);
                    ReleaseSRWLockExclusive(&nvmlLock_);
                    if (!keepRunning) break;
                    NvmlUtil_t util{};
                    if (nvmlGetUtil_ && nvmlDevice_ && nvmlGetUtil_(nvmlDevice_, &util) == 0) {
                        cachedGpuUsage_.store(util.gpu, std::memory_order_relaxed);
                    }
                }
            });
            EdpeLog(L"EDPE: NVML hardware telemetry initialized successfully");
        }
    }
}

void PerfTracker::onPresentStart(IDXGISwapChain* swapChain) {
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);

    if (lastPresentStart_.QuadPart > 0 && perfFreq_.QuadPart > 0) {
        const double deltaMs = static_cast<double>(now.QuadPart - lastPresentStart_.QuadPart) * 1000.0 / static_cast<double>(perfFreq_.QuadPart);
        if (deltaMs >= 1.5) {
            lastPresentStart_ = now;
            if (deltaMs < 1000.0) {
                telemetry_.totalFrametimeMs = static_cast<float>(deltaMs);
                pacingRing_.push(telemetry_.totalFrametimeMs);
                const auto& abCfg = Config::instance();
                if (abCfg.isDevModeEnabled() || abCfg.isProfilerEnabled()) {
                    abFrameWindow_.push(telemetry_.totalFrametimeMs);
                } else if (abFrameWindow_.count() > 0u) {
                    abFrameWindow_.reset();
                }
                smoothedFrametimeMs_ = (smoothedFrametimeMs_ > 0.0f)
                    ? (smoothedFrametimeMs_ * 0.90f + telemetry_.totalFrametimeMs * 0.10f)
                    : telemetry_.totalFrametimeMs;
                telemetry_.fps = (smoothedFrametimeMs_ > 0.0f) ? (1000.0f / smoothedFrametimeMs_) : 0.0f;
            }
        }
    } else {
        lastPresentStart_ = now;
    }
    currentPresentStart_ = now;

    // Retrieve active upscaler timing
    auto& upscaler = UpscalerManager::instance();
    if (upscaler.isReconstructionActive()) {
        const auto& diag = upscaler.getDiagnostics();
        telemetry_.upscalerFrametimeMs = diag.gpuTimeMs;
    } else {
        telemetry_.upscalerFrametimeMs = 0.0f;
    }

    // Populate output resolution once up front; refresh periodically in updateTelemetry().
    UINT effW = 0, effH = 0;
    ContextCensusGetReconOutputSize(&effW, &effH);
    if (effW > 0 && effH > 0) {
        cachedOutputWidth_ = effW;
        cachedOutputHeight_ = effH;
    } else if (swapChain && (cachedOutputWidth_ == 0 || cachedOutputHeight_ == 0)) {
        DXGI_SWAP_CHAIN_DESC scDesc{};
        if (SUCCEEDED(swapChain->GetDesc(&scDesc))) {
            cachedOutputWidth_ = scDesc.BufferDesc.Width;
            cachedOutputHeight_ = scDesc.BufferDesc.Height;
        }
    }
    const UINT outW = cachedOutputWidth_;
    const UINT outH = cachedOutputHeight_;

    // Game frametime is time spent by game engine before upscaler / composite
    telemetry_.gameFrametimeMs = (std::max)(0.0f, telemetry_.totalFrametimeMs - telemetry_.upscalerFrametimeMs);

    FrametimeSample sample;
    sample.gameMs = telemetry_.gameFrametimeMs;
    sample.upscalerMs = telemetry_.upscalerFrametimeMs;
    sample.totalMs = telemetry_.totalFrametimeMs;
    frametimeHistory_[historyIndex_] = sample;
    historyIndex_ = (historyIndex_ + 1) % kFrametimeHistorySize;
    if (historyCount_ < kFrametimeHistorySize) {
        historyCount_++;
    }

    const auto& cfg = Config::instance();
    const bool menuOpen = UiMenuVisible();
    const bool uiOrStatsNeeded = cfg.showPerfOverlay || menuOpen || cfg.isProfilerEnabled() || cfg.isCaptureOverlayInComparisonEnabled();
    upscaler.setTelemetryVisibility(uiOrStatsNeeded, menuOpen);
    edpe::FgRuntime::instance().setTelemetryTimingEnabled(uiOrStatsNeeded);
    if (!uiOrStatsNeeded) {
        return;
    }

    UINT sceneW = 0, sceneH = 0;
    ContextCensusGetSceneRenderSize(&sceneW, &sceneH);
    if (!sceneW || !sceneH) {
        sceneW = outW;
        sceneH = outH;
    }
    telemetry_.renderWidth = sceneW;
    telemetry_.renderHeight = sceneH;
    telemetry_.outputWidth = outW;
    telemetry_.outputHeight = outH;

    // Rate-limit hardware telemetry to ~4 times per second (250 ms) BEFORE updating cached display strings
    if (perfFreq_.QuadPart > 0) {
        const double elapsedSinceUpdateMs = static_cast<double>(now.QuadPart - lastTelemetryUpdate_.QuadPart) * 1000.0 / static_cast<double>(perfFreq_.QuadPart);
        if (lastTelemetryUpdate_.QuadPart == 0 || elapsedSinceUpdateMs >= 250.0) {
            updateTelemetry(swapChain);
            telemetry_.outputWidth = cachedOutputWidth_;
            telemetry_.outputHeight = cachedOutputHeight_;
            lastTelemetryUpdate_ = now;
        }
    }

    // Rate-limit display telemetry & profiler updates to 66.67 ms (15 Hz / 15 FPS) using high-resolution steady_clock
    const auto nowTime = std::chrono::steady_clock::now();
    const double elapsedCacheMs = (lastCacheUpdate_.time_since_epoch().count() == 0)
        ? 1000.0
        : std::chrono::duration<double, std::milli>(nowTime - lastCacheUpdate_).count();

    if (elapsedCacheMs >= 66.67) {
        updateCachedStats();
        lastCacheUpdate_ = nowTime;
    }
}

void PerfTracker::onPresentEnd() {
    QueryPerformanceCounter(&lastPresentEnd_);
}

FrameWindowSummary PerfTracker::takeAbFrameWindowSummary() noexcept {
    return abFrameWindow_.computeAndReset();
}

void PerfTracker::resetAbFrameWindow() noexcept {
    abFrameWindow_.reset();
}

void PerfTracker::refreshVramSnapshot(IDXGISwapChain* swapChain) {
    if (!swapChain) return;
    if (perfFreq_.QuadPart <= 0) {
        QueryPerformanceFrequency(&perfFreq_);
    }
    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    const double elapsedMs = (perfFreq_.QuadPart > 0)
        ? (static_cast<double>(now.QuadPart - lastTelemetryUpdate_.QuadPart) * 1000.0 /
           static_cast<double>(perfFreq_.QuadPart))
        : 1000.0;
    if (swapChain != cachedSwapChain_ || lastTelemetryUpdate_.QuadPart == 0 || elapsedMs >= 250.0) {
        updateTelemetry(swapChain);
        lastTelemetryUpdate_ = now;
    }
}

float PerfTracker::calculateOnePercentLow() const {
    if (historyCount_ < 5) {
        return telemetry_.fps;
    }

    std::array<float, kFrametimeHistorySize> times{};
    size_t validCount = 0;
    const size_t count = historyCount_;
    const size_t startIndex = (count < kFrametimeHistorySize) ? 0 : historyIndex_;

    for (size_t i = 0; i < count; ++i) {
        const float t = frametimeHistory_[(startIndex + i) % kFrametimeHistorySize].totalMs;
        if (t > 0.5f && t < 1000.0f) {
            times[validCount++] = t;
        }
    }

    if (validCount < 5) {
        return telemetry_.fps;
    }

    // Number of slowest samples in top 1% (at least 1 sample)
    const size_t numSlowest = (std::max)(size_t(1), static_cast<size_t>(std::ceil(validCount * 0.01f)));

    // Partition so the first `numSlowest` elements are the largest (worst) frametimes in descending order
    std::nth_element(times.begin(), times.begin() + (numSlowest - 1), times.begin() + validCount, std::greater<float>());

    // Compute the average of the slowest 1% frametimes (1% Low Average) to stabilize spikes
    float sumSlowestMs = 0.0f;
    for (size_t i = 0; i < numSlowest; ++i) {
        sumSlowestMs += times[i];
    }
    const float avgSlowestMs = sumSlowestMs / static_cast<float>(numSlowest);
    if (avgSlowestMs <= 0.001f) {
        return telemetry_.fps;
    }

    const float oneLow = 1000.0f / avgSlowestMs;
    return (telemetry_.fps > 0.0f) ? (std::min)(telemetry_.fps, oneLow) : oneLow;
}

void PerfTracker::updateCachedStats() {
    cachedStats_.fps = telemetry_.fps;
    cachedStats_.onePercentLowFps = calculateOnePercentLow();
    cachedStats_.gameFrametimeMs = telemetry_.gameFrametimeMs;
    cachedStats_.upscalerFrametimeMs = telemetry_.upscalerFrametimeMs;
    cachedStats_.totalFrametimeMs = telemetry_.totalFrametimeMs;
    cachedStats_.renderWidth = telemetry_.renderWidth;
    cachedStats_.renderHeight = telemetry_.renderHeight;
    cachedStats_.outputWidth = telemetry_.outputWidth;
    cachedStats_.outputHeight = telemetry_.outputHeight;
    cachedStats_.gpuName = telemetry_.gpuName;
    cachedStats_.gpuUsagePct = telemetry_.gpuUsagePct;
    cachedStats_.gpuLoadAvailable = telemetry_.gpuLoadAvailable;
    cachedStats_.vramUsedBytes = telemetry_.vramUsedBytes;
    cachedStats_.vramTotalBytes = telemetry_.vramTotalBytes;
    cachedStats_.vramBudgetBytes = telemetry_.vramBudgetBytes;
    cachedStats_.vramBudgetAvailable = telemetry_.vramBudgetAvailable;
    cachedStats_.cpuUsagePct = telemetry_.cpuUsagePct;
    cachedStats_.cpuLoadAvailable = telemetry_.cpuLoadAvailable;
    cachedStats_.ramUsedBytes = telemetry_.ramUsedBytes;
    cachedStats_.ramTotalBytes = telemetry_.ramTotalBytes;
    cachedStats_.ramUsagePct = telemetry_.ramUsagePct;
    cachedStats_.ramAvailable = telemetry_.ramAvailable;

    // Pre-format all telemetry strings at 15 Hz / 66.67 ms for zero per-frame UI formatting overhead
    snprintf(cachedStats_.fpsLine, sizeof(cachedStats_.fpsLine),
        "FPS: %5.1f | 1%% Low: %5.1f FPS", cachedStats_.fps, cachedStats_.onePercentLowFps);
    snprintf(cachedStats_.fpsNumLine, sizeof(cachedStats_.fpsNumLine), "%5.1f", cachedStats_.fps);
    snprintf(cachedStats_.lowFpsLine, sizeof(cachedStats_.lowFpsLine), "%5.1f FPS", cachedStats_.onePercentLowFps);

    const auto pm = pacingRing_.compute(cachedStats_.fps);
    cachedStats_.zeroPointOnePercentLowFps = pm.zeroPointOnePercentLowFps;
    cachedStats_.p99FrametimeMs = pm.p99FrametimeMs;
    cachedStats_.jitterMs = pm.jitterMs;
    cachedStats_.hasPacingMetrics = pm.valid;
    if (pm.valid) {
        formatPacingDetailLine(
            cachedStats_.pacingDetailLine, sizeof(cachedStats_.pacingDetailLine),
            pm.zeroPointOnePercentLowFps, pm.p99FrametimeMs, pm.jitterMs);
    } else {
        cachedStats_.pacingDetailLine[0] = '\0';
    }

    const auto scInfo = GetObservedSwapChainPresentInfo();
    const auto plat03 = MaxFrameLatencyController::instance().diagnostics();
    const auto pDec = LatencyManager::instance().lastDecision();
    const auto latTel = LatencyManager::instance().queryTelemetry();

    const auto flStats = FrameLimiter::instance().getStats();
    const float effectiveCapFps = (!pDec.standDown && pDec.effectiveGameFpsCap >= FrameLimiter::kMinTargetFps)
        ? pDec.effectiveGameFpsCap
        : ((flStats.enabled && !flStats.standDown) ? flStats.targetFps : 0.0f);
    cachedStats_.fpsLimitActive = (effectiveCapFps >= FrameLimiter::kMinTargetFps);
    const float refTarget = (effectiveCapFps > 0.0f)
        ? (std::min)(60.0f, effectiveCapFps)
        : 60.0f;

    const float avgFrameMs = (cachedStats_.fps > 0.1f) ? (1000.0f / cachedStats_.fps) : 0.0f;
    const float lowFrameMs = (cachedStats_.onePercentLowFps > 0.1f) ? (1000.0f / cachedStats_.onePercentLowFps) : 0.0f;
    const float lowDeltaMs = lowFrameMs - avgFrameMs;

    if (cachedStats_.onePercentLowFps < refTarget * 0.50f ||
        (cachedStats_.fps > 10.0f && cachedStats_.onePercentLowFps < cachedStats_.fps * 0.55f && lowDeltaMs > 6.0f)) {
        cachedStats_.statusSeverity = 2;
        snprintf(cachedStats_.statusBadge, sizeof(cachedStats_.statusBadge), "Stutter");
    } else if (cachedStats_.onePercentLowFps < refTarget * 0.90f ||
               (cachedStats_.fps > 10.0f && cachedStats_.onePercentLowFps < cachedStats_.fps * 0.80f && lowDeltaMs > 4.0f)) {
        cachedStats_.statusSeverity = 1;
        snprintf(cachedStats_.statusBadge, sizeof(cachedStats_.statusBadge), "Dip");
    } else {
        cachedStats_.statusSeverity = 0;
        snprintf(cachedStats_.statusBadge, sizeof(cachedStats_.statusBadge), "Smooth");
    }

    const auto fgTel = FgRuntime::instance().telemetry();
    cachedStats_.fgActive = fgTel.active;
    cachedStats_.fgPaused = fgTel.active && fgTel.pausedForMenu;
    if (fgTel.active) {
        const uint32_t presentedMult = (fgTel.presentedFramesThisCycle > 0)
                                           ? fgTel.presentedFramesThisCycle
                                           : (1u + fgTel.generatedFramesThisCycle);
        const bool interpOnly = !fgTel.pausedForMenu && fgTel.generatedFramesThisCycle > 0 &&
                                presentedMult == fgTel.generatedFramesThisCycle;
        const float presented = (!fgTel.pausedForMenu && fgTel.generatedFramesThisCycle > 0)
                                    ? cachedStats_.fps * static_cast<float>(presentedMult)
                                    : cachedStats_.fps;
        if (fgTel.pausedForMenu) {
            snprintf(cachedStats_.fgPresentedFpsLine, sizeof(cachedStats_.fgPresentedFpsLine),
                "Presented FPS (+FG): %5.1f (Paused)", presented);
        } else {
            snprintf(cachedStats_.fgPresentedFpsLine, sizeof(cachedStats_.fgPresentedFpsLine),
                interpOnly ? "Presented FPS (+FG): %5.1f (x%u interp)"
                           : "Presented FPS (+FG): %5.1f (x%u)",
                presented, presentedMult);
        }
        char fgNameBuf[32]{};
        if (fgTel.activeBackend == FrameGenerationBackend::NvidiaDlssG) {
            snprintf(fgNameBuf, sizeof(fgNameBuf), "NVIDIA DLSS-G [%s]",
                     dlssgPresetLetter(sanitizeDlssgPreset(static_cast<int>(fgTel.dlssgPreset))));
        } else if (fgTel.activeBackend == FrameGenerationBackend::AmdFsrFg) {
            snprintf(fgNameBuf, sizeof(fgNameBuf), "AMD FSR FG");
        } else {
            snprintf(fgNameBuf, sizeof(fgNameBuf), "Off");
        }
        const char* fgName = fgNameBuf;
        if (fgTel.pausedForMenu) {
            snprintf(cachedStats_.fgInfoLine, sizeof(cachedStats_.fgInfoLine), "%s (Paused/Menu)", fgName);
        } else {
            snprintf(cachedStats_.fgInfoLine, sizeof(cachedStats_.fgInfoLine),
                interpOnly ? "%s (x%u interp | Copy %4.2f ms)" : "%s (x%u | Copy %4.2f ms)",
                fgName, presentedMult, fgTel.d3d12CopyMs);
        }
    } else {
        cachedStats_.fgPresentedFpsLine[0] = '\0';
        snprintf(cachedStats_.fgInfoLine, sizeof(cachedStats_.fgInfoLine), "Off");
    }

    if (flStats.enabled && !flStats.standDown) {
        const bool isInteger = std::fabs(flStats.targetFps - std::round(flStats.targetFps)) < 0.05f;
        if (flStats.lastFrameOverrun) {
            if (isInteger) {
                snprintf(cachedStats_.fpsLimitInfoLine, sizeof(cachedStats_.fpsLimitInfoLine),
                    "%.0f FPS (Async | Below target)", flStats.targetFps);
            } else {
                snprintf(cachedStats_.fpsLimitInfoLine, sizeof(cachedStats_.fpsLimitInfoLine),
                    "%.1f FPS (Async | Below target)", flStats.targetFps);
            }
        } else {
            if (isInteger) {
                snprintf(cachedStats_.fpsLimitInfoLine, sizeof(cachedStats_.fpsLimitInfoLine),
                    "%.0f FPS (Async | Wait %5.2f ms)", flStats.targetFps, flStats.lastWaitMs);
            } else {
                snprintf(cachedStats_.fpsLimitInfoLine, sizeof(cachedStats_.fpsLimitInfoLine),
                    "%.1f FPS (Async | Wait %5.2f ms)", flStats.targetFps, flStats.lastWaitMs);
            }
        }
    } else if (effectiveCapFps >= FrameLimiter::kMinTargetFps) {
        const bool isInteger = std::fabs(effectiveCapFps - std::round(effectiveCapFps)) < 0.05f;
        const char* ownerTag = (pDec.owner == PacingOwner::VendorD3D11Backend &&
                                latTel.activeBackend == LatencyBackendKind::AmdAntiLag2D3D11)
            ? "Anti-Lag 2"
            : "Reflex";
        if (isInteger) {
            snprintf(cachedStats_.fpsLimitInfoLine, sizeof(cachedStats_.fpsLimitInfoLine),
                "%.0f FPS (%s)", effectiveCapFps, ownerTag);
        } else {
            snprintf(cachedStats_.fpsLimitInfoLine, sizeof(cachedStats_.fpsLimitInfoLine),
                "%.1f FPS (%s)", effectiveCapFps, ownerTag);
        }
    } else {
        cachedStats_.fpsLimitInfoLine[0] = '\0';
    }

    const char* presentChip = (fgTel.active && !fgTel.pausedForMenu)
        ? "D3D12 Flip"
        : ((scInfo.flipUpgraded || scInfo.nativeFlipModel)
            ? (scInfo.exclusiveFullscreen ? "Flip (FS)" : "Flip/MPO")
            : "BitBlt");
    char chipBuf[96]{};
    int pos = snprintf(chipBuf, sizeof(chipBuf), "%s", presentChip);
    if (pos > 0 && static_cast<size_t>(pos) < sizeof(chipBuf)) {
        if (fgTel.active && fgTel.activeBackend == FrameGenerationBackend::NvidiaDlssG) {
            pos += snprintf(chipBuf + pos, sizeof(chipBuf) - static_cast<size_t>(pos),
                Config::instance().frameGenReflexBoost ? " | Reflex+Boost" : " | Reflex");
        } else if (fgTel.active && fgTel.activeBackend == FrameGenerationBackend::AmdFsrFg &&
                   fgTel.amdAntiLag2Dx12Active) {
            pos += snprintf(chipBuf + pos, sizeof(chipBuf) - static_cast<size_t>(pos), " | Anti-Lag 2 (DX12)");
        } else if (fgTel.active && fgTel.intelXeLLActive) {
            pos += snprintf(chipBuf + pos, sizeof(chipBuf) - static_cast<size_t>(pos), " | XeLL (DX12)");
        } else if (latTel.active) {
            const char* latTag = "LowLat";
            if (latTel.activeBackend == LatencyBackendKind::NvidiaReflexD3D11) {
                latTag = (latTel.activeMode == LatencyMode::OnBoost) ? "Reflex+Boost" : "Reflex";
            } else if (latTel.activeBackend == LatencyBackendKind::AmdAntiLag2D3D11) {
                latTag = "Anti-Lag 2";
            } else if (latTel.activeBackend == LatencyBackendKind::AmdAntiLag2D3D12) {
                latTag = "Anti-Lag 2 (DX12)";
            } else if (latTel.activeBackend == LatencyBackendKind::IntelXeLLD3D12) {
                latTag = "XeLL (DX12)";
            }
            pos += snprintf(chipBuf + pos, sizeof(chipBuf) - static_cast<size_t>(pos), " | %s", latTag);
        }
    }
    if (pos > 0 && static_cast<size_t>(pos) < sizeof(chipBuf) && plat03.active) {
        pos += snprintf(chipBuf + pos, sizeof(chipBuf) - static_cast<size_t>(pos),
            " | MaxLat=%u", plat03.appliedLatency);
    }
    if (pos > 0 && static_cast<size_t>(pos) < sizeof(chipBuf)) {
        if (pDec.standDown) {
            snprintf(chipBuf + pos, sizeof(chipBuf) - static_cast<size_t>(pos), " | Stand-Down");
        } else if (pDec.vrrCapActive) {
            snprintf(chipBuf + pos, sizeof(chipBuf) - static_cast<size_t>(pos),
                " | VRR %.0f", pDec.vrrPresentedCap);
        }
    }
    snprintf(cachedStats_.latencyChipLine, sizeof(cachedStats_.latencyChipLine), "%s", chipBuf);
    cachedStats_.hasLatencyChip = (cachedStats_.latencyChipLine[0] != '\0');

    LatencyTelemetry effectiveLatTel = latTel;
    if (!effectiveLatTel.hasDriverTimingBreakdown &&
        (pDec.owner == PacingOwner::StreamlineReflex ||
         (fgTel.active && fgTel.activeBackend == FrameGenerationBackend::NvidiaDlssG))) {
        const LatencyTelemetry slTel = FgRuntime::instance().streamlineLatencyTelemetry();
        if (slTel.hasDriverTimingBreakdown) {
            effectiveLatTel = slTel;
        }
    }
    if (!effectiveLatTel.hasDriverTimingBreakdown && fgTel.active && fgTel.intelXeLLActive) {
        const LatencyTelemetry xlTel = FgRuntime::instance().intelXeLLTelemetry();
        if (xlTel.hasDriverTimingBreakdown) {
            effectiveLatTel = xlTel;
        }
    }

    if (effectiveLatTel.hasDriverTimingBreakdown) {
        cachedStats_.hasDriverLatencyLine = true;
        formatDriverLatencyLine(
            cachedStats_.driverLatencyLine, sizeof(cachedStats_.driverLatencyLine),
            effectiveLatTel.simulationMs, effectiveLatTel.driverQueueMs, effectiveLatTel.gpuRenderMs);
    } else {
        cachedStats_.hasDriverLatencyLine = false;
        cachedStats_.driverLatencyLine[0] = '\0';
    }

    snprintf(cachedStats_.gameFtLine, sizeof(cachedStats_.gameFtLine),
        "%6.2f ms", cachedStats_.gameFrametimeMs);

    auto& upscaler = UpscalerManager::instance();
    UpscalerBackend shownBackend = upscaler.getBackend();
    bool upscalerActive = upscaler.isReconstructionActive();
    const float upscalerMs = (upscalerActive && cachedStats_.upscalerFrametimeMs > 0.0f) ? cachedStats_.upscalerFrametimeMs : 0.0f;
    snprintf(cachedStats_.upscalerFtLine, sizeof(cachedStats_.upscalerFtLine),
        "%6.2f ms", upscalerMs);

    snprintf(cachedStats_.totalFtLine, sizeof(cachedStats_.totalFtLine),
        "%6.2f ms", cachedStats_.totalFrametimeMs);

    uint32_t rW = cachedStats_.renderWidth;
    uint32_t rH = cachedStats_.renderHeight;
    const uint32_t oW = cachedStats_.outputWidth;
    const uint32_t oH = cachedStats_.outputHeight;
    if ((rW == 0 || rH == 0) && (oW > 0 && oH > 0)) {
        rW = oW;
        rH = oH;
    }
    const float scalePct = (oW > 0) ? (100.0f * static_cast<float>(rW) / static_cast<float>(oW)) : 100.0f;
    const bool isSr = (rW < oW || rH < oH);

    if (upscalerActive) {
        const bool isAmd = (shownBackend == UpscalerBackend::AmdFsr);
        const bool isTaa = (shownBackend == UpscalerBackend::Taa);
        const bool isBasicTaa = (shownBackend == UpscalerBackend::BasicTaa);
        const bool isDitto = (shownBackend == UpscalerBackend::DittoSr);
        const bool isIntel = (shownBackend == UpscalerBackend::IntelXess);
        if (isTaa) {
            snprintf(cachedStats_.upscalerInfoLine, sizeof(cachedStats_.upscalerInfoLine), "Modded TAA (%.1f%%)", scalePct);
        } else if (isBasicTaa) {
            snprintf(cachedStats_.upscalerInfoLine, sizeof(cachedStats_.upscalerInfoLine), "TAA (%.1f%%)", scalePct);
        } else if (isDitto) {
            snprintf(cachedStats_.upscalerInfoLine, sizeof(cachedStats_.upscalerInfoLine), "DittoSR %s (%.1f%%)",
                isSr ? "SR" : "Native AA", scalePct);
        } else if (isIntel) {
            const std::string provider = upscaler.describeIntelProvider();
            snprintf(cachedStats_.upscalerInfoLine, sizeof(cachedStats_.upscalerInfoLine), "Intel %s %s (%.1f%%)",
                provider.c_str(), isSr ? "SR" : "Native AA", scalePct);
        } else if (isAmd) {
            const std::string provider = upscaler.describeAmdProvider();
            snprintf(cachedStats_.upscalerInfoLine, sizeof(cachedStats_.upscalerInfoLine), "AMD %s %s (%.1f%%)",
                provider.c_str(), isSr ? "SR" : "Native AA", scalePct);
        } else {
            snprintf(cachedStats_.upscalerInfoLine, sizeof(cachedStats_.upscalerInfoLine), "%s (%.1f%%)",
                isSr ? "NVIDIA DLSS" : "NVIDIA DLAA", scalePct);
        }
    } else {
        snprintf(cachedStats_.upscalerInfoLine, sizeof(cachedStats_.upscalerInfoLine), "Native (100.0%%)");
    }

    char gpuNameUtf8[128]{};
    WideCharToMultiByte(CP_UTF8, 0, cachedStats_.gpuName.c_str(), -1, gpuNameUtf8, sizeof(gpuNameUtf8), nullptr, nullptr);
    const char* gpuDisplayName = gpuNameUtf8[0] ? gpuNameUtf8 : "Direct3D 11 Adapter";
    if (cachedStats_.gpuLoadAvailable) {
        snprintf(cachedStats_.gpuLine, sizeof(cachedStats_.gpuLine), "%s (%3u%%)", gpuDisplayName,
                 std::min(100u, cachedStats_.gpuUsagePct));
    } else {
        snprintf(cachedStats_.gpuLine, sizeof(cachedStats_.gpuLine), "%s ( N/A)", gpuDisplayName);
    }

    if (cachedStats_.vramTotalBytes > 0) {
        const double usedGb = static_cast<double>(cachedStats_.vramUsedBytes) / (1024.0 * 1024.0 * 1024.0);
        const double totalGb = static_cast<double>(cachedStats_.vramTotalBytes) / (1024.0 * 1024.0 * 1024.0);
        const unsigned pct = std::min(100u, static_cast<unsigned>(100.0 * static_cast<double>(cachedStats_.vramUsedBytes) / static_cast<double>(cachedStats_.vramTotalBytes)));
        cachedStats_.vramUsagePct = pct;
        snprintf(cachedStats_.vramLine, sizeof(cachedStats_.vramLine), "%5.2f / %5.2f GB (%3u%%)", usedGb, totalGb, pct);
    } else if (cachedStats_.vramUsedBytes > 0) {
        const double usedMb = static_cast<double>(cachedStats_.vramUsedBytes) / (1024.0 * 1024.0);
        cachedStats_.vramUsagePct = 0;
        snprintf(cachedStats_.vramLine, sizeof(cachedStats_.vramLine), "%6.1f MB", usedMb);
    } else {
        cachedStats_.vramUsagePct = 0;
        snprintf(cachedStats_.vramLine, sizeof(cachedStats_.vramLine), "N/A");
    }

    if (cachedStats_.cpuLoadAvailable) {
        snprintf(cachedStats_.cpuLine, sizeof(cachedStats_.cpuLine), "%3u%%", std::min(100u, cachedStats_.cpuUsagePct));
    } else {
        snprintf(cachedStats_.cpuLine, sizeof(cachedStats_.cpuLine), " N/A");
    }

    if (cachedStats_.ramAvailable && cachedStats_.ramTotalBytes > 0) {
        const double usedGb = static_cast<double>(cachedStats_.ramUsedBytes) / (1024.0 * 1024.0 * 1024.0);
        const double totalGb = static_cast<double>(cachedStats_.ramTotalBytes) / (1024.0 * 1024.0 * 1024.0);
        snprintf(cachedStats_.ramLine, sizeof(cachedStats_.ramLine), "%4.1f / %4.1f GB (%3u%%)",
                 usedGb, totalGb, std::min(100u, cachedStats_.ramUsagePct));
    } else {
        snprintf(cachedStats_.ramLine, sizeof(cachedStats_.ramLine), "N/A");
    }

    snprintf(cachedStats_.resLine, sizeof(cachedStats_.resLine),
        "Resolution: Scene %ux%u -> Output %ux%u (%.1f%%)", rW, rH, oW, oH, scalePct);

    const bool backend_active = (shownBackend != UpscalerBackend::None);
    const bool nvidia_active = (shownBackend == UpscalerBackend::NvidiaDlss);
    const bool amd_active = (shownBackend == UpscalerBackend::AmdFsr);
    const bool taa_active = (shownBackend == UpscalerBackend::Taa);
    const bool basic_taa_active = (shownBackend == UpscalerBackend::BasicTaa);
    const bool ditto_active = (shownBackend == UpscalerBackend::DittoSr);
    const bool intel_active = (shownBackend == UpscalerBackend::IntelXess);
    const uint32_t dsvBinds = ContextCensusGetDsvBinds();
    const bool isReconActive = nvidia_active ? edpe::NgxContext::has_evaluated()
                                            : (upscaler.isReconstructionActive() && upscaler.hasEvaluated());

    if (backend_active) {
        const char* backendName = (taa_active || basic_taa_active || ditto_active) ? "Native D3D11"
            : (amd_active ? "AMD" : (intel_active ? "Intel" : "NVIDIA"));
        char amdTech[96]{};
        if (amd_active) {
            const std::string provider = upscaler.describeAmdProvider();
            snprintf(amdTech, sizeof(amdTech), "%s %s", provider.c_str(), isSr ? "Super Resolution" : "Native AA");
        }
        char intelTech[96]{};
        if (intel_active) {
            const std::string provider = upscaler.describeIntelProvider();
            snprintf(intelTech, sizeof(intelTech), "%s %s", provider.c_str(), isSr ? "Super Resolution" : "Native AA");
        }
        const char* techName = taa_active
            ? (isSr ? "Modded TAA Super Resolution" : "Modded TAA Native AA")
            : (basic_taa_active
                ? (isSr ? "TAA Super Resolution" : "TAA Native AA")
                : (ditto_active
                    ? (isSr ? "DittoSR Super Resolution" : "DittoSR Native AA")
                    : (intel_active
                        ? intelTech
                        : (amd_active ? amdTech
                                      : (isSr ? "DLSS Super Resolution" : "DLAA")))));
        if (isReconActive) {
            cachedStats_.reconStatusKind = ReconStatusKind::Active;
            snprintf(cachedStats_.reconStatusLine, sizeof(cachedStats_.reconStatusLine),
                "Reconstruction: %s %s Active", backendName, techName);
        } else {
            const auto& diag = upscaler.getDiagnostics();
            if (diag.didRun && !diag.success) {
                cachedStats_.reconStatusKind = ReconStatusKind::FallbackError;
                snprintf(cachedStats_.reconStatusLine, sizeof(cachedStats_.reconStatusLine),
                    "Reconstruction: %s %s (Fallback / Error)", backendName, techName);
            } else if (dsvBinds == 0) {
                cachedStats_.reconStatusKind = ReconStatusKind::NoDepth;
                snprintf(cachedStats_.reconStatusLine, sizeof(cachedStats_.reconStatusLine),
                    "Reconstruction: %s %s (Initialized, no depth found)", backendName, techName);
            } else {
                cachedStats_.reconStatusKind = ReconStatusKind::Standby;
                snprintf(cachedStats_.reconStatusLine, sizeof(cachedStats_.reconStatusLine),
                    "Reconstruction: %s %s (Standby)", backendName, techName);
            }
        }
    } else {
        cachedStats_.reconStatusKind = ReconStatusKind::Inactive;
        snprintf(cachedStats_.reconStatusLine, sizeof(cachedStats_.reconStatusLine),
            "Reconstruction: Inactive (Scene %ux%u -> Output %ux%u)", rW, rH, oW, oH);
    }

    if (Profiler::instance().isEnabled()) {
        auto& prof = Profiler::instance();
        profilerDisplay_.mapMs = prof.getAvgMs(ProfileZone::MapUnmap);
        profilerDisplay_.omMs = prof.getAvgMs(ProfileZone::OMSetRenderTargets);
        profilerDisplay_.deltaMs = prof.getAvgMs(ProfileZone::CameraDeltaCopy);
        profilerDisplay_.drawMs = prof.getAvgMs(ProfileZone::DrawProbe);
        profilerDisplay_.upscaleMs = prof.getAvgMs(ProfileZone::TemporalUpscale);
        const float measuredSum = profilerDisplay_.mapMs + profilerDisplay_.omMs + profilerDisplay_.deltaMs + profilerDisplay_.drawMs;
        profilerDisplay_.unaccountedMs = (std::max)(0.0f, cachedStats_.gameFrametimeMs - measuredSum);

        profilerDisplay_.gpuDepthCopyMs = prof.getGpuAvgMs(GpuProfileZone::DepthCopy);
        profilerDisplay_.gpuMotionMs = prof.getGpuAvgMs(GpuProfileZone::MotionPass);
        profilerDisplay_.gpuResidualFlowMs = prof.getGpuAvgMs(GpuProfileZone::ResidualFlow);
        profilerDisplay_.gpuColorPrepMs = prof.getGpuAvgMs(GpuProfileZone::ColorPrep);
        profilerDisplay_.gpuUpscaleEvalMs = prof.getGpuAvgMs(GpuProfileZone::UpscaleEval);
        profilerDisplay_.gpuUiCompositeMs = prof.getGpuAvgMs(GpuProfileZone::UiComposite);
        profilerDisplay_.gpuHudBloomMs = prof.getGpuAvgMs(GpuProfileZone::HudBloom);
        profilerDisplay_.gpuWeaponMs = prof.getGpuAvgMs(GpuProfileZone::WeaponMotion);
        profilerDisplay_.gpuEmissiveMs = prof.getGpuAvgMs(GpuProfileZone::EmissiveCopy);
        profilerDisplay_.gpuVisorDivMs = prof.getGpuAvgMs(GpuProfileZone::VisorDivert);
        profilerDisplay_.gpuVisorTmMs = prof.getGpuAvgMs(GpuProfileZone::VisorTonemap);
        profilerDisplay_.gpuFgDilateMs = prof.getGpuAvgMs(GpuProfileZone::FgDilate);
        profilerDisplay_.gpuTaaPreMs = prof.getGpuAvgMs(GpuProfileZone::TaaPrepass);
        profilerDisplay_.gpuTaaDivMs = prof.getGpuAvgMs(GpuProfileZone::TaaPatchDiv);
        profilerDisplay_.gpuTaaResMs = prof.getGpuAvgMs(GpuProfileZone::TaaResolve);
        profilerDisplay_.gpuTaaPostMs = prof.getGpuAvgMs(GpuProfileZone::TaaPostBlit);
        profilerDisplay_.gpuRFlowPyrMs = prof.getGpuAvgMs(GpuProfileZone::RFlowPyr);
        profilerDisplay_.gpuRFlowSrchMs = prof.getGpuAvgMs(GpuProfileZone::RFlowSearch);
        profilerDisplay_.gpuRFlowAppMs = prof.getGpuAvgMs(GpuProfileZone::RFlowApply);
        profilerDisplay_.gpuEdpeTotalMs =
            profilerDisplay_.gpuDepthCopyMs + profilerDisplay_.gpuWeaponMs + profilerDisplay_.gpuMotionMs +
            profilerDisplay_.gpuResidualFlowMs +
            profilerDisplay_.gpuColorPrepMs + profilerDisplay_.gpuUpscaleEvalMs +
            profilerDisplay_.gpuUiCompositeMs + profilerDisplay_.gpuHudBloomMs +
            profilerDisplay_.gpuEmissiveMs + profilerDisplay_.gpuVisorDivMs +
            profilerDisplay_.gpuVisorTmMs + profilerDisplay_.gpuFgDilateMs;
        profilerDisplay_.directColorActive = prof.isDirectColorActive();
    }
}

void PerfTracker::updateTelemetry(IDXGISwapChain* swapChain) {
    if (!swapChain) return;

    UINT effW = 0, effH = 0;
    ContextCensusGetReconOutputSize(&effW, &effH);
    if (effW > 0 && effH > 0) {
        cachedOutputWidth_ = effW;
        cachedOutputHeight_ = effH;
    } else {
        DXGI_SWAP_CHAIN_DESC scDesc{};
        if (SUCCEEDED(swapChain->GetDesc(&scDesc))) {
            cachedOutputWidth_ = scDesc.BufferDesc.Width;
            cachedOutputHeight_ = scDesc.BufferDesc.Height;
        }
    }

    if (swapChain != cachedSwapChain_) {
        resetAdapterCache();
        cachedSwapChain_ = swapChain;
    }

    // 1. Static GPU adapter information & cached IDXGIAdapter3 acquisition
    if (!gpuInfoCached_ || (!cachedAdapter3_ && !adapter3Unavailable_)) {
        Microsoft::WRL::ComPtr<ID3D11Device> device;
        Microsoft::WRL::ComPtr<IDXGIDevice> dxgiDevice;
        Microsoft::WRL::ComPtr<IDXGIAdapter> adapter;
        if (SUCCEEDED(swapChain->GetDevice(IID_PPV_ARGS(&device))) &&
            SUCCEEDED(device.As(&dxgiDevice)) &&
            SUCCEEDED(dxgiDevice->GetAdapter(&adapter))) {
            if (!gpuInfoCached_) {
                DXGI_ADAPTER_DESC desc{};
                if (SUCCEEDED(adapter->GetDesc(&desc))) {
                    telemetry_.gpuName = desc.Description;
                    telemetry_.vramTotalBytes = desc.DedicatedVideoMemory;
                    gpuInfoCached_ = true;
                }
            }
            if (!cachedAdapter3_ && !adapter3Unavailable_) {
                if (FAILED(adapter.As(&cachedAdapter3_)) || !cachedAdapter3_) {
                    cachedAdapter3_.Reset();
                    adapter3Unavailable_ = true;
                }
            }
        } else if (!cachedAdapter3_) {
            adapter3Unavailable_ = true;
        }
    }

    // 2. Video Memory (VRAM) Usage via cached IDXGIAdapter3
    if (cachedAdapter3_ && !adapter3Unavailable_) {
        DXGI_QUERY_VIDEO_MEMORY_INFO memInfo{};
        HRESULT vramHr = E_FAIL;
        {
            edpe::ScopedInternalVramQueryGuard internalVramGuard;
            vramHr = cachedAdapter3_->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &memInfo);
        }
        if (SUCCEEDED(vramHr)) {
            telemetry_.vramUsedBytes = memInfo.CurrentUsage;
            // Under Wine/DXVK without VK_EXT_memory_budget, Budget is reported as
            // DedicatedVideoMemory (synthetic); treat it as unavailable rather than misleading.
            const bool syntheticWineBudget =
                isRunningUnderWine() &&
                telemetry_.vramTotalBytes > 0 &&
                memInfo.Budget >= telemetry_.vramTotalBytes;
            if (syntheticWineBudget || memInfo.Budget == 0) {
                telemetry_.vramBudgetBytes = 0;
                telemetry_.vramBudgetAvailable = false;
            } else {
                telemetry_.vramBudgetBytes = memInfo.Budget;
                telemetry_.vramBudgetAvailable = true;
            }
            if (!nonLocalUnavailable_) {
                DXGI_QUERY_VIDEO_MEMORY_INFO nonLocalInfo{};
                HRESULT nonLocalHr = E_FAIL;
                {
                    edpe::ScopedInternalVramQueryGuard internalVramGuard;
                    nonLocalHr = cachedAdapter3_->QueryVideoMemoryInfo(
                        0, DXGI_MEMORY_SEGMENT_GROUP_NON_LOCAL, &nonLocalInfo);
                }
                if (SUCCEEDED(nonLocalHr)) {
                    telemetry_.sharedVramUsedBytes = nonLocalInfo.CurrentUsage;
                    telemetry_.sharedVramAvailable = true;
                } else {
                    nonLocalUnavailable_ = true;
                    telemetry_.sharedVramUsedBytes = 0;
                    telemetry_.sharedVramAvailable = false;
                }
            }
        } else {
            // Latch unavailability so older DXVK/Wine builds do not re-query every tick.
            cachedAdapter3_.Reset();
            adapter3Unavailable_ = true;
            telemetry_.vramUsedBytes = 0;
            telemetry_.vramBudgetBytes = 0;
            telemetry_.vramBudgetAvailable = false;
            telemetry_.sharedVramUsedBytes = 0;
            telemetry_.sharedVramAvailable = false;
        }
    }

    // 3. GPU Utilization Percentage (%)
    if (nvmlAvailable_ && nvmlDevice_) {
        telemetry_.gpuUsagePct = cachedGpuUsage_.load(std::memory_order_relaxed);
        telemetry_.gpuLoadAvailable = true;
    } else {
        telemetry_.gpuUsagePct = 0;
        telemetry_.gpuLoadAvailable = false;
    }

    // 4. Lightweight CPU % via GetSystemTimes delta (zero blocking PDH/WMI calls)
    FILETIME ftIdle{}, ftKernel{}, ftUser{};
    if (GetSystemTimes(&ftIdle, &ftKernel, &ftUser)) {
        auto toU64 = [](const FILETIME& ft) -> uint64_t {
            ULARGE_INTEGER ui{};
            ui.LowPart = ft.dwLowDateTime;
            ui.HighPart = ft.dwHighDateTime;
            return ui.QuadPart;
        };
        const uint64_t idle = toU64(ftIdle);
        const uint64_t kernel = toU64(ftKernel);
        const uint64_t user = toU64(ftUser);
        if (hasPrevCpuTimes_) {
            const uint64_t dIdle = idle - prevCpuIdle_;
            const uint64_t dKernel = kernel - prevCpuKernel_;
            const uint64_t dUser = user - prevCpuUser_;
            const uint64_t dTotal = dKernel + dUser;
            if (dTotal > 0 && dTotal >= dIdle) {
                const uint64_t dBusy = dTotal - dIdle;
                const unsigned pct = static_cast<unsigned>(std::lround(
                    100.0 * static_cast<double>(dBusy) / static_cast<double>(dTotal)));
                telemetry_.cpuUsagePct = (std::min)(100u, pct);
                telemetry_.cpuLoadAvailable = true;
            }
        }
        prevCpuIdle_ = idle;
        prevCpuKernel_ = kernel;
        prevCpuUser_ = user;
        hasPrevCpuTimes_ = true;
    }

    // 5. System RAM via GlobalMemoryStatusEx
    MEMORYSTATUSEX memStatus{};
    memStatus.dwLength = sizeof(memStatus);
    if (GlobalMemoryStatusEx(&memStatus) && memStatus.ullTotalPhys > 0) {
        telemetry_.ramTotalBytes = memStatus.ullTotalPhys;
        telemetry_.ramUsedBytes = (memStatus.ullTotalPhys >= memStatus.ullAvailPhys)
            ? (memStatus.ullTotalPhys - memStatus.ullAvailPhys)
            : 0ull;
        telemetry_.ramUsagePct = (std::min)(100u, static_cast<unsigned>(memStatus.dwMemoryLoad));
        telemetry_.ramAvailable = true;
    } else {
        telemetry_.ramAvailable = false;
    }
}

void PerfTracker::renderFrametimeGraph(float width, float height, float scale,
                                       const ui_theme::ResolvedSurfaceStyle& style,
                                       const PerfOverlayOverride* override) {
    const float graphWidth = (std::max)(width, 100.0f * scale);
    const float graphHeight = (std::max)(height, 36.0f * scale);
    const auto& pal = style.palette;

    const ImVec2 pMin = ImGui::GetCursorScreenPos();
    const ImVec2 pMax = ImVec2(pMin.x + graphWidth, pMin.y + graphHeight);
    ImGui::Dummy(ImVec2(graphWidth, graphHeight));

    ImDrawList* drawList = ImGui::GetWindowDrawList();
    if (!drawList) return;

    const float r = (style.shape == ui_theme::CornerShape::Sharp || style.shape == ui_theme::CornerShape::Chamfer)
        ? 2.0f * scale
        : ((style.shape == ui_theme::CornerShape::Pill) ? 10.0f * scale : 4.0f * scale);

    // Background & border
    drawList->AddRectFilled(pMin, pMax, ImGui::ColorConvertFloat4ToU32(pal.surfaceRecessed), r);
    if (style.hudGraphBorder) {
        drawList->AddRect(pMin, pMax, ImGui::ColorConvertFloat4ToU32(pal.borderSubtle), r);
    }

    const size_t totalCount = historyCount_;
    const size_t count = (std::min)(totalCount, kGraphSampleCount);
    const size_t startIndex = (historyIndex_ + kFrametimeHistorySize - count) % kFrametimeHistorySize;

    float sampleMaxMs = 20.0f;
    for (size_t i = 0; i < count; ++i) {
        const auto& s = frametimeHistory_[(startIndex + i) % kFrametimeHistorySize];
        if (s.totalMs > sampleMaxMs) sampleMaxMs = s.totalMs;
        if (s.gameMs > sampleMaxMs) sampleMaxMs = s.gameMs;
    }
    float targetMaxMs = (std::min)(std::ceil((sampleMaxMs * 1.16f) / 5.0f) * 5.0f, 120.0f);
    if (targetMaxMs < 20.0f) targetMaxMs = 20.0f;
    if (targetMaxMs >= graphMaxMsSmoothed_) {
        graphMaxMsSmoothed_ = targetMaxMs;
    } else {
        graphMaxMsSmoothed_ = graphMaxMsSmoothed_ * 0.96f + targetMaxMs * 0.04f;
    }
    const float maxMs = (std::max)(20.0f, graphMaxMsSmoothed_);

    const float innerH = graphHeight - 6.0f * scale;
    const float bottomY = pMax.y - 2.0f * scale;

    auto drawDashedHLine = [&](float y, ImU32 col, float dash, float gap) {
        float x = pMin.x + 2.0f * scale;
        const float xEnd = pMax.x - 2.0f * scale;
        while (x < xEnd) {
            const float nextX = (std::min)(x + dash, xEnd);
            drawList->AddLine(ImVec2(x, y), ImVec2(nextX, y), col, 1.0f);
            x += dash + gap;
        }
    };

    struct RefLabel { float y; const char* txt; };
    RefLabel refLabels[4]{};
    int refLabelCount = 0;
    if (graphHeight >= 38.0f * scale) {
        static constexpr float kRefs[4] = { 66.7f, 33.3f, 16.6f, 8.3f };
        static constexpr const char* kRefLabels[4] = { "66.7ms", "33.3ms", "16.6ms", "8.3ms" };
        float lastLabelY = -999.0f;
        const ImU32 gridCol = ImGui::ColorConvertFloat4ToU32(pal.chartGrid);
        for (int rIdx = 0; rIdx < 4; ++rIdx) {
            const float ms = kRefs[rIdx];
            if (ms >= maxMs * 0.92f || ms <= maxMs * 0.12f) continue;
            const float y = bottomY - (ms / maxMs) * innerH;
            drawDashedHLine(y, gridCol, 3.0f * scale, 3.0f * scale);
            if (std::fabs(y - lastLabelY) >= 13.0f * scale && y > pMin.y + 9.0f * scale && y < pMax.y - 4.0f * scale) {
                refLabels[refLabelCount++] = { y, kRefLabels[rIdx] };
                lastLabelY = y;
            }
        }
    }

    if (count >= 2) {
        const ImU32 colTotalTop = ImGui::ColorConvertFloat4ToU32(pal.chartFillTop);
        const ImU32 colTotalBot = ImGui::ColorConvertFloat4ToU32(pal.chartFillBottom);
        const ImU32 colTotal    = ImGui::ColorConvertFloat4ToU32(pal.chartTotal);
        const ImU32 colGame     = ImGui::ColorConvertFloat4ToU32(pal.chartGame);
        const ImU32 colUpscaler = ImGui::ColorConvertFloat4ToU32(pal.chartUpscaler);
        const ImVec2 whiteUv    = drawList->_Data->TexUvWhitePixel;

        // Vertical vertex-alpha gradient under Total frametime
        for (size_t i = 0; i < count - 1; ++i) {
            const auto& s0 = frametimeHistory_[(startIndex + i) % kFrametimeHistorySize];
            const auto& s1 = frametimeHistory_[(startIndex + i + 1) % kFrametimeHistorySize];
            const float x0 = pMin.x + (static_cast<float>(i) / static_cast<float>(count - 1)) * graphWidth;
            const float x1 = pMin.x + (static_cast<float>(i + 1) / static_cast<float>(count - 1)) * graphWidth;
            const float y0 = bottomY - ((std::clamp)(s0.totalMs, 0.0f, maxMs) / maxMs) * innerH;
            const float y1 = bottomY - ((std::clamp)(s1.totalMs, 0.0f, maxMs) / maxMs) * innerH;
            drawList->PrimReserve(6, 4);
            const ImDrawIdx vtxBase = static_cast<ImDrawIdx>(drawList->_VtxCurrentIdx);
            drawList->PrimWriteVtx(ImVec2(x0, y0),     whiteUv, colTotalTop);
            drawList->PrimWriteVtx(ImVec2(x1, y1),     whiteUv, colTotalTop);
            drawList->PrimWriteVtx(ImVec2(x1, pMax.y), whiteUv, colTotalBot);
            drawList->PrimWriteVtx(ImVec2(x0, pMax.y), whiteUv, colTotalBot);
            drawList->PrimWriteIdx(vtxBase + 0);
            drawList->PrimWriteIdx(vtxBase + 1);
            drawList->PrimWriteIdx(vtxBase + 2);
            drawList->PrimWriteIdx(vtxBase + 0);
            drawList->PrimWriteIdx(vtxBase + 2);
            drawList->PrimWriteIdx(vtxBase + 3);
        }

        auto plotSeries = [&](auto getVal, ImU32 col, float thickness) {
            for (size_t i = 0; i < count - 1; ++i) {
                const auto& s0 = frametimeHistory_[(startIndex + i) % kFrametimeHistorySize];
                const auto& s1 = frametimeHistory_[(startIndex + i + 1) % kFrametimeHistorySize];
                const float x0 = pMin.x + (static_cast<float>(i) / static_cast<float>(count - 1)) * graphWidth;
                const float x1 = pMin.x + (static_cast<float>(i + 1) / static_cast<float>(count - 1)) * graphWidth;
                const float y0 = bottomY - ((std::clamp)(getVal(s0), 0.0f, maxMs) / maxMs) * innerH;
                const float y1 = bottomY - ((std::clamp)(getVal(s1), 0.0f, maxMs) / maxMs) * innerH;
                drawList->AddLine(ImVec2(x0, y0), ImVec2(x1, y1), col, thickness * scale);
            }
        };

        const bool showUpscalerSeries = override
            ? (override->upscalerMs > 0.0f)
            : UpscalerManager::instance().isReconstructionActive();
        if (showUpscalerSeries) {
            plotSeries([](const FrametimeSample& s) { return s.upscalerMs; }, colUpscaler, 1.2f);
        }
        plotSeries([](const FrametimeSample& s) { return s.gameMs; }, colGame, 1.15f);
        plotSeries([](const FrametimeSample& s) { return s.totalMs; }, colTotal, 1.7f);
    }

    // Draw reference labels on top of plotted series with a subtle scrim pill
    if (refLabelCount > 0) {
        const ImU32 scrimCol = ImGui::ColorConvertFloat4ToU32(
            ImVec4(pal.surfaceRecessed.x, pal.surfaceRecessed.y, pal.surfaceRecessed.z, 0.85f));
        const ImU32 lblCol = ImGui::ColorConvertFloat4ToU32(pal.textSecondary);
        const float padX = 3.0f * scale;
        const float padY = 1.0f * scale;
        for (int i = 0; i < refLabelCount; ++i) {
            const ImVec2 sz = ImGui::CalcTextSize(refLabels[i].txt);
            const ImVec2 txtPos(pMax.x - sz.x - 5.0f * scale, refLabels[i].y - sz.y);
            drawList->AddRectFilled(
                ImVec2(txtPos.x - padX, txtPos.y - padY),
                ImVec2(txtPos.x + sz.x + padX, txtPos.y + sz.y + padY),
                scrimCol, 2.0f * scale);
            drawList->AddText(txtPos, lblCol, refLabels[i].txt);
        }
    }
}

void PerfTracker::renderOverlay(bool isMenuOpen, int corner, float scale,
                                const PerfOverlayOverride* override,
                                ImTextureID blurTex,
                                const ui_theme::FontSet* fonts) {
    if (override == nullptr) {
        hasLastWinRect_ = false;
    }
    auto& cfg = edpe::Config::instance();
    const auto app = ui_theme::resolveAppearance(cfg);
    const auto& style = app.hud;
    const auto& pal = style.palette;

    // Never run frost backdrop during offscreen comparison HUD stamping.
    if (override != nullptr) {
        blurTex = 0;
    }

    const float PAD = std::clamp(12.0f * scale, 8.0f, 24.0f);
    const ImGuiViewport* viewport = ImGui::GetMainViewport();
    const ImVec2 workPos = viewport->WorkPos;
    const ImVec2 workSize = viewport->WorkSize;
    ImVec2 windowPos{}, windowPivot{};

    switch (corner) {
    case 1: // Top
        windowPos = ImVec2(workPos.x + workSize.x * 0.5f, workPos.y + PAD);
        windowPivot = ImVec2(0.5f, 0.0f);
        break;
    case 2: // Top-Right
        windowPos = ImVec2(workPos.x + workSize.x - PAD, workPos.y + PAD);
        windowPivot = ImVec2(1.0f, 0.0f);
        break;
    case 3: // Left
        windowPos = ImVec2(workPos.x + PAD, workPos.y + workSize.y * 0.5f);
        windowPivot = ImVec2(0.0f, 0.5f);
        break;
    case 4: // Right
        windowPos = ImVec2(workPos.x + workSize.x - PAD, workPos.y + workSize.y * 0.5f);
        windowPivot = ImVec2(1.0f, 0.5f);
        break;
    case 5: // Bottom-Left
        windowPos = ImVec2(workPos.x + PAD, workPos.y + workSize.y - PAD);
        windowPivot = ImVec2(0.0f, 1.0f);
        break;
    case 6: // Bottom
        windowPos = ImVec2(workPos.x + workSize.x * 0.5f, workPos.y + workSize.y - PAD);
        windowPivot = ImVec2(0.5f, 1.0f);
        break;
    case 7: // Bottom-Right
        windowPos = ImVec2(workPos.x + workSize.x - PAD, workPos.y + workSize.y - PAD);
        windowPivot = ImVec2(1.0f, 1.0f);
        break;
    case 0: // Top-Left
    default:
        windowPos = ImVec2(workPos.x + PAD, workPos.y + PAD);
        windowPivot = ImVec2(0.0f, 0.0f);
        break;
    }

    static bool s_isDraggingHud = false;
    static ImVec2 s_dragStartWinPos{};
    if (!isMenuOpen) {
        s_isDraggingHud = false;
    }

    const int curBackend = static_cast<int>(edpe::UpscalerManager::instance().getBackend());
    auto hashCombine = [](uint64_t& h, uint64_t v) {
        h ^= v;
        h *= 1099511628211ull;
    };
    uint64_t curHudSig = 14695981039346656037ull;
    hashCombine(curHudSig, static_cast<uint64_t>(cfg.uiPreset));
    hashCombine(curHudSig, static_cast<uint64_t>(cfg.uiColorTheme));
    hashCombine(curHudSig, static_cast<uint64_t>(cfg.uiColorMode));
    hashCombine(curHudSig, cfg.uiCustomColors ? 1ull : 0ull);
    hashCombine(curHudSig, static_cast<uint64_t>(style.hudLayout));
    hashCombine(curHudSig, static_cast<uint64_t>(style.shape));
    hashCombine(curHudSig, static_cast<uint64_t>(std::lround(style.radius)));
    hashCombine(curHudSig, static_cast<uint64_t>(style.border));
    hashCombine(curHudSig, static_cast<uint64_t>(style.font));
    hashCombine(curHudSig, style.scanlines ? 1ull : 0ull);
    hashCombine(curHudSig, style.frostEnabled ? 1ull : 0ull);
    hashCombine(curHudSig, static_cast<uint64_t>(style.frostRadius));
    hashCombine(curHudSig, style.modHeader ? 1ull : 0ull);
    hashCombine(curHudSig, style.modFt ? 1ull : 0ull);
    hashCombine(curHudSig, style.modGraph ? 1ull : 0ull);
    hashCombine(curHudSig, style.modSpecs ? 1ull : 0ull);
    hashCombine(curHudSig, style.modMeters ? 1ull : 0ull);
    hashCombine(curHudSig, cfg.isProfilerEnabled() ? 1ull : 0ull);
    hashCombine(curHudSig, static_cast<uint64_t>(curBackend));
    hashCombine(curHudSig, cachedStats_.fgActive ? 1ull : 0ull);
    hashCombine(curHudSig, cachedStats_.fpsLimitActive ? 1ull : 0ull);
    hashCombine(curHudSig, cachedStats_.hasPacingMetrics ? 1ull : 0ull);
    hashCombine(curHudSig, cachedStats_.hasLatencyChip ? 1ull : 0ull);
    hashCombine(curHudSig, cachedStats_.hasDriverLatencyLine ? 1ull : 0ull);
    hashCombine(curHudSig, static_cast<uint64_t>(std::lround(scale * 100.0f)));
    hashCombine(curHudSig, static_cast<uint64_t>(std::lround(cfg.uiScale * 100.0f)));

    if (override != nullptr) {
        ImGui::SetNextWindowPos(windowPos, ImGuiCond_Always, windowPivot);
        ImGui::SetNextWindowSize(ImVec2(0.0f, 0.0f), ImGuiCond_Always);
    } else {
        static bool s_hasLastSig = false;
        static uint64_t s_lastHudSig = 0;
        const bool hudConfigChanged = s_hasLastSig && (curHudSig != s_lastHudSig);
        if (!s_hasLastSig || hudConfigChanged) {
            ImGui::SetNextWindowSize(ImVec2(0.0f, 0.0f), ImGuiCond_Always);
            s_hasLastSig = true;
            s_lastHudSig = curHudSig;
        }

        static int s_lastCorner = -1;
        static bool s_wasCustomPos = false;
        const bool cornerChanged = (s_lastCorner != corner);
        s_lastCorner = corner;

        if (cfg.perfOverlayPosX < 0.0f || cfg.perfOverlayPosY < 0.0f) {
            if (cornerChanged || s_wasCustomPos || hudConfigChanged) {
                reanchorFrames_ = (std::max)(reanchorFrames_, 4);
            }
            const bool forceSnap = !isMenuOpen || (!s_isDraggingHud && reanchorFrames_ > 0);
            if (reanchorFrames_ > 0 && !s_isDraggingHud) {
                --reanchorFrames_;
            }
            ImGui::SetNextWindowPos(windowPos, forceSnap ? ImGuiCond_Always : ImGuiCond_Appearing, windowPivot);
            s_wasCustomPos = false;
        } else {
            ImGui::SetNextWindowPos(ImVec2(cfg.perfOverlayPosX, cfg.perfOverlayPosY), isMenuOpen ? ImGuiCond_Appearing : ImGuiCond_Always);
            s_wasCustomPos = true;
        }
    }

    ImGuiWindowFlags windowFlags = ImGuiWindowFlags_NoDecoration |
                                   ImGuiWindowFlags_AlwaysAutoResize |
                                   ImGuiWindowFlags_NoBackground |
                                   ImGuiWindowFlags_NoSavedSettings |
                                   ImGuiWindowFlags_NoFocusOnAppearing |
                                   ImGuiWindowFlags_NoNav;
    if (!isMenuOpen) {
        windowFlags |= ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoInputs;
    }

    ImFont* chosenFont = fonts ? ui_theme::selectFont(*fonts, style.font) : nullptr;
    ImFont* monoFont   = fonts ? ui_theme::selectFont(*fonts, ui_theme::UiFontKind::Mono) : nullptr;
    if (chosenFont) {
        ImGui::PushFont(chosenFont, 0.0f);
    }

    if (ImGui::Begin("##EDPE_PerfOverlay", nullptr, windowFlags)) {
        if (isMenuOpen && override == nullptr) {
            const bool hudHovered = ImGui::IsWindowHovered(ImGuiHoveredFlags_AllowWhenBlockedByActiveItem);
            if (hudHovered) {
                ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeAll);
                if (!s_isDraggingHud) {
                    ImGui::SetTooltip("Drag to reposition HUD");
                }
            }
            if ((hudHovered || ImGui::IsWindowFocused()) && ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
                s_isDraggingHud = true;
                s_dragStartWinPos = ImGui::GetWindowPos();
            }
            if (s_isDraggingHud && !ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
                const ImVec2 curPos = ImGui::GetWindowPos();
                if (std::fabs(curPos.x - s_dragStartWinPos.x) > 2.0f || std::fabs(curPos.y - s_dragStartWinPos.y) > 2.0f) {
                    cfg.perfOverlayPosX = curPos.x;
                    cfg.perfOverlayPosY = curPos.y;
                    cfg.save();
                }
                s_isDraggingHud = false;
            }
        }

        ImDrawList* dl = ImGui::GetWindowDrawList();
        dl->ChannelsSplit(2);
        dl->ChannelsSetCurrent(1);

        const bool shadowTxt = style.lowAlphaTextShadow;
        const ImU32 shadowCol = ImGui::ColorConvertFloat4ToU32(pal.textShadow);
        auto drawShadowedColored = [&](ImVec4 col, const char* txt) {
            if (shadowTxt) {
                const ImVec2 p = ImGui::GetCursorScreenPos();
                dl->AddText(ImGui::GetFont(), ImGui::GetFontSize(), ImVec2(p.x + 1.0f, p.y + 1.0f), shadowCol, txt);
            }
            ImGui::PushStyleColor(ImGuiCol_Text, col);
            ImGui::TextUnformatted(txt);
            ImGui::PopStyleColor();
        };
        const ImVec4 sevCol = (cachedStats_.statusSeverity == 2) ? pal.statusCrit
                            : ((cachedStats_.statusSeverity == 1) ? pal.statusWarn : pal.statusGood);
        const ImVec4 sevBg  = (cachedStats_.statusSeverity == 2) ? pal.statusCritBg
                            : ((cachedStats_.statusSeverity == 1) ? pal.statusWarnBg : pal.statusGoodBg);

        char fpsBuf[24]{};
        char lowBuf[32]{};
        if (override) {
            snprintf(fpsBuf, sizeof(fpsBuf), "%5.1f", telemetry_.fps);
            snprintf(lowBuf, sizeof(lowBuf), "%5.1f FPS", telemetry_.fps);
        } else {
            snprintf(fpsBuf, sizeof(fpsBuf), "%s", cachedStats_.fpsNumLine);
            snprintf(lowBuf, sizeof(lowBuf), "%s", cachedStats_.lowFpsLine);
        }

        auto measureMonoText = [&](const char* txt, float fontSize = 0.0f) -> ImVec2 {
            if (monoFont) ImGui::PushFont(monoFont, fontSize);
            else if (fontSize > 0.0f) ImGui::PushFont(nullptr, fontSize);
            const ImVec2 sz = ImGui::CalcTextSize(txt);
            if (monoFont || fontSize > 0.0f) ImGui::PopFont();
            return sz;
        };

        const char* pillTxt = override ? "Capture" : (cachedStats_.statusBadge[0] ? cachedStats_.statusBadge : "Smooth");
        const bool upActive = override ? (override->backendId > 0) : UpscalerManager::instance().isReconstructionActive();
        const ImVec4 fgTextCol = cachedStats_.fgPaused ? pal.statusWarn : pal.accentPrimary;

        auto drawStatusPill = [&](ImVec2 posOverride, bool usePosOverride) {
            const ImVec2 pillTextSz = ImGui::CalcTextSize(pillTxt);
            const float pillW = pillTextSz.x + 18.0f * scale;
            const float pillH = pillTextSz.y + 4.0f * scale;
            if (usePosOverride) {
                ImGui::SetCursorScreenPos(posOverride);
            }
            const ImVec2 pPos = ImGui::GetCursorScreenPos();
            dl->AddRectFilled(pPos, ImVec2(pPos.x + pillW, pPos.y + pillH),
                              ImGui::ColorConvertFloat4ToU32(sevBg), pillH * 0.5f);
            dl->AddCircleFilled(ImVec2(pPos.x + 7.0f * scale, pPos.y + pillH * 0.5f), 3.0f * scale,
                                ImGui::ColorConvertFloat4ToU32(sevCol), 12);
            ui_theme::drawTextShadowed(dl, ImGui::GetFont(), ImGui::GetFontSize(),
                                       ImVec2(pPos.x + 13.0f * scale, pPos.y + 2.0f * scale),
                                       ImGui::ColorConvertFloat4ToU32(sevCol), pillTxt, shadowTxt, shadowCol);
            ImGui::Dummy(ImVec2(pillW, pillH));
            return ImVec2(pillW, pillH);
        };

        auto renderHeaderBlock = [&](float targetW) {
            if (!style.modHeader) return;
            const float startX = ImGui::GetCursorScreenPos().x;
            const char* titleTxt = style.uppercaseHeaders ? "EDPE PERFORMANCE HUD" : "EDPE Performance HUD";
            drawShadowedColored(pal.textSecondary, titleTxt);
            const ImVec2 pillTextSz = ImGui::CalcTextSize(pillTxt);
            const float pillW = pillTextSz.x + 18.0f * scale;
            const float pillX = (std::max)(ImGui::GetItemRectMax().x + 10.0f * scale, startX + targetW - pillW);
            ImGui::SameLine();
            drawStatusPill(ImVec2(pillX, ImGui::GetItemRectMin().y), true);
            const float pillRight = ImGui::GetItemRectMax().x;
            if (style.hudHeaderDivider) {
                const float yLine = ImGui::GetCursorScreenPos().y + 1.0f;
                dl->AddLine(ImVec2(startX, yLine),
                            ImVec2((std::max)(startX + targetW, pillRight), yLine),
                            ImGui::ColorConvertFloat4ToU32(pal.borderSubtle), 1.0f);
                ImGui::Dummy(ImVec2(0.0f, 3.0f * scale));
            }
        };

        auto renderKpiBlock = [&](bool compact) {
            const float baseFontSize = ImGui::GetStyle().FontSizeBase > 0.0f ? ImGui::GetStyle().FontSizeBase : 13.0f;
            const float fpsFontSize = baseFontSize * style.hudFpsScale;
            ImGui::BeginGroup();
            const ImVec4 kpiCol = override ? pal.statusGood : sevCol;

            if (monoFont) ImGui::PushFont(monoFont, fpsFontSize);
            else ImGui::PushFont(nullptr, fpsFontSize);
            const ImVec2 slotSz = ImGui::CalcTextSize("999.9");
            const ImVec2 fpsSz  = ImGui::CalcTextSize(fpsBuf);
            const ImVec2 fpsPos = ImGui::GetCursorScreenPos();
            const float drawX = fpsPos.x + (std::max)(0.0f, slotSz.x - fpsSz.x);
            ui_theme::drawTextShadowed(dl, ImGui::GetFont(), ImGui::GetFontSize(), ImVec2(drawX, fpsPos.y),
                                       ImGui::ColorConvertFloat4ToU32(kpiCol), fpsBuf, shadowTxt, shadowCol);
            ImGui::Dummy(ImVec2((std::max)(slotSz.x, fpsSz.x), fpsSz.y));
            ImGui::PopFont();

            ImGui::SameLine(0.0f, 4.0f * scale);
            ImGui::SetCursorPosY(ImGui::GetCursorPosY() + (fpsSz.y - ImGui::GetTextLineHeight()) * 0.72f);
            drawShadowedColored(pal.textSecondary, "FPS");

            ImGui::SameLine(0.0f, compact ? 10.0f * scale : 18.0f * scale);
            ImGui::BeginGroup();
            drawShadowedColored(pal.textMuted, "1% LOW");
            if (monoFont) ImGui::PushFont(monoFont, 0.0f);
            const ImVec2 lowSlot = ImGui::CalcTextSize("999.9 FPS");
            const ImVec2 lowSz   = ImGui::CalcTextSize(lowBuf);
            const ImVec2 lowPos  = ImGui::GetCursorScreenPos();
            ui_theme::drawTextShadowed(dl, ImGui::GetFont(), ImGui::GetFontSize(), lowPos,
                                       ImGui::ColorConvertFloat4ToU32(sevCol), lowBuf, shadowTxt, shadowCol);
            ImGui::Dummy(ImVec2((std::max)(lowSlot.x, lowSz.x), lowSz.y));
            if (monoFont) ImGui::PopFont();
            ImGui::EndGroup();

            if (!style.modHeader) {
                ImGui::SameLine(0.0f, 8.0f * scale);
                drawStatusPill(ImVec2(0.0f, 0.0f), false);
            }

            if (!override && cachedStats_.fgActive && cachedStats_.fgPresentedFpsLine[0]) {
                if (monoFont) ImGui::PushFont(monoFont, 0.0f);
                drawShadowedColored(fgTextCol, cachedStats_.fgPresentedFpsLine);
                if (monoFont) ImGui::PopFont();
            }
            if (!override && cachedStats_.hasPacingMetrics && cachedStats_.pacingDetailLine[0]) {
                if (monoFont) ImGui::PushFont(monoFont, 0.0f);
                drawShadowedColored(pal.textSecondary, cachedStats_.pacingDetailLine);
                if (monoFont) ImGui::PopFont();
            }
            ImGui::EndGroup();
        };

        auto renderFrametimesBlock = [&](float rowW) {
            if (!style.modFt) return;
            char gameBuf[32]{};
            char upBuf[32]{};
            char totBuf[32]{};
            if (override) {
                const float shownGameMs = (std::max)(0.0f, telemetry_.totalFrametimeMs - override->upscalerMs);
                snprintf(gameBuf, sizeof(gameBuf), "%6.2f ms", shownGameMs);
                snprintf(upBuf, sizeof(upBuf), "%6.2f ms", override->upscalerMs);
                snprintf(totBuf, sizeof(totBuf), "%6.2f ms", telemetry_.totalFrametimeMs);
            } else {
                snprintf(gameBuf, sizeof(gameBuf), "%6.2f ms", cachedStats_.gameFrametimeMs);
                snprintf(upBuf, sizeof(upBuf), "%6.2f ms",
                         (upActive && cachedStats_.upscalerFrametimeMs > 0.0f)
                             ? cachedStats_.upscalerFrametimeMs : 0.0f);
                snprintf(totBuf, sizeof(totBuf), "%6.2f ms", cachedStats_.totalFrametimeMs);
            }

            auto drawFtRow = [&](const char* lbl, const char* val, ImVec4 swatchCol, ImVec4 valCol) {
                const ImVec2 p = ImGui::GetCursorScreenPos();
                const float sw = 7.0f * scale;
                const float lineH = ImGui::GetTextLineHeight();
                dl->AddRectFilled(ImVec2(p.x, p.y + (lineH - sw) * 0.5f),
                                  ImVec2(p.x + sw, p.y + (lineH + sw) * 0.5f),
                                  ImGui::ColorConvertFloat4ToU32(swatchCol), 2.0f * scale);
                ImGui::SetCursorScreenPos(ImVec2(p.x + sw + 6.0f * scale, p.y));
                drawShadowedColored(pal.textSecondary, lbl);
                if (monoFont) ImGui::PushFont(monoFont, 0.0f);
                const float valW = ImGui::CalcTextSize(val).x;
                ImGui::SameLine();
                ImGui::SetCursorScreenPos(ImVec2(p.x + rowW - valW, p.y));
                drawShadowedColored(valCol, val);
                if (monoFont) ImGui::PopFont();
            };

            ImGui::BeginGroup();
            drawFtRow("Game",     gameBuf, pal.chartGame,                             pal.textPrimary);
            drawFtRow("Upscaler", upBuf,   upActive ? pal.chartUpscaler : pal.textMuted, upActive ? pal.chartUpscaler : pal.textMuted);
            drawFtRow("Total",    totBuf,  pal.chartTotal,                            pal.chartTotal);
            ImGui::EndGroup();
        };

        const char* upStr = override
            ? (override->backendId >= 0 ? "Comparison Capture" : "Off (Before recon)")
            : cachedStats_.upscalerInfoLine;
        const char* limStr = (!override && cachedStats_.fpsLimitActive) ? cachedStats_.fpsLimitInfoLine : "Off";

        auto measureSpecRow = [&](const char* key, const char* val) -> float {
            return ImGui::CalcTextSize(key).x + 12.0f * scale + measureMonoText(val).x;
        };

        auto computeSingleSpecColW = [&](float minW) -> float {
            float maxRowW = minW;
            maxRowW = (std::max)(maxRowW, measureSpecRow("Upscaler", upStr));
            maxRowW = (std::max)(maxRowW, measureSpecRow("GPU", cachedStats_.gpuLine));
            maxRowW = (std::max)(maxRowW, measureSpecRow("VRAM", cachedStats_.vramLine));
            maxRowW = (std::max)(maxRowW, measureSpecRow("VRAM", "99.99 / 99.99 GB (100%)"));
            maxRowW = (std::max)(maxRowW, measureSpecRow("CPU", "100%"));
            maxRowW = (std::max)(maxRowW, measureSpecRow("RAM", cachedStats_.ramLine));
            maxRowW = (std::max)(maxRowW, measureSpecRow("RAM", "99.9 / 99.9 GB (100%)"));
            if (cachedStats_.fgActive) {
                maxRowW = (std::max)(maxRowW, measureSpecRow("Frame Gen", cachedStats_.fgInfoLine));
                maxRowW = (std::max)(maxRowW, measureSpecRow("Frame Gen", "NVIDIA DLSS-G [M] (x4 | Copy 9.99 ms)"));
            }
            if (cachedStats_.fpsLimitActive && !override) {
                maxRowW = (std::max)(maxRowW, measureSpecRow("Limit", limStr));
                maxRowW = (std::max)(maxRowW, measureSpecRow("Limit", "60 FPS (Async | Wait 99.99 ms)"));
            }
            if (cachedStats_.hasLatencyChip && !override) {
                maxRowW = (std::max)(maxRowW, measureSpecRow("Pacing", cachedStats_.latencyChipLine));
                maxRowW = (std::max)(maxRowW, measureSpecRow("Pacing", "D3D12 Flip | Reflex+Boost | Stand-Down"));
            }
            if (cachedStats_.hasDriverLatencyLine && !override) {
                maxRowW = (std::max)(maxRowW, measureSpecRow("Latency", cachedStats_.driverLatencyLine));
                maxRowW = (std::max)(maxRowW, measureSpecRow("Latency", "Sim 99.9 | Q 99.9 | GPU 99.9 ms"));
            }
            return maxRowW + 4.0f * scale;
        };

        auto computeBarSpecColWidths = [&](float& outCol0W, float& outCol1W) {
            const float minColW = 200.0f * scale;
            float c0 = minColW;
            c0 = (std::max)(c0, measureSpecRow("Upscaler", upStr));
            c0 = (std::max)(c0, measureSpecRow("VRAM", cachedStats_.vramLine));
            c0 = (std::max)(c0, measureSpecRow("VRAM", "99.99 / 99.99 GB (100%)"));
            c0 = (std::max)(c0, measureSpecRow("RAM", cachedStats_.ramLine));
            c0 = (std::max)(c0, measureSpecRow("RAM", "99.9 / 99.9 GB (100%)"));
            if (cachedStats_.hasLatencyChip && !override) {
                c0 = (std::max)(c0, measureSpecRow("Pacing", cachedStats_.latencyChipLine));
                c0 = (std::max)(c0, measureSpecRow("Pacing", "D3D12 Flip | Reflex+Boost | Stand-Down"));
            }
            outCol0W = c0 + 4.0f * scale;

            float c1 = minColW;
            c1 = (std::max)(c1, measureSpecRow("GPU", cachedStats_.gpuLine));
            c1 = (std::max)(c1, measureSpecRow("CPU", "100%"));
            if (cachedStats_.fgActive) {
                c1 = (std::max)(c1, measureSpecRow("FG", cachedStats_.fgInfoLine));
                c1 = (std::max)(c1, measureSpecRow("FG", "NVIDIA DLSS-G [M] (x4 | Copy 9.99 ms)"));
            } else {
                c1 = (std::max)(c1, measureSpecRow("Limit", limStr));
                if (cachedStats_.fpsLimitActive && !override) {
                    c1 = (std::max)(c1, measureSpecRow("Limit", "60 FPS (Async | Wait 99.99 ms)"));
                }
            }
            if (cachedStats_.hasDriverLatencyLine && !override) {
                c1 = (std::max)(c1, measureSpecRow("Latency", cachedStats_.driverLatencyLine));
                c1 = (std::max)(c1, measureSpecRow("Latency", "Sim 99.9 | Q 99.9 | GPU 99.9 ms"));
            }
            outCol1W = c1 + 4.0f * scale;
        };

        auto utilBarCol = [&](unsigned pct) -> ImVec4 {
            return (pct >= 90u) ? pal.statusCrit : ((pct >= 75u) ? pal.statusWarn : pal.accentPrimary);
        };

        auto renderSpecRowWithBar = [&](const char* key, const char* val, ImVec4 valCol,
                                        bool showBar, float frac, ImVec4 barCol, float colW) {
            const ImVec2 p = ImGui::GetCursorScreenPos();
            const float lineH = ImGui::GetTextLineHeight();
            drawShadowedColored(pal.textMuted, key);
            const float labelEndX = ImGui::GetItemRectMax().x;
            if (monoFont) ImGui::PushFont(monoFont, 0.0f);
            const float vw = ImGui::CalcTextSize(val).x;
            ImGui::SameLine();
            ImGui::SetCursorScreenPos(ImVec2((std::max)(labelEndX + 10.0f * scale, p.x + colW - vw), p.y));
            drawShadowedColored(valCol, val);
            if (monoFont) ImGui::PopFont();
            if (showBar && style.modMeters) {
                ImGui::SetCursorScreenPos(ImVec2(p.x, p.y + lineH + 1.0f * scale));
                ui_theme::drawLoadBar(frac, ImGui::ColorConvertFloat4ToU32(barCol), style, scale, colW);
            }
        };

        char compactGpuBuf[24]{};
        if (cachedStats_.gpuLoadAvailable) {
            snprintf(compactGpuBuf, sizeof(compactGpuBuf), "%3u%%", std::min(100u, cachedStats_.gpuUsagePct));
        } else {
            snprintf(compactGpuBuf, sizeof(compactGpuBuf), "N/A");
        }

        const float specsCellPadY = (style.modMeters ? 1.5f : 2.0f) * scale;
        auto renderSpecsBlock = [&](float col0W, float col1W, bool twoColGrid, bool compactGpu = false) {
            if (!style.modSpecs) return;
            const ImVec4 upCol = upActive ? pal.statusGood : pal.textSecondary;
            const char* gpuDisplay = compactGpu ? compactGpuBuf : cachedStats_.gpuLine;

            if (twoColGrid) {
                ImGui::PushStyleVar(ImGuiStyleVar_CellPadding, ImVec2(6.0f * scale, specsCellPadY));
                if (ImGui::BeginTable("##HudSpecsGrid", 2,
                                      ImGuiTableFlags_SizingFixedFit | ImGuiTableFlags_NoHostExtendX | ImGuiTableFlags_NoClip)) {
                    ImGui::TableSetupColumn("C0", ImGuiTableColumnFlags_WidthFixed, col0W);
                    ImGui::TableSetupColumn("C1", ImGuiTableColumnFlags_WidthFixed, col1W);

                    ImGui::TableNextRow();
                    ImGui::TableSetColumnIndex(0);
                    renderSpecRowWithBar("Upscaler", upStr, upCol, false, 0.0f, pal.accentPrimary, col0W);
                    ImGui::TableSetColumnIndex(1);
                    renderSpecRowWithBar("GPU", gpuDisplay, pal.textPrimary,
                                         cachedStats_.gpuLoadAvailable, cachedStats_.gpuUsagePct / 100.0f,
                                         utilBarCol(cachedStats_.gpuUsagePct), col1W);

                    ImGui::TableNextRow();
                    ImGui::TableSetColumnIndex(0);
                    renderSpecRowWithBar("VRAM", cachedStats_.vramLine, pal.textPrimary,
                                         cachedStats_.vramTotalBytes > 0, cachedStats_.vramUsagePct / 100.0f,
                                         utilBarCol(cachedStats_.vramUsagePct), col0W);
                    ImGui::TableSetColumnIndex(1);
                    renderSpecRowWithBar("CPU", cachedStats_.cpuLine, pal.textPrimary,
                                         cachedStats_.cpuLoadAvailable, cachedStats_.cpuUsagePct / 100.0f,
                                         utilBarCol(cachedStats_.cpuUsagePct), col1W);

                    ImGui::TableNextRow();
                    ImGui::TableSetColumnIndex(0);
                    renderSpecRowWithBar("RAM", cachedStats_.ramLine, pal.textPrimary,
                                         cachedStats_.ramAvailable, cachedStats_.ramUsagePct / 100.0f,
                                         utilBarCol(cachedStats_.ramUsagePct), col0W);
                    ImGui::TableSetColumnIndex(1);
                    if (cachedStats_.fgActive) {
                        renderSpecRowWithBar("FG", cachedStats_.fgInfoLine, fgTextCol, false, 0.0f, pal.accentPrimary, col1W);
                    } else {
                        renderSpecRowWithBar("Limit", limStr, pal.textPrimary, false, 0.0f, pal.accentPrimary, col1W);
                    }
                    if (cachedStats_.hasLatencyChip && !override) {
                        ImGui::TableNextRow();
                        ImGui::TableSetColumnIndex(0);
                        renderSpecRowWithBar("Pacing", cachedStats_.latencyChipLine, pal.textSecondary, false, 0.0f, pal.accentPrimary, col0W);
                        ImGui::TableSetColumnIndex(1);
                        if (cachedStats_.hasDriverLatencyLine) {
                            renderSpecRowWithBar("Latency", cachedStats_.driverLatencyLine, pal.textSecondary, false, 0.0f, pal.accentPrimary, col1W);
                        }
                    }
                    ImGui::EndTable();
                }
                ImGui::PopStyleVar();
            } else {
                ImGui::BeginGroup();
                renderSpecRowWithBar("Upscaler", upStr, upCol, false, 0.0f, pal.accentPrimary, col0W);
                renderSpecRowWithBar("GPU", cachedStats_.gpuLine, pal.textPrimary,
                                     cachedStats_.gpuLoadAvailable, cachedStats_.gpuUsagePct / 100.0f,
                                     utilBarCol(cachedStats_.gpuUsagePct), col0W);
                renderSpecRowWithBar("VRAM", cachedStats_.vramLine, pal.textPrimary,
                                     cachedStats_.vramTotalBytes > 0, cachedStats_.vramUsagePct / 100.0f,
                                     utilBarCol(cachedStats_.vramUsagePct), col0W);
                renderSpecRowWithBar("CPU", cachedStats_.cpuLine, pal.textPrimary,
                                     cachedStats_.cpuLoadAvailable, cachedStats_.cpuUsagePct / 100.0f,
                                     utilBarCol(cachedStats_.cpuUsagePct), col0W);
                renderSpecRowWithBar("RAM", cachedStats_.ramLine, pal.textPrimary,
                                     cachedStats_.ramAvailable, cachedStats_.ramUsagePct / 100.0f,
                                     utilBarCol(cachedStats_.ramUsagePct), col0W);
                if (cachedStats_.fgActive) {
                    renderSpecRowWithBar("Frame Gen", cachedStats_.fgInfoLine, fgTextCol, false, 0.0f, pal.accentPrimary, col0W);
                }
                if (cachedStats_.fpsLimitActive && !override) {
                    renderSpecRowWithBar("Limit", limStr, pal.textPrimary, false, 0.0f, pal.accentPrimary, col0W);
                }
                if (cachedStats_.hasLatencyChip && !override) {
                    renderSpecRowWithBar("Pacing", cachedStats_.latencyChipLine, pal.textSecondary, false, 0.0f, pal.accentPrimary, col0W);
                }
                if (cachedStats_.hasDriverLatencyLine && !override) {
                    renderSpecRowWithBar("Latency", cachedStats_.driverLatencyLine, pal.textSecondary, false, 0.0f, pal.accentPrimary, col0W);
                }
                ImGui::EndGroup();
            }
        };

        const float baseFontSize = ImGui::GetStyle().FontSizeBase > 0.0f ? ImGui::GetStyle().FontSizeBase : 13.0f;
        float kpiMinW = measureMonoText("999.9", baseFontSize * style.hudFpsScale).x
                      + 4.0f * scale
                      + ImGui::CalcTextSize("FPS").x
                      + 10.0f * scale
                      + measureMonoText("999.9 FPS").x;
        if (!style.modHeader) {
            kpiMinW += (std::max)(ImGui::CalcTextSize(pillTxt).x, ImGui::CalcTextSize("Stutter").x) + 26.0f * scale;
        }
        if (!override && cachedStats_.fgActive && cachedStats_.fgPresentedFpsLine[0]) {
            kpiMinW = (std::max)(kpiMinW, measureMonoText(cachedStats_.fgPresentedFpsLine).x);
            kpiMinW = (std::max)(kpiMinW, measureMonoText("Presented FPS (+FG): 999.9 (x4)").x);
        }
        if (!override && cachedStats_.hasPacingMetrics && cachedStats_.pacingDetailLine[0]) {
            kpiMinW = (std::max)(kpiMinW, measureMonoText(cachedStats_.pacingDetailLine).x);
            kpiMinW = (std::max)(kpiMinW, measureMonoText("0.1% 999.9 | p99 999.9 | Jit 99.99ms").x);
        }

        const ui_theme::HudLayout layout = style.hudLayout;
        if (layout == ui_theme::HudLayout::Pill || layout == ui_theme::HudLayout::BarBottom) {
            const bool isBarBottom = (layout == ui_theme::HudLayout::BarBottom);
            float ftW = 148.0f * scale;
            float graphW = (isBarBottom ? 180.0f : 152.0f) * scale;
            const float lineH = ImGui::GetTextLineHeight();
            const float itemSpY = ImGui::GetStyle().ItemSpacing.y;
            const float barH = (std::max)(2.5f, 3.0f * scale);
            const float kpiEstH = (std::max)(baseFontSize * style.hudFpsScale, 2.0f * lineH + itemSpY)
                                + ((!override && cachedStats_.fgActive && cachedStats_.fgPresentedFpsLine[0]) ? (lineH + itemSpY) : 0.0f)
                                + ((!override && cachedStats_.hasPacingMetrics && cachedStats_.pacingDetailLine[0]) ? (lineH + itemSpY) : 0.0f);
            const float ftEstH = style.modFt ? (3.0f * lineH + 2.0f * itemSpY) : 0.0f;
            const float specRows = (cachedStats_.hasLatencyChip && !override) ? 4.0f : 3.0f;
            const float specsEstH = style.modSpecs
                ? (isBarBottom ? (specRows * (lineH + (style.modMeters ? (1.0f * scale + barH) : 0.0f) + 2.0f * specsCellPadY)) : 0.0f)
                : 0.0f;
            const float barTargetH = (std::max)({ (style.modGraph || style.modSpecs) ? 48.0f * scale : 0.0f, kpiEstH, ftEstH, specsEstH });
            const float graphH = isBarBottom ? barTargetH : 42.0f * scale;
            float specCol0W = 0.0f, specCol1W = 0.0f;
            bool compactGpu = false;
            if (isBarBottom) {
                computeBarSpecColWidths(specCol0W, specCol1W);
            } else {
                specCol0W = computeSingleSpecColW(220.0f * scale);
                specCol1W = specCol0W;
            }

            if (isBarBottom && workSize.x > 0.0f) {
                const float maxBarW = (std::max)(320.0f, workSize.x - 2.0f * PAD - 2.0f * ImGui::GetStyle().WindowPadding.x);
                auto calcNeededW = [&]() {
                    float w = kpiMinW;
                    if (style.modFt) w += 14.0f * scale + ftW;
                    if (style.modGraph) w += 14.0f * scale + graphW;
                    if (style.modSpecs) w += 26.0f * scale + specCol0W + specCol1W + 16.0f * scale;
                    return w;
                };
                if (calcNeededW() > maxBarW && style.modGraph) {
                    const float excess = calcNeededW() - maxBarW;
                    graphW = (std::max)(100.0f * scale, graphW - excess);
                }
                if (calcNeededW() > maxBarW && style.modFt) {
                    const float excess = calcNeededW() - maxBarW;
                    ftW = (std::max)(118.0f * scale, ftW - excess);
                }
                if (calcNeededW() > maxBarW && style.modSpecs) {
                    compactGpu = true;
                    float c1Compact = 130.0f * scale;
                    c1Compact = (std::max)(c1Compact, measureSpecRow("GPU", compactGpuBuf));
                    c1Compact = (std::max)(c1Compact, measureSpecRow("CPU", "100%"));
                    if (cachedStats_.fgActive) {
                        c1Compact = (std::max)(c1Compact, measureSpecRow("FG", cachedStats_.fgInfoLine));
                        c1Compact = (std::max)(c1Compact, measureSpecRow("FG", "NVIDIA DLSS-G [M] (x4 | Copy 9.99 ms)"));
                    } else {
                        c1Compact = (std::max)(c1Compact, measureSpecRow("Limit", limStr));
                        if (cachedStats_.fpsLimitActive && !override) {
                            c1Compact = (std::max)(c1Compact, measureSpecRow("Limit", "60 FPS (Async | Wait 99.99 ms)"));
                        }
                    }
                    if (cachedStats_.hasDriverLatencyLine && !override) {
                        c1Compact = (std::max)(c1Compact, measureSpecRow("Latency", cachedStats_.driverLatencyLine));
                        c1Compact = (std::max)(c1Compact, measureSpecRow("Latency", "Sim 99.9 | Q 99.9 | GPU 99.9 ms"));
                    }
                    specCol1W = (std::min)(specCol1W, c1Compact + 4.0f * scale);
                }
            }

            const float specsTotalW = isBarBottom
                ? (specCol0W + specCol1W + 16.0f * scale)
                : specCol0W;

            if (style.modHeader) {
                float hdrW = kpiMinW;
                if (style.modFt) hdrW += 14.0f * scale + ftW;
                if (style.modGraph) hdrW += 14.0f * scale + graphW;
                if (style.modSpecs) hdrW += 26.0f * scale + specsTotalW;
                renderHeaderBlock((std::max)(hdrW, 240.0f * scale));
            }

            const float targetH = isBarBottom
                ? barTargetH
                : (style.modSpecs ? 0.0f : (std::max)({ style.modGraph ? graphH : 0.0f, kpiEstH, ftEstH }));
            const float kpiOffsetY = (targetH > kpiEstH) ? (targetH - kpiEstH) * 0.5f : 0.0f;
            const float ftOffsetY = (targetH > ftEstH) ? (targetH - ftEstH) * 0.5f : 0.0f;
            const float specsOffsetY = (isBarBottom && specsEstH < barTargetH) ? (barTargetH - specsEstH) * 0.5f : 0.0f;

            const ImVec2 rowStartPos = ImGui::GetCursorScreenPos();
            float curX = rowStartPos.x;
            float leftBlocksMaxY = rowStartPos.y;

            ImGui::SetCursorScreenPos(ImVec2(curX, rowStartPos.y + kpiOffsetY));
            renderKpiBlock(true);
            curX = (std::max)(ImGui::GetItemRectMax().x, rowStartPos.x + kpiMinW) + 14.0f * scale;
            leftBlocksMaxY = (std::max)(leftBlocksMaxY, ImGui::GetItemRectMax().y);

            if (style.modFt) {
                ImGui::SetCursorScreenPos(ImVec2(curX, rowStartPos.y + ftOffsetY));
                renderFrametimesBlock(ftW);
                curX = ImGui::GetItemRectMax().x + 14.0f * scale;
                leftBlocksMaxY = (std::max)(leftBlocksMaxY, ImGui::GetItemRectMax().y);
            }
            if (style.modGraph) {
                ImGui::SetCursorScreenPos(ImVec2(curX, rowStartPos.y));
                renderFrametimeGraph(graphW, graphH, scale, style, override);
                curX = ImGui::GetItemRectMax().x + 14.0f * scale;
                leftBlocksMaxY = (std::max)(leftBlocksMaxY, ImGui::GetItemRectMax().y);
            }
            if (style.modSpecs) {
                const float divX = curX;
                ImGui::SetCursorScreenPos(ImVec2(divX + 12.0f * scale, rowStartPos.y + specsOffsetY));
                renderSpecsBlock(specCol0W, specCol1W, isBarBottom, compactGpu);
                const float specsMaxY = ImGui::GetItemRectMax().y;
                const float divBottomY = (std::max)(leftBlocksMaxY, specsMaxY);
                dl->AddLine(ImVec2(divX, rowStartPos.y),
                            ImVec2(divX, divBottomY),
                            ImGui::ColorConvertFloat4ToU32(pal.borderSubtle), 1.0f);
            }
        } else if (layout == ui_theme::HudLayout::Split2Col) {
            const float leftW = (std::max)(182.0f * scale, kpiMinW + 4.0f * scale);
            const float rightW = style.modSpecs ? computeSingleSpecColW(210.0f * scale) : 0.0f;
            const float gutterW = 20.0f * scale;
            const float totalW = style.modSpecs ? (leftW + gutterW + rightW) : leftW;
            renderHeaderBlock(totalW);

            const bool fullWidthBottomGraph = style.modGraph && (style.modFt || !style.modSpecs);
            const bool leftInlineGraph = style.modGraph && !fullWidthBottomGraph;

            ImGui::BeginGroup();
            renderKpiBlock(true);
            if (style.modFt) {
                ImGui::Spacing();
                renderFrametimesBlock(leftW);
            }
            if (leftInlineGraph) {
                ImGui::Spacing();
                renderFrametimeGraph(leftW, 58.0f * scale, scale, style, override);
            }
            ImGui::EndGroup();
            const ImVec2 leftMin = ImGui::GetItemRectMin();
            const ImVec2 leftMax = ImGui::GetItemRectMax();

            if (style.modSpecs) {
                ImGui::SameLine(0.0f, 10.0f * scale);
                const ImVec2 divP = ImGui::GetCursorScreenPos();
                ImGui::SetCursorScreenPos(ImVec2(divP.x + 10.0f * scale, leftMin.y));
                renderSpecsBlock(rightW, rightW, false);
                const ImVec2 rightMax = ImGui::GetItemRectMax();
                const float topBottomY = (std::max)(leftMax.y, rightMax.y);
                dl->AddLine(ImVec2(divP.x, leftMin.y), ImVec2(divP.x, topBottomY),
                            ImGui::ColorConvertFloat4ToU32(pal.borderSubtle), 1.0f);
                if (fullWidthBottomGraph) {
                    ImGui::SetCursorScreenPos(ImVec2(leftMin.x, topBottomY + ImGui::GetStyle().ItemSpacing.y));
                    renderFrametimeGraph(totalW, 56.0f * scale, scale, style, override);
                }
            } else if (fullWidthBottomGraph) {
                ImGui::Spacing();
                renderFrametimeGraph(totalW, 56.0f * scale, scale, style, override);
            }
        } else if (layout == ui_theme::HudLayout::Micro) {
            const float microW = style.modSpecs ? computeSingleSpecColW(196.0f * scale) : (196.0f * scale);
            if (style.modHeader) renderHeaderBlock(microW);
            renderKpiBlock(true);
            if (style.modFt) {
                ImGui::Spacing();
                renderFrametimesBlock(microW);
            }
            if (style.modGraph) {
                ImGui::Spacing();
                renderFrametimeGraph(microW, 56.0f * scale, scale, style, override);
            }
            if (style.modSpecs) {
                ImGui::Spacing();
                renderSpecsBlock(microW, microW, false);
            }
        } else {
            // Vertical (full card) — deterministic width based on content
            const float cardW = style.modSpecs ? computeSingleSpecColW(240.0f * scale) : (220.0f * scale);
            renderHeaderBlock(cardW);
            renderKpiBlock(false);
            if (style.modFt) {
                ImGui::Spacing();
                renderFrametimesBlock(cardW);
            }
            if (style.modGraph) {
                ImGui::Spacing();
                renderFrametimeGraph(cardW, style.defaultGraphHeight * scale, scale, style, override);
            }
            if (style.modSpecs) {
                ImGui::Spacing();
                const ImVec2 p = ImGui::GetCursorScreenPos();
                dl->AddLine(p, ImVec2(p.x + cardW, p.y), ImGui::ColorConvertFloat4ToU32(pal.borderSubtle), 1.0f);
                ImGui::Dummy(ImVec2(0.0f, 3.0f * scale));
                renderSpecsBlock(cardW, cardW, false);
            }
        }

        if (cfg.isProfilerEnabled() && style.hudLayout != ui_theme::HudLayout::Pill &&
            style.hudLayout != ui_theme::HudLayout::BarBottom) {
            ImGui::Separator();
            if (monoFont) ImGui::PushFont(monoFont, 0.0f);
            ImGui::TextColored(pal.statusWarn, "CPU Profiler (120f avg):");
            ImGui::Text("  Map/Unmap (CB/Jitter): %6.3f ms", profilerDisplay_.mapMs);
            ImGui::Text("  OMSetRenderTargets:    %6.3f ms", profilerDisplay_.omMs);
            ImGui::Text("  Camera Delta Copy:     %6.3f ms", profilerDisplay_.deltaMs);
            ImGui::Text("  HUD Draw Probe:        %6.3f ms", profilerDisplay_.drawMs);
            ImGui::Text("  Upscale Prep & Eval:   %6.3f ms", profilerDisplay_.upscaleMs);
            ImGui::Text("  Unaccounted (Game):    %6.3f ms", profilerDisplay_.unaccountedMs);
            ImGui::TextColored(pal.accentPrimary, "GPU Passes (120f avg -> edpe.log):");
            ImGui::Text("  Depth / Motion / Flow: %6.3f / %6.3f / %6.3f ms",
                profilerDisplay_.gpuDepthCopyMs, profilerDisplay_.gpuMotionMs, profilerDisplay_.gpuResidualFlowMs);
            ImGui::Text("  ColorPrep (%s):   %6.3f ms", profilerDisplay_.directColorActive ? "Direct" : "Copy  ", profilerDisplay_.gpuColorPrepMs);
            ImGui::Text("  UpscaleEval / UI Comp: %6.3f / %6.3f ms", profilerDisplay_.gpuUpscaleEvalMs, profilerDisplay_.gpuUiCompositeMs);
            ImGui::Text("  HudBloom / EDPE Total: %6.3f / %6.3f ms", profilerDisplay_.gpuHudBloomMs, profilerDisplay_.gpuEdpeTotalMs);
            if (profilerDisplay_.gpuWeaponMs > 0.0005f || profilerDisplay_.gpuEmissiveMs > 0.0005f ||
                profilerDisplay_.gpuVisorDivMs > 0.0005f || profilerDisplay_.gpuVisorTmMs > 0.0005f ||
                profilerDisplay_.gpuFgDilateMs > 0.0005f) {
                ImGui::Text("  Wpn/Em/VDv/VTm/FgD:    %.2f/%.2f/%.2f/%.2f/%.2f",
                    profilerDisplay_.gpuWeaponMs, profilerDisplay_.gpuEmissiveMs,
                    profilerDisplay_.gpuVisorDivMs, profilerDisplay_.gpuVisorTmMs,
                    profilerDisplay_.gpuFgDilateMs);
            }
            if (profilerDisplay_.gpuTaaPreMs > 0.0005f || profilerDisplay_.gpuTaaResMs > 0.0005f) {
                ImGui::Text("  TAA Pre/Div/Res/Post:  %.2f/%.2f/%.2f/%.2f",
                    profilerDisplay_.gpuTaaPreMs, profilerDisplay_.gpuTaaDivMs,
                    profilerDisplay_.gpuTaaResMs, profilerDisplay_.gpuTaaPostMs);
            }
            if (profilerDisplay_.gpuRFlowPyrMs > 0.0005f || profilerDisplay_.gpuRFlowSrchMs > 0.0005f ||
                profilerDisplay_.gpuRFlowAppMs > 0.0005f) {
                ImGui::Text("  RFlow Pyr/Srch/App:    %.2f/%.2f/%.2f",
                    profilerDisplay_.gpuRFlowPyrMs, profilerDisplay_.gpuRFlowSrchMs,
                    profilerDisplay_.gpuRFlowAppMs);
            }
            if (monoFont) ImGui::PopFont();
        }

        const ImVec2 winMin = ImGui::GetWindowPos();
        ImGuiWindow* curWin = ImGui::GetCurrentWindow();
        const ImVec2 pad = ImGui::GetStyle().WindowPadding;
        const ImVec2 winMax(
            (std::max)(winMin.x + 80.0f * scale, curWin->DC.CursorMaxPos.x + pad.x),
            (std::max)(winMin.y + 24.0f * scale, curWin->DC.CursorMaxPos.y + pad.y));

        if (override == nullptr) {
            lastWinMin_[0] = winMin.x;
            lastWinMin_[1] = winMin.y;
            lastWinMax_[0] = winMax.x;
            lastWinMax_[1] = winMax.y;
            hasLastWinRect_ = true;
            static ImVec2 s_lastRenderedSize(-1.0f, -1.0f);
            const ImVec2 curSize(winMax.x - winMin.x, winMax.y - winMin.y);
            if ((cfg.perfOverlayPosX < 0.0f || cfg.perfOverlayPosY < 0.0f) && !s_isDraggingHud && s_lastRenderedSize.x > 0.0f) {
                if (std::fabs(curSize.x - s_lastRenderedSize.x) > 0.5f || std::fabs(curSize.y - s_lastRenderedSize.y) > 0.5f) {
                    reanchorFrames_ = (std::max)(reanchorFrames_, 2);
                }
            }
            s_lastRenderedSize = curSize;
        }

        dl->ChannelsSetCurrent(0);
        ui_theme::drawWindowBackdropAndChrome(dl, winMin, winMax, style, scale, blurTex, ImGui::GetIO().DisplaySize);
        dl->ChannelsMerge();
    }
    ImGui::End();

    if (chosenFont) {
        ImGui::PopFont();
    }
}

bool PerfTracker::lastOverlayRect(float outMinMax[4]) const {
    if (!hasLastWinRect_ || !outMinMax) return false;
    outMinMax[0] = lastWinMin_[0];
    outMinMax[1] = lastWinMin_[1];
    outMinMax[2] = lastWinMax_[0];
    outMinMax[3] = lastWinMax_[1];
    return true;
}

} // namespace edpe
