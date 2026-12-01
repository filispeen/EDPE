#include "perf_overlay.h"
#include "upscaler_backend.h"
#include "fg_integration.h"
#include "frame_limiter.h"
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
    resetAdapterCache();
}

void PerfTracker::resetAdapterCache() {
    cachedAdapter3_.Reset();
    cachedSwapChain_ = nullptr;
    adapter3Unavailable_ = false;
    gpuInfoCached_ = false;
    telemetry_.vramUsedBytes = 0;
    telemetry_.vramBudgetBytes = 0;
    telemetry_.vramBudgetAvailable = false;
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
    if (swapChain && (cachedOutputWidth_ == 0 || cachedOutputHeight_ == 0)) {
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
    const bool uiOrStatsNeeded = cfg.showPerfOverlay || menuOpen || cfg.enableProfiler || cfg.captureOverlayInComparison;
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
    cachedStats_.fpsColor = (cachedStats_.fps >= 58.0f) ? ImVec4(0.2f, 1.0f, 0.2f, 1.0f) :
                            (cachedStats_.fps >= 30.0f) ? ImVec4(1.0f, 0.85f, 0.2f, 1.0f) :
                                                          ImVec4(1.0f, 0.3f, 0.3f, 1.0f);
    snprintf(cachedStats_.fpsLine, sizeof(cachedStats_.fpsLine),
        "FPS: %5.1f | 1%% Low: %5.1f FPS", cachedStats_.fps, cachedStats_.onePercentLowFps);
    snprintf(cachedStats_.fpsNumLine, sizeof(cachedStats_.fpsNumLine), "%.1f", cachedStats_.fps);
    snprintf(cachedStats_.lowFpsLine, sizeof(cachedStats_.lowFpsLine), "%.1f FPS", cachedStats_.onePercentLowFps);

    if (cachedStats_.onePercentLowFps < 30.0f ||
        (cachedStats_.fps > 10.0f && cachedStats_.onePercentLowFps < cachedStats_.fps * 0.55f)) {
        cachedStats_.statusSeverity = 2;
        snprintf(cachedStats_.statusBadge, sizeof(cachedStats_.statusBadge), "Stutter");
    } else if (cachedStats_.onePercentLowFps < 55.0f ||
               (cachedStats_.fps > 10.0f && cachedStats_.onePercentLowFps < cachedStats_.fps * 0.80f)) {
        cachedStats_.statusSeverity = 1;
        snprintf(cachedStats_.statusBadge, sizeof(cachedStats_.statusBadge), "Dip");
    } else {
        cachedStats_.statusSeverity = 0;
        snprintf(cachedStats_.statusBadge, sizeof(cachedStats_.statusBadge), "Smooth");
    }

    const auto fgTel = FgRuntime::instance().telemetry();
    cachedStats_.fgActive = fgTel.active;
    if (fgTel.active) {
        const uint32_t presentedMult = (fgTel.presentedFramesThisCycle > 0)
                                           ? fgTel.presentedFramesThisCycle
                                           : (1u + fgTel.generatedFramesThisCycle);
        const bool interpOnly = !fgTel.pausedForMenu && fgTel.generatedFramesThisCycle > 0 &&
                                presentedMult == fgTel.generatedFramesThisCycle;
        const float presented = (!fgTel.pausedForMenu && fgTel.generatedFramesThisCycle > 0)
                                    ? cachedStats_.fps * static_cast<float>(presentedMult)
                                    : cachedStats_.fps;
        snprintf(cachedStats_.fgPresentedFpsLine, sizeof(cachedStats_.fgPresentedFpsLine),
            interpOnly ? "Presented FPS (+FG): %5.1f (x%u interp)"
                       : "Presented FPS (+FG): %5.1f (x%u)",
            presented, presentedMult);
        const char* fgName = (fgTel.activeBackend == FrameGenerationBackend::NvidiaDlssG)
                                 ? "NVIDIA DLSS-G"
                                 : (fgTel.activeBackend == FrameGenerationBackend::AmdFsrFg ? "AMD FSR FG" : "Off");
        if (fgTel.pausedForMenu) {
            snprintf(cachedStats_.fgInfoLine, sizeof(cachedStats_.fgInfoLine), "%s (Paused/Menu)", fgName);
        } else {
            snprintf(cachedStats_.fgInfoLine, sizeof(cachedStats_.fgInfoLine),
                interpOnly ? "%s (x%u interp | Copy %.2f ms)" : "%s (x%u | Copy %.2f ms)",
                fgName, presentedMult, fgTel.d3d12CopyMs);
        }
    } else {
        cachedStats_.fgPresentedFpsLine[0] = '\0';
        snprintf(cachedStats_.fgInfoLine, sizeof(cachedStats_.fgInfoLine), "Off");
    }

    const auto flStats = FrameLimiter::instance().getStats();
    cachedStats_.fpsLimitActive = flStats.enabled;
    if (flStats.enabled) {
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
                    "%.0f FPS (Async | Wait %4.2f ms)", flStats.targetFps, flStats.lastWaitMs);
            } else {
                snprintf(cachedStats_.fpsLimitInfoLine, sizeof(cachedStats_.fpsLimitInfoLine),
                    "%.1f FPS (Async | Wait %4.2f ms)", flStats.targetFps, flStats.lastWaitMs);
            }
        }
    } else {
        cachedStats_.fpsLimitInfoLine[0] = '\0';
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
        if (isTaa) {
            snprintf(cachedStats_.upscalerInfoLine, sizeof(cachedStats_.upscalerInfoLine), "Modded TAA (%.1f%%)", scalePct);
        } else if (isBasicTaa) {
            snprintf(cachedStats_.upscalerInfoLine, sizeof(cachedStats_.upscalerInfoLine), "TAA (%.1f%%)", scalePct);
        } else if (isAmd) {
            snprintf(cachedStats_.upscalerInfoLine, sizeof(cachedStats_.upscalerInfoLine), "%s (%.1f%%)",
                isSr ? "AMD FSR SR" : "AMD FSR Native AA", scalePct);
        } else {
            snprintf(cachedStats_.upscalerInfoLine, sizeof(cachedStats_.upscalerInfoLine), "%s (%.1f%%)",
                isSr ? "NVIDIA DLSS" : "NVIDIA DLAA", scalePct);
        }
    } else {
        snprintf(cachedStats_.upscalerInfoLine, sizeof(cachedStats_.upscalerInfoLine), "Bypass (Native) (100.0%%)");
    }

    char gpuNameUtf8[128]{};
    WideCharToMultiByte(CP_UTF8, 0, cachedStats_.gpuName.c_str(), -1, gpuNameUtf8, sizeof(gpuNameUtf8), nullptr, nullptr);
    const char* gpuDisplayName = gpuNameUtf8[0] ? gpuNameUtf8 : "Direct3D 11 Adapter";
    if (cachedStats_.gpuLoadAvailable) {
        if (cachedStats_.gpuUsagePct >= 100) {
            snprintf(cachedStats_.gpuLine, sizeof(cachedStats_.gpuLine), "%s (100%%)", gpuDisplayName);
        } else if (cachedStats_.gpuUsagePct >= 10) {
            snprintf(cachedStats_.gpuLine, sizeof(cachedStats_.gpuLine), "%s (%u%%) ", gpuDisplayName, cachedStats_.gpuUsagePct);
        } else {
            snprintf(cachedStats_.gpuLine, sizeof(cachedStats_.gpuLine), "%s (%u%%)  ", gpuDisplayName, cachedStats_.gpuUsagePct);
        }
    } else {
        snprintf(cachedStats_.gpuLine, sizeof(cachedStats_.gpuLine), "%s (N/A) ", gpuDisplayName);
    }

    if (cachedStats_.vramTotalBytes > 0) {
        const double usedGb = static_cast<double>(cachedStats_.vramUsedBytes) / (1024.0 * 1024.0 * 1024.0);
        const double totalGb = static_cast<double>(cachedStats_.vramTotalBytes) / (1024.0 * 1024.0 * 1024.0);
        const unsigned pct = static_cast<unsigned>(100.0 * static_cast<double>(cachedStats_.vramUsedBytes) / static_cast<double>(cachedStats_.vramTotalBytes));
        cachedStats_.vramUsagePct = std::min(100u, pct);
        if (pct >= 100) {
            snprintf(cachedStats_.vramLine, sizeof(cachedStats_.vramLine), "%.2f / %.2f GB (100%%)", usedGb, totalGb);
        } else if (pct >= 10) {
            snprintf(cachedStats_.vramLine, sizeof(cachedStats_.vramLine), "%.2f / %.2f GB (%u%%)", usedGb, totalGb, pct);
        } else {
            snprintf(cachedStats_.vramLine, sizeof(cachedStats_.vramLine), "%.2f / %.2f GB (%u%%)", usedGb, totalGb, pct);
        }
    } else if (cachedStats_.vramUsedBytes > 0) {
        const double usedMb = static_cast<double>(cachedStats_.vramUsedBytes) / (1024.0 * 1024.0);
        cachedStats_.vramUsagePct = 0;
        snprintf(cachedStats_.vramLine, sizeof(cachedStats_.vramLine), "%.1f MB", usedMb);
    } else {
        cachedStats_.vramUsagePct = 0;
        snprintf(cachedStats_.vramLine, sizeof(cachedStats_.vramLine), "N/A");
    }

    if (cachedStats_.cpuLoadAvailable) {
        snprintf(cachedStats_.cpuLine, sizeof(cachedStats_.cpuLine), "%u%%", cachedStats_.cpuUsagePct);
    } else {
        snprintf(cachedStats_.cpuLine, sizeof(cachedStats_.cpuLine), "N/A");
    }

    if (cachedStats_.ramAvailable && cachedStats_.ramTotalBytes > 0) {
        const double usedGb = static_cast<double>(cachedStats_.ramUsedBytes) / (1024.0 * 1024.0 * 1024.0);
        const double totalGb = static_cast<double>(cachedStats_.ramTotalBytes) / (1024.0 * 1024.0 * 1024.0);
        snprintf(cachedStats_.ramLine, sizeof(cachedStats_.ramLine), "%.1f / %.1f GB (%u%%)",
                 usedGb, totalGb, cachedStats_.ramUsagePct);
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
    const uint32_t dsvBinds = ContextCensusGetDsvBinds();
    const bool isReconActive = nvidia_active ? edpe::NgxContext::has_evaluated()
                                            : (upscaler.isReconstructionActive() && upscaler.hasEvaluated());

    if (backend_active) {
        const char* backendName = (taa_active || basic_taa_active) ? "Native D3D11" : (amd_active ? "AMD" : "NVIDIA");
        const char* techName = taa_active
            ? (isSr ? "Modded TAA Super Resolution" : "Modded TAA Native AA")
            : (basic_taa_active
                ? (isSr ? "TAA Super Resolution" : "TAA Native AA")
                : (amd_active ? (isSr ? "FSR Super Resolution" : "FSR Native AA")
                              : (isSr ? "DLSS Super Resolution" : "DLAA")));
        if (isReconActive) {
            cachedStats_.reconStatusColor = ImVec4(0.2f, 1.0f, 0.2f, 1.0f);
            snprintf(cachedStats_.reconStatusLine, sizeof(cachedStats_.reconStatusLine),
                "Reconstruction: %s %s Active", backendName, techName);
        } else if (dsvBinds == 0) {
            cachedStats_.reconStatusColor = ImVec4(1.0f, 0.8f, 0.2f, 1.0f);
            snprintf(cachedStats_.reconStatusLine, sizeof(cachedStats_.reconStatusLine),
                "Reconstruction: %s %s (Initialized, no depth found)", backendName, techName);
        } else {
            cachedStats_.reconStatusColor = ImVec4(0.7f, 0.7f, 0.7f, 1.0f);
            snprintf(cachedStats_.reconStatusLine, sizeof(cachedStats_.reconStatusLine),
                "Reconstruction: %s %s (Standby)", backendName, techName);
        }
    } else {
        cachedStats_.reconStatusColor = ImVec4(0.85f, 0.85f, 0.85f, 1.0f);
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
        profilerDisplay_.gpuEdpeTotalMs =
            profilerDisplay_.gpuDepthCopyMs + profilerDisplay_.gpuMotionMs +
            profilerDisplay_.gpuResidualFlowMs +
            profilerDisplay_.gpuColorPrepMs + profilerDisplay_.gpuUpscaleEvalMs +
            profilerDisplay_.gpuUiCompositeMs + profilerDisplay_.gpuHudBloomMs;
        profilerDisplay_.directColorActive = prof.isDirectColorActive();
    }
}

