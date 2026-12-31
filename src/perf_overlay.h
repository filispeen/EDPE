#pragma once

#include <d3d11.h>
#include <dxgi1_4.h>
#include <wrl/client.h>
#include <string>
#include <cstdint>
#include <array>
#include <thread>
#include <atomic>
#include <chrono>
#include <imgui.h>
#include "ab_perf_telemetry.h"
#include "pacing_metrics.h"
#include "ui_theme.h"

namespace edpe {

enum class ReconStatusKind : uint8_t {
    Inactive = 0,
    Active,
    NoDepth,
    Standby,
    FallbackError
};

// Throttled (15 Hz / 66.67 ms) telemetry snapshot consumed by all text metrics in both overlays
struct CachedTelemetryStats {
    float fps = 0.0f;
    float onePercentLowFps = 0.0f;
    float gameFrametimeMs = 0.0f;
    float upscalerFrametimeMs = 0.0f;
    float totalFrametimeMs = 0.0f;

    uint32_t renderWidth = 0;
    uint32_t renderHeight = 0;
    uint32_t outputWidth = 0;
    uint32_t outputHeight = 0;

    std::wstring gpuName;
    uint32_t gpuUsagePct = 0;
    bool gpuLoadAvailable = false;

    uint64_t vramUsedBytes = 0;
    uint64_t vramTotalBytes = 0;
    uint64_t vramBudgetBytes = 0;
    bool vramBudgetAvailable = false;
    uint32_t vramUsagePct = 0;

    uint32_t cpuUsagePct = 0;
    bool cpuLoadAvailable = false;
    uint64_t ramUsedBytes = 0;
    uint64_t ramTotalBytes = 0;
    uint32_t ramUsagePct = 0;
    bool ramAvailable = false;

    // Pre-formatted strings (updated at 15 Hz / 66.67 ms) for zero-overhead per-frame rendering
    char fpsLine[64]{};
    char fpsNumLine[24]{};
    char lowFpsLine[32]{};
    char statusBadge[24]{};
    int statusSeverity = 0; // 0=Smooth, 1=Dip, 2=Stutter
    char gameFtLine[64]{};
    char upscalerFtLine[64]{};
    char totalFtLine[64]{};
    char upscalerInfoLine[96]{};
    char gpuLine[96]{};
    char vramLine[64]{};
    char cpuLine[64]{};
    char ramLine[64]{};
    char resLine[96]{};
    char reconStatusLine[96]{};
    bool fgActive = false;
    bool fgPaused = false;
    char fgPresentedFpsLine[64]{};
    char fgInfoLine[96]{};
    bool fpsLimitActive = false;
    char fpsLimitInfoLine[96]{};
    float zeroPointOnePercentLowFps = 0.0f;
    float p99FrametimeMs = 0.0f;
    float jitterMs = 0.0f;
    bool hasPacingMetrics = false;
    char pacingDetailLine[64]{};
    bool hasLatencyChip = false;
    char latencyChipLine[96]{};
    bool hasDriverLatencyLine = false;
    char driverLatencyLine[64]{};
    ReconStatusKind reconStatusKind = ReconStatusKind::Inactive;
};

struct PerfTelemetry {
    float fps = 0.0f;
    float totalFrametimeMs = 0.0f;
    float gameFrametimeMs = 0.0f;
    float upscalerFrametimeMs = 0.0f;

    uint32_t renderWidth = 0;
    uint32_t renderHeight = 0;
    uint32_t outputWidth = 0;
    uint32_t outputHeight = 0;

    std::wstring gpuName;
    uint32_t gpuUsagePct = 0;
    bool gpuLoadAvailable = false;

    uint64_t vramUsedBytes = 0;
    uint64_t vramTotalBytes = 0;
    uint64_t vramBudgetBytes = 0;
    bool vramBudgetAvailable = false;
    uint64_t sharedVramUsedBytes = 0;
    bool sharedVramAvailable = false;

    uint32_t cpuUsagePct = 0;
    bool cpuLoadAvailable = false;
    uint64_t ramUsedBytes = 0;
    uint64_t ramTotalBytes = 0;
    uint32_t ramUsagePct = 0;
    bool ramAvailable = false;
};

// Replaces the live upscaler information in the HUD (used when stamping comparison images).
struct PerfOverlayOverride {
    int backendId = 0;        // 0 = none/before reconstruction, 1 = DLSS/DLAA, 2 = FSR, 3 = TAA
    float upscalerMs = 0.0f;  // GPU time of that backend
};

class PerfTracker {
public:
    static PerfTracker& instance();

    void onPresentStart(IDXGISwapChain* swapChain);
    void onPresentEnd();

    const PerfTelemetry& getTelemetry() const { return telemetry_; }
    const CachedTelemetryStats& getCachedTelemetry() const { return cachedStats_; }
    const CachedTelemetryStats& getCachedStats() const { return cachedStats_; }

    void renderOverlay(bool isMenuOpen, int corner, float scale = 1.0f,
                       const PerfOverlayOverride* override = nullptr,
                       ImTextureID blurTex = 0,
                       const ui_theme::FontSet* fonts = nullptr);
    bool lastOverlayRect(float outMinMax[4]) const;
    void initNvml();
    void shutdown();
    void updateCachedStats();
    void refreshCachedStats() { updateCachedStats(); }
    void invalidateResolution() { cachedOutputWidth_ = 0; cachedOutputHeight_ = 0; }
    void requestReanchor() { reanchorFrames_ = 4; }
    FrameWindowSummary takeAbFrameWindowSummary() noexcept;
    void resetAbFrameWindow() noexcept;
    void refreshVramSnapshot(IDXGISwapChain* swapChain);

private:
    PerfTracker();
    ~PerfTracker();

