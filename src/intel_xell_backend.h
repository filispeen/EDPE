#pragma once

#include "latency_backend.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>

struct ID3D11Device;
struct ID3D12Device;

namespace edpe {

// Pure C++ mirror of xell_frame_report_t (timestamps in nanoseconds) for header-isolated
// telemetry parsing and unit testing without Intel XeSS SDK headers.
struct XeLLFrameReportSample {
    uint32_t frameId = 0;
    uint64_t simStartNs = 0;
    uint64_t simEndNs = 0;
    uint64_t renderSubmitStartNs = 0;
    uint64_t renderSubmitEndNs = 0;
    uint64_t presentStartNs = 0;
    uint64_t presentEndNs = 0;
};

// Parses up to `count` XeLL nanosecond frame reports into unified LatencyTelemetry.
bool parseXeLLFrameReports(const XeLLFrameReportSample* reports,
                           size_t count,
                           LatencyTelemetry& outTelemetry);

// Injectable mock operations for unit-testing IntelXeLLBackend without libxell.dll or Intel Arc GPU.
struct IntelXeLLOps {
    void* ctx = nullptr;
    int32_t (*createContext)(void* ctx, ID3D12Device* dev12, void** outHandle) = nullptr;
    int32_t (*destroyContext)(void* ctx, void* handle) = nullptr;
    int32_t (*setSleepMode)(void* ctx, void* handle, uint32_t minIntervalUs, bool lowLatency, bool boost) = nullptr;
    int32_t (*sleep)(void* ctx, void* handle, uint32_t frameId) = nullptr;
    int32_t (*addMarkerData)(void* ctx, void* handle, uint32_t frameId, uint32_t markerType) = nullptr;
    int32_t (*getFramesReports)(void* ctx, void* handle, XeLLFrameReportSample* out64) = nullptr;
};

// Phase 17.5 (P2 / Research): Intel Xe Low Latency (XeLL) backend via dynamic libxell.dll.
// Invariant #6 (D3D12-Only Gate):
// - initialize(d3d11Dev, d3d12Dev) MUST return false with a clear unavailableReason() whenever
//   d3d12Dev == nullptr (pure D3D11 / No-FG mode). Never creates its own ID3D12Device.
// - Never activates alongside NvidiaStreamlineReflex or AmdAntiLag2D3D12.
// - Fails open cleanly if libxell.dll is absent or under Wine/Proton/RenderDoc.
class IntelXeLLBackend final : public ILatencyBackend {
public:
    IntelXeLLBackend() = default;
    explicit IntelXeLLBackend(const IntelXeLLOps& customOps);
    ~IntelXeLLBackend() override;

    LatencyBackendKind kind() const override { return LatencyBackendKind::IntelXeLLD3D12; }
    bool isAvailable() const override { return available_.load(std::memory_order_acquire); }
    const wchar_t* unavailableReason() const override { return unavailableReason_; }

    bool initialize(ID3D11Device* d3d11Dev, ID3D12Device* d3d12Dev = nullptr) override;
    void shutdown() override;
    void configure(LatencyMode mode, float maxFpsCap, bool fgActive) override;
    void sleep(uint64_t nextFrameId) override;
    void setMarker(LatencyMarker marker, uint64_t frameId) override;
    LatencyTelemetry queryTelemetry() const override;
    void abandonForProcessExit() override;

    bool isActive() const { return active_.load(std::memory_order_acquire); }

private:
    void pollTelemetryLocked();

    bool useCustomOps_ = false;
    IntelXeLLOps customOps_{};

    void* dllModule_ = nullptr; // HMODULE for dynamically loaded libxell.dll
    void* xellHandle_ = nullptr;

    // Dynamically resolved libxell.dll function pointers (opaque here to isolate ABI types).
    void* fnCreateContext_ = nullptr;
    void* fnDestroyContext_ = nullptr;
    void* fnSetSleepMode_ = nullptr;
    void* fnSleep_ = nullptr;
    void* fnAddMarkerData_ = nullptr;
    void* fnGetFramesReports_ = nullptr;

    std::atomic<bool> available_{false};
    std::atomic<bool> active_{false};
    std::atomic<bool> abandoned_{false};
    std::atomic<LatencyMode> configuredMode_{LatencyMode::Off};
    std::atomic<uint32_t> lastAppliedIntervalUs_{0u};
    bool lastAppliedLowLatency_ = false;
    bool lastAppliedBoost_ = false;
    bool hasAppliedSleepMode_ = false;
    uint64_t lastTelemetryPollTickMs_ = 0;

    mutable std::mutex telemetryMutex_;
    LatencyTelemetry cachedTelemetry_{};
    wchar_t unavailableReason_[160] = L"Not initialized";
};

} // namespace edpe