void PerfTracker::updateTelemetry(IDXGISwapChain* swapChain) {
    if (!swapChain) return;

    DXGI_SWAP_CHAIN_DESC scDesc{};
    if (SUCCEEDED(swapChain->GetDesc(&scDesc))) {
        cachedOutputWidth_ = scDesc.BufferDesc.Width;
        cachedOutputHeight_ = scDesc.BufferDesc.Height;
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
        if (SUCCEEDED(cachedAdapter3_->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &memInfo))) {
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
        } else {
            // Latch unavailability so older DXVK/Wine builds do not re-query every tick.
            cachedAdapter3_.Reset();
            adapter3Unavailable_ = true;
            telemetry_.vramUsedBytes = 0;
            telemetry_.vramBudgetBytes = 0;
            telemetry_.vramBudgetAvailable = false;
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
                                       const PerfOverlayOverride* /*override*/) {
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
    if (style.preset != ui_theme::UiPreset::MinimalGlass) {
        drawList->AddRect(pMin, pMax, ImGui::ColorConvertFloat4ToU32(pal.borderSubtle), r);
    }

    const size_t totalCount = historyCount_;
    const size_t count = (std::min)(totalCount, kGraphSampleCount);
    const size_t startIndex = (historyIndex_ + kFrametimeHistorySize - count) % kFrametimeHistorySize;

    float maxMs = 20.0f;
    for (size_t i = 0; i < count; ++i) {
        const auto& s = frametimeHistory_[(startIndex + i) % kFrametimeHistorySize];
        if (s.totalMs > maxMs) maxMs = s.totalMs;
        if (s.gameMs > maxMs) maxMs = s.gameMs;
    }
    maxMs = (std::min)(std::ceil((maxMs * 1.16f) / 5.0f) * 5.0f, 120.0f);
    if (maxMs < 20.0f) maxMs = 20.0f;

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

    if (graphHeight >= 38.0f * scale) {
        static constexpr float kRefs[4] = { 66.7f, 33.3f, 16.6f, 8.3f };
        static constexpr const char* kRefLabels[4] = { "66.7ms", "33.3ms", "16.6ms", "8.3ms" };
        float lastLabelY = -999.0f;
        const ImU32 gridCol = ImGui::ColorConvertFloat4ToU32(pal.chartGrid);
        const ImU32 lblCol = ImGui::ColorConvertFloat4ToU32(pal.textMuted);
        for (int rIdx = 0; rIdx < 4; ++rIdx) {
            const float ms = kRefs[rIdx];
            if (ms >= maxMs * 0.92f || ms <= maxMs * 0.12f) continue;
            const float y = bottomY - (ms / maxMs) * innerH;
            drawDashedHLine(y, gridCol, 3.0f * scale, 3.0f * scale);
            if (std::fabs(y - lastLabelY) >= 13.0f * scale && y > pMin.y + 9.0f * scale && y < pMax.y - 4.0f * scale) {
                const ImVec2 sz = ImGui::CalcTextSize(kRefLabels[rIdx]);
                drawList->AddText(ImVec2(pMax.x - sz.x - 4.0f * scale, y - sz.y), lblCol, kRefLabels[rIdx]);
                lastLabelY = y;
            }
        }
    }

    if (count < 2) return;

    const ImU32 colTotalTop = ImGui::ColorConvertFloat4ToU32(ImVec4(pal.chartTotal.x, pal.chartTotal.y, pal.chartTotal.z, 0.24f));
    const ImU32 colTotalBot = ImGui::ColorConvertFloat4ToU32(ImVec4(pal.chartTotal.x, pal.chartTotal.y, pal.chartTotal.z, 0.02f));
    const ImU32 colTotal    = ImGui::ColorConvertFloat4ToU32(pal.chartTotal);
    const ImU32 colGame     = ImGui::ColorConvertFloat4ToU32(pal.chartGame);
    const ImU32 colUpscaler = ImGui::ColorConvertFloat4ToU32(pal.chartUpscaler);

    // Translucent gradient area under Total frametime
    for (size_t i = 0; i < count - 1; ++i) {
        const auto& s0 = frametimeHistory_[(startIndex + i) % kFrametimeHistorySize];
        const auto& s1 = frametimeHistory_[(startIndex + i + 1) % kFrametimeHistorySize];
        const float x0 = pMin.x + (static_cast<float>(i) / static_cast<float>(count - 1)) * graphWidth;
        const float x1 = pMin.x + (static_cast<float>(i + 1) / static_cast<float>(count - 1)) * graphWidth;
        const float y0 = bottomY - ((std::clamp)(s0.totalMs, 0.0f, maxMs) / maxMs) * innerH;
        const float y1 = bottomY - ((std::clamp)(s1.totalMs, 0.0f, maxMs) / maxMs) * innerH;
        drawList->AddQuadFilled(ImVec2(x0, y0), ImVec2(x1, y1),
                                ImVec2(x1, pMax.y), ImVec2(x0, pMax.y),
                                colTotalTop);
        // Blend bottom fade subtly over lower strip
        const float midY0 = y0 + (pMax.y - y0) * 0.65f;
        const float midY1 = y1 + (pMax.y - y1) * 0.65f;
        drawList->AddQuadFilled(ImVec2(x0, midY0), ImVec2(x1, midY1),
                                ImVec2(x1, pMax.y), ImVec2(x0, pMax.y),
                                colTotalBot);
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

    plotSeries([](const FrametimeSample& s) { return s.upscalerMs; }, colUpscaler, 1.2f);
    plotSeries([](const FrametimeSample& s) { return s.gameMs; }, colGame, 1.15f);
    plotSeries([](const FrametimeSample& s) { return s.totalMs; }, colTotal, 1.7f);
}

void PerfTracker::renderOverlay(bool isMenuOpen, int corner, float scale,
                                const PerfOverlayOverride* override,
                                ImTextureID blurTex,
                                const ui_theme::FontSet* fonts) {
    auto& cfg = edpe::Config::instance();
    const auto app = ui_theme::resolveAppearance(cfg);
    const auto& style = app.hud;
    const auto& pal = style.palette;

    // Never run frost backdrop during offscreen comparison HUD stamping.
    if (override != nullptr) {
        blurTex = 0;
    }

    const float PAD = 12.0f;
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

    static int s_lastCorner = -1;
    static bool s_wasCustomPos = false;
    const bool cornerChanged = (s_lastCorner != corner);
    const bool snapToCorner = (s_wasCustomPos && cfg.perfOverlayPosX < 0.0f) || (cfg.perfOverlayPosX < 0.0f && cornerChanged);
    s_lastCorner = corner;

    if (cfg.perfOverlayPosX >= 0.0f && cfg.perfOverlayPosY >= 0.0f) {
        ImGui::SetNextWindowPos(ImVec2(cfg.perfOverlayPosX, cfg.perfOverlayPosY), isMenuOpen ? ImGuiCond_Appearing : ImGuiCond_Always);
        s_wasCustomPos = true;
    } else {
        ImGui::SetNextWindowPos(windowPos, (!isMenuOpen || snapToCorner) ? ImGuiCond_Always : ImGuiCond_Appearing, windowPivot);
        s_wasCustomPos = false;
    }

    static float s_maxOverlayWidth = 0.0f;
    static float s_lastScale = -1.0f;
    static int s_lastBackend = -1;
    static int s_lastPreset = -1;
    static int s_lastHudLayout = -1;
    static uint32_t s_lastModSig = 0;
    static bool s_lastFpsLimitActive = false;
    const int curBackend = static_cast<int>(edpe::UpscalerManager::instance().getBackend());
    const uint32_t modSig = (style.modHeader ? 1u : 0u) | (style.modFt ? 2u : 0u) |
                            (style.modGraph ? 4u : 0u) | (style.modSpecs ? 8u : 0u) |
                            (style.modMeters ? 16u : 0u) | (cachedStats_.fgActive ? 32u : 0u);
    if (std::fabs(scale - s_lastScale) > 0.01f || curBackend != s_lastBackend ||
        cfg.uiPreset != s_lastPreset || static_cast<int>(style.hudLayout) != s_lastHudLayout ||
        modSig != s_lastModSig || cachedStats_.fpsLimitActive != s_lastFpsLimitActive) {
        s_maxOverlayWidth = 0.0f;
        s_lastScale = scale;
        s_lastBackend = curBackend;
        s_lastPreset = cfg.uiPreset;
        s_lastHudLayout = static_cast<int>(style.hudLayout);
        s_lastModSig = modSig;
        s_lastFpsLimitActive = cachedStats_.fpsLimitActive;
    }
    if (s_maxOverlayWidth > 0.0f && style.hudLayout != ui_theme::HudLayout::Pill && style.hudLayout != ui_theme::HudLayout::BarBottom) {
        ImGui::SetNextWindowSizeConstraints(ImVec2(s_maxOverlayWidth, 0.0f), ImVec2(FLT_MAX, FLT_MAX));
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
    if (chosenFont) {
        ImGui::PushFont(chosenFont, 0.0f);
    }

    if (ImGui::Begin("##EDPE_PerfOverlay", nullptr, windowFlags)) {
        const float curW = ImGui::GetWindowWidth();
        if (curW > s_maxOverlayWidth && style.hudLayout != ui_theme::HudLayout::Pill && style.hudLayout != ui_theme::HudLayout::BarBottom) {
            s_maxOverlayWidth = curW;
        }

        if (isMenuOpen) {
            static bool s_isDraggingHud = false;
            if ((ImGui::IsWindowHovered() || ImGui::IsWindowFocused()) && ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
                s_isDraggingHud = true;
            }
            if (s_isDraggingHud && ImGui::IsMouseReleased(ImGuiMouseButton_Left)) {
                const ImVec2 curPos = ImGui::GetWindowPos();
                if (std::fabs(curPos.x - cfg.perfOverlayPosX) > 0.5f || std::fabs(curPos.y - cfg.perfOverlayPosY) > 0.5f) {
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
        const ImVec4 sevCol = (cachedStats_.statusSeverity == 2) ? pal.statusCrit
                            : ((cachedStats_.statusSeverity == 1) ? pal.statusWarn : pal.statusGood);
        const ImVec4 sevBg  = (cachedStats_.statusSeverity == 2) ? pal.statusCritBg
                            : ((cachedStats_.statusSeverity == 1) ? pal.statusWarnBg : pal.statusGoodBg);

        char fpsBuf[24]{};
        char lowBuf[32]{};
        if (override) {
            snprintf(fpsBuf, sizeof(fpsBuf), "%.1f", telemetry_.fps);
            snprintf(lowBuf, sizeof(lowBuf), "%.1f FPS", telemetry_.fps);
        } else {
            snprintf(fpsBuf, sizeof(fpsBuf), "%s", cachedStats_.fpsNumLine);
            snprintf(lowBuf, sizeof(lowBuf), "%s", cachedStats_.lowFpsLine);
        }

        auto renderHeaderBlock = [&](float availWidth) {
            if (!style.modHeader) return;
            const char* titleTxt = style.uppercaseHeaders ? "EDPE PERFORMANCE HUD" : "EDPE Performance HUD";
            ImGui::TextColored(pal.textSecondary, "%s", titleTxt);
            const char* pillTxt = override ? "Capture" : (cachedStats_.statusBadge[0] ? cachedStats_.statusBadge : "Smooth");
            const ImVec2 pillTextSz = ImGui::CalcTextSize(pillTxt);
            const float pillW = pillTextSz.x + 18.0f * scale;
            const float pillH = pillTextSz.y + 4.0f * scale;
            if (availWidth > pillW + ImGui::GetItemRectSize().x + 12.0f * scale) {
                ImGui::SameLine();
                ImGui::SetCursorPosX(ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x - pillW);
            } else {
                ImGui::SameLine(0.0f, 10.0f * scale);
            }
            const ImVec2 pPos = ImGui::GetCursorScreenPos();
            dl->AddRectFilled(pPos, ImVec2(pPos.x + pillW, pPos.y + pillH),
                              ImGui::ColorConvertFloat4ToU32(sevBg), pillH * 0.5f);
            dl->AddCircleFilled(ImVec2(pPos.x + 7.0f * scale, pPos.y + pillH * 0.5f), 3.0f * scale,
                                ImGui::ColorConvertFloat4ToU32(sevCol), 12);
            dl->AddText(ImVec2(pPos.x + 13.0f * scale, pPos.y + 2.0f * scale),
                        ImGui::ColorConvertFloat4ToU32(sevCol), pillTxt);
            ImGui::Dummy(ImVec2(pillW, pillH));
            if (style.preset != ui_theme::UiPreset::MinimalGlass) {
                const ImVec2 winMin = ImGui::GetWindowPos();
                const float yLine = ImGui::GetCursorScreenPos().y + 1.0f;
                dl->AddLine(ImVec2(winMin.x + 10.0f * scale, yLine),
                            ImVec2(winMin.x + (std::max)(availWidth, ImGui::GetWindowWidth()) - 10.0f * scale, yLine),
                            ImGui::ColorConvertFloat4ToU32(pal.borderSubtle), 1.0f);
                ImGui::Dummy(ImVec2(0.0f, 3.0f * scale));
            }
        };

        auto renderKpiBlock = [&](bool compact) {
            const float baseFontSize = ImGui::GetStyle().FontSizeBase > 0.0f ? ImGui::GetStyle().FontSizeBase : 13.0f;
            ImGui::BeginGroup();
            const ImVec4 kpiCol = override ? pal.statusGood : sevCol;
            ImGui::PushFont(nullptr, baseFontSize * style.hudFpsScale);
            const ImVec2 fpsPos = ImGui::GetCursorScreenPos();
            const ImVec2 fpsSz = ImGui::CalcTextSize(fpsBuf);
            ui_theme::drawTextShadowed(dl, ImGui::GetFont(), ImGui::GetFontSize(), fpsPos,
                                       ImGui::ColorConvertFloat4ToU32(kpiCol), fpsBuf, shadowTxt);
            ImGui::Dummy(fpsSz);
            ImGui::PopFont();

            ImGui::SameLine(0.0f, 4.0f * scale);
            ImGui::SetCursorPosY(ImGui::GetCursorPosY() + (fpsSz.y - ImGui::GetTextLineHeight()) * 0.72f);
            ImGui::TextColored(pal.textSecondary, "FPS");

            ImGui::SameLine(0.0f, compact ? 10.0f * scale : 18.0f * scale);
            ImGui::BeginGroup();
            ImGui::TextColored(pal.textMuted, "1%% LOW");
            ImGui::TextColored(sevCol, "%s", lowBuf);
            ImGui::EndGroup();

            if (!override && cachedStats_.fgActive && cachedStats_.fgPresentedFpsLine[0]) {
                ImGui::TextColored(pal.accentPrimary, "%s", cachedStats_.fgPresentedFpsLine);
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
                snprintf(gameBuf, sizeof(gameBuf), "%5.2f ms", shownGameMs);
                snprintf(upBuf, sizeof(upBuf), "%5.2f ms", override->upscalerMs);
                snprintf(totBuf, sizeof(totBuf), "%5.2f ms", telemetry_.totalFrametimeMs);
            } else {
                snprintf(gameBuf, sizeof(gameBuf), "%5.2f ms", cachedStats_.gameFrametimeMs);
                snprintf(upBuf, sizeof(upBuf), "%5.2f ms",
                         (UpscalerManager::instance().isReconstructionActive() && cachedStats_.upscalerFrametimeMs > 0.0f)
                             ? cachedStats_.upscalerFrametimeMs : 0.0f);
                snprintf(totBuf, sizeof(totBuf), "%5.2f ms", cachedStats_.totalFrametimeMs);
            }

            auto drawFtRow = [&](const char* lbl, const char* val, ImVec4 swatchCol, ImVec4 valCol) {
                const ImVec2 p = ImGui::GetCursorScreenPos();
                const float sw = 7.0f * scale;
                const float lineH = ImGui::GetTextLineHeight();
                dl->AddRectFilled(ImVec2(p.x, p.y + (lineH - sw) * 0.5f),
                                  ImVec2(p.x + sw, p.y + (lineH + sw) * 0.5f),
                                  ImGui::ColorConvertFloat4ToU32(swatchCol), 2.0f * scale);
                ImGui::SetCursorScreenPos(ImVec2(p.x + sw + 6.0f * scale, p.y));
                ImGui::TextColored(pal.textSecondary, "%s", lbl);
                const float valW = ImGui::CalcTextSize(val).x;
                ImGui::SameLine();
                ImGui::SetCursorScreenPos(ImVec2(p.x + rowW - valW, p.y));
                ImGui::TextColored(valCol, "%s", val);
            };

            ImGui::BeginGroup();
            drawFtRow("Game",     gameBuf, pal.chartGame,     pal.textPrimary);
            drawFtRow("Upscaler", upBuf,   pal.chartUpscaler, pal.chartUpscaler);
            drawFtRow("Total",    totBuf,  pal.chartTotal,    pal.chartTotal);
            ImGui::EndGroup();
        };

        auto renderSpecRowWithBar = [&](const char* key, const char* val, ImVec4 valCol,
                                        bool showBar, float frac, ImVec4 barCol, float colW) {
            const ImVec2 p = ImGui::GetCursorScreenPos();
            ImGui::TextColored(pal.textMuted, "%s", key);
            const float vw = ImGui::CalcTextSize(val).x;
            ImGui::SameLine();
            ImGui::SetCursorScreenPos(ImVec2((std::max)(ImGui::GetCursorScreenPos().x + 8.0f * scale, p.x + colW - vw), p.y));
            ImGui::TextColored(valCol, "%s", val);
            if (showBar && style.modMeters) {
                ImGui::PushItemWidth(colW);
                ui_theme::drawLoadBar(frac, ImGui::ColorConvertFloat4ToU32(barCol), style, scale);
                ImGui::PopItemWidth();
            }
        };

        auto renderSpecsBlock = [&](float colW, bool twoColGrid) {
            if (!style.modSpecs) return;
            const char* upStr = override
                ? (override->backendId >= 0 ? "Comparison Capture" : "Off (Before recon)")
                : cachedStats_.upscalerInfoLine;
            const char* limStr = (!override && cachedStats_.fpsLimitActive) ? cachedStats_.fpsLimitInfoLine : "Off";

            if (twoColGrid) {
                if (ImGui::BeginTable("##HudSpecsGrid", 2, ImGuiTableFlags_None)) {
                    ImGui::TableSetupColumn("C0", ImGuiTableColumnFlags_WidthFixed, colW);
                    ImGui::TableSetupColumn("C1", ImGuiTableColumnFlags_WidthFixed, colW);

                    ImGui::TableNextRow();
                    ImGui::TableSetColumnIndex(0);
                    renderSpecRowWithBar("Upscaler", upStr, pal.statusGood, false, 0.0f, pal.accentPrimary, colW - 8.0f * scale);
                    ImGui::TableSetColumnIndex(1);
                    renderSpecRowWithBar("GPU", cachedStats_.gpuLine, pal.textPrimary,
                                         cachedStats_.gpuLoadAvailable, cachedStats_.gpuUsagePct / 100.0f, pal.accentPrimary, colW - 8.0f * scale);

                    ImGui::TableNextRow();
                    ImGui::TableSetColumnIndex(0);
                    renderSpecRowWithBar("VRAM", cachedStats_.vramLine, pal.textPrimary,
                                         cachedStats_.vramTotalBytes > 0, cachedStats_.vramUsagePct / 100.0f, pal.statusGood, colW - 8.0f * scale);
                    ImGui::TableSetColumnIndex(1);
                    renderSpecRowWithBar("CPU", cachedStats_.cpuLine, pal.textPrimary,
                                         cachedStats_.cpuLoadAvailable, cachedStats_.cpuUsagePct / 100.0f, pal.accentPrimary, colW - 8.0f * scale);

                    ImGui::TableNextRow();
                    ImGui::TableSetColumnIndex(0);
                    renderSpecRowWithBar("RAM", cachedStats_.ramLine, pal.textPrimary,
                                         cachedStats_.ramAvailable, cachedStats_.ramUsagePct / 100.0f, pal.accentPrimary, colW - 8.0f * scale);
                    ImGui::TableSetColumnIndex(1);
                    if (cachedStats_.fgActive) {
                        renderSpecRowWithBar("FG", cachedStats_.fgInfoLine, pal.accentPrimary, false, 0.0f, pal.accentPrimary, colW - 8.0f * scale);
                    } else {
                        renderSpecRowWithBar("Limit", limStr, pal.textPrimary, false, 0.0f, pal.accentPrimary, colW - 8.0f * scale);
                    }
                    ImGui::EndTable();
                }
            } else {
                ImGui::BeginGroup();
                renderSpecRowWithBar("Upscaler", upStr, pal.statusGood, false, 0.0f, pal.accentPrimary, colW);
                renderSpecRowWithBar("GPU", cachedStats_.gpuLine, pal.textPrimary,
                                     cachedStats_.gpuLoadAvailable, cachedStats_.gpuUsagePct / 100.0f, pal.accentPrimary, colW);
                renderSpecRowWithBar("VRAM", cachedStats_.vramLine, pal.textPrimary,
                                     cachedStats_.vramTotalBytes > 0, cachedStats_.vramUsagePct / 100.0f, pal.statusGood, colW);
                renderSpecRowWithBar("CPU", cachedStats_.cpuLine, pal.textPrimary,
                                     cachedStats_.cpuLoadAvailable, cachedStats_.cpuUsagePct / 100.0f, pal.accentPrimary, colW);
                renderSpecRowWithBar("RAM", cachedStats_.ramLine, pal.textPrimary,
                                     cachedStats_.ramAvailable, cachedStats_.ramUsagePct / 100.0f, pal.accentPrimary, colW);
                if (cachedStats_.fgActive) {
                    renderSpecRowWithBar("Frame Gen", cachedStats_.fgInfoLine, pal.accentPrimary, false, 0.0f, pal.accentPrimary, colW);
                }
                if (cachedStats_.fpsLimitActive && !override) {
                    renderSpecRowWithBar("Limit", limStr, pal.textPrimary, false, 0.0f, pal.accentPrimary, colW);
                }
                ImGui::EndGroup();
            }
        };

        const ui_theme::HudLayout layout = style.hudLayout;
        if (layout == ui_theme::HudLayout::Pill || layout == ui_theme::HudLayout::BarBottom) {
            const float ftW = 148.0f * scale;
            const float graphW = (layout == ui_theme::HudLayout::BarBottom ? 180.0f : 152.0f) * scale;
            const float graphH = (layout == ui_theme::HudLayout::BarBottom ? 52.0f : 42.0f) * scale;
            const float specColW = (layout == ui_theme::HudLayout::BarBottom ? 210.0f : 230.0f) * scale;

            if (style.modHeader) {
                renderHeaderBlock(340.0f * scale);
            }

            renderKpiBlock(true);

            if (style.modFt) {
                ImGui::SameLine(0.0f, 14.0f * scale);
                renderFrametimesBlock(ftW);
            }
            if (style.modGraph) {
                ImGui::SameLine(0.0f, 14.0f * scale);
                renderFrametimeGraph(graphW, graphH, scale, style, override);
            }
            if (style.modSpecs) {
                ImGui::SameLine(0.0f, 14.0f * scale);
                const ImVec2 divP = ImGui::GetCursorScreenPos();
                dl->AddLine(ImVec2(divP.x, divP.y),
                            ImVec2(divP.x, divP.y + (std::max)(graphH, 48.0f * scale)),
                            ImGui::ColorConvertFloat4ToU32(pal.borderSubtle), 1.0f);
                ImGui::SetCursorScreenPos(ImVec2(divP.x + 12.0f * scale, divP.y));
                renderSpecsBlock(layout == ui_theme::HudLayout::BarBottom ? specColW : 240.0f * scale,
                                 layout == ui_theme::HudLayout::BarBottom);
            }
        } else if (layout == ui_theme::HudLayout::Split2Col) {
            const float leftW = 216.0f * scale;
            const float rightW = 236.0f * scale;
            renderHeaderBlock(leftW + rightW + 24.0f * scale);

            ImGui::BeginGroup();
            renderKpiBlock(true);
            if (style.modFt) {
                ImGui::Spacing();
                renderFrametimesBlock(leftW);
            }
            if (style.modGraph) {
                ImGui::Spacing();
                renderFrametimeGraph(leftW, 68.0f * scale, scale, style, override);
            }
            ImGui::EndGroup();

            if (style.modSpecs) {
                ImGui::SameLine(0.0f, 12.0f * scale);
                const ImVec2 divP = ImGui::GetCursorScreenPos();
                const float colH = ImGui::GetItemRectSize().y;
                dl->AddLine(ImVec2(divP.x, divP.y), ImVec2(divP.x, divP.y + colH),
                            ImGui::ColorConvertFloat4ToU32(pal.borderSubtle), 1.0f);
                ImGui::SetCursorScreenPos(ImVec2(divP.x + 12.0f * scale, divP.y));
                renderSpecsBlock(rightW, false);
            }
        } else if (layout == ui_theme::HudLayout::Micro) {
            const float microW = 196.0f * scale;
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
                renderSpecsBlock(microW, false);
            }
        } else {
            // Vertical (full card)
            const float cardW = 286.0f * scale;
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
                renderSpecsBlock(cardW, false);
            }
        }

        if (cfg.enableProfiler && style.hudLayout != ui_theme::HudLayout::Pill &&
            style.hudLayout != ui_theme::HudLayout::BarBottom) {
            ImGui::Separator();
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
        }

        const ImVec2 winMin = ImGui::GetWindowPos();
        ImGuiWindow* curWin = ImGui::GetCurrentWindow();
        const ImVec2 pad = ImGui::GetStyle().WindowPadding;
        const ImVec2 winMax(
            (std::max)(winMin.x + curWin->Size.x, curWin->DC.CursorMaxPos.x + pad.x),
            (std::max)(winMin.y + 24.0f * scale, curWin->DC.CursorMaxPos.y + pad.y));

        dl->ChannelsSetCurrent(0);
        ui_theme::drawWindowBackdropAndChrome(dl, winMin, winMax, style, scale, blurTex, ImGui::GetIO().DisplaySize);
        dl->ChannelsMerge();
    }
    ImGui::End();

    if (chosenFont) {
        ImGui::PopFont();
    }
}

} // namespace edpe