    void updateTelemetry(IDXGISwapChain* swapChain);
    void renderFrametimeGraph(float width, float height, float scale,
                              const ui_theme::ResolvedSurfaceStyle& style,
                              const PerfOverlayOverride* override = nullptr);
    float calculateOnePercentLow() const;

    PerfTelemetry telemetry_{};
    CachedTelemetryStats cachedStats_{};
    std::chrono::steady_clock::time_point lastCacheUpdate_{};

    struct ProfilerDisplaySnapshot {
        float mapMs = 0.0f;
        float omMs = 0.0f;
        float deltaMs = 0.0f;
        float drawMs = 0.0f;
        float upscaleMs = 0.0f;
        float unaccountedMs = 0.0f;
        float gpuDepthCopyMs = 0.0f;
        float gpuMotionMs = 0.0f;
        float gpuResidualFlowMs = 0.0f;
        float gpuColorPrepMs = 0.0f;
        float gpuUpscaleEvalMs = 0.0f;
        float gpuUiCompositeMs = 0.0f;
        float gpuHudBloomMs = 0.0f;
        float gpuWeaponMs = 0.0f;
        float gpuEmissiveMs = 0.0f;
        float gpuVisorDivMs = 0.0f;
        float gpuVisorTmMs = 0.0f;
        float gpuFgDilateMs = 0.0f;
        float gpuTaaPreMs = 0.0f;
        float gpuTaaDivMs = 0.0f;
        float gpuTaaResMs = 0.0f;
        float gpuTaaPostMs = 0.0f;
        float gpuRFlowPyrMs = 0.0f;
        float gpuRFlowSrchMs = 0.0f;
        float gpuRFlowAppMs = 0.0f;
        float gpuEdpeTotalMs = 0.0f;
        bool directColorActive = false;
    };
    ProfilerDisplaySnapshot profilerDisplay_{};

    LARGE_INTEGER perfFreq_{};
    LARGE_INTEGER lastPresentStart_{};
    LARGE_INTEGER lastPresentEnd_{};
    LARGE_INTEGER currentPresentStart_{};

    float smoothedFrametimeMs_ = 16.67f;
    float graphMaxMsSmoothed_ = 20.0f;

    struct FrametimeSample {
        float gameMs = 0.0f;
        float upscalerMs = 0.0f;
        float totalMs = 0.0f;
    };
    static constexpr size_t kFrametimeHistorySize = 360;
    static constexpr size_t kGraphSampleCount = 75;
    std::array<FrametimeSample, kFrametimeHistorySize> frametimeHistory_{};
    PacingMetricsRing pacingRing_{};
    size_t historyIndex_ = 0;
    size_t historyCount_ = 0;

    void resetAdapterCache();

    // Hardware telemetry handles
    bool gpuInfoCached_ = false;
    IDXGISwapChain* cachedSwapChain_ = nullptr;
    Microsoft::WRL::ComPtr<IDXGIAdapter3> cachedAdapter3_;
    bool adapter3Unavailable_ = false;
    bool nonLocalUnavailable_ = false;
    HMODULE nvmlModule_ = nullptr;
    void* nvmlDevice_ = nullptr;
    bool nvmlAvailable_ = false;

    // Dynamic NVML function pointer types
    typedef int (*NvmlInit_t)();
    typedef int (*NvmlShutdown_t)();
    typedef int (*NvmlGetHandle_t)(unsigned int, void**);
    typedef int (*NvmlGetName_t)(void*, char*, unsigned int);
    struct NvmlUtil_t { unsigned int gpu; unsigned int memory; };
    typedef int (*NvmlGetUtil_t)(void*, NvmlUtil_t*);
    struct NvmlMem_t { unsigned long long total; unsigned long long free; unsigned long long used; };
    typedef int (*NvmlGetMem_t)(void*, NvmlMem_t*);

    NvmlGetUtil_t nvmlGetUtil_ = nullptr;
    NvmlGetMem_t nvmlGetMem_ = nullptr;

    // Telemetry rate limiting
    uint32_t cachedOutputWidth_ = 0;
    uint32_t cachedOutputHeight_ = 0;
    LARGE_INTEGER lastTelemetryUpdate_{};
    std::thread nvmlWorkerThread_;
    std::atomic<bool> nvmlRunning_{false};
    std::atomic<uint32_t> cachedGpuUsage_{0};
    CONDITION_VARIABLE nvmlCv_ = CONDITION_VARIABLE_INIT;
    SRWLOCK nvmlLock_ = SRWLOCK_INIT;

    // 4 Hz CPU% (GetSystemTimes delta) state
    uint64_t prevCpuIdle_ = 0;
    uint64_t prevCpuKernel_ = 0;
    uint64_t prevCpuUser_ = 0;
    bool hasPrevCpuTimes_ = false;
    int reanchorFrames_ = 0;
    float lastWinMin_[2]{};
    float lastWinMax_[2]{};
    bool hasLastWinRect_ = false;
    FrameWindowAccumulator abFrameWindow_{};
};

} // namespace edpe
