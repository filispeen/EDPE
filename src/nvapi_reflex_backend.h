#pragma once

#include "latency_backend.h"

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <windows.h>

namespace edpe {

// Injectable NVAPI ops table for deterministic unit testing without nvapi64.dll.
struct NvapiReflexOps {
    void* ctx = nullptr;
    int (*initialize)(void* ctx) = nullptr;
    int (*unload)(void* ctx) = nullptr;
    int (*setSleepMode)(void* ctx, ID3D11Device* dev, bool lowLatency, bool boost, uint32_t minIntervalUs) = nullptr;
    int (*sleep)(void* ctx, ID3D11Device* dev) = nullptr;
    int (*setLatencyMarker)(void* ctx, ID3D11Device* dev, uint64_t frameId, uint32_t markerType) = nullptr;
    int (*getLatency)(void* ctx, ID3D11Device* dev, LatencyTelemetry* outTelemetry) = nullptr;
};

// Standalone D3D11 NVIDIA Reflex backend dynamically loaded from nvapi64.dll.
// Zero import-table dependency; pairs NvAPI_Initialize/Unload 1:1.
class NvidiaReflexD3D11Backend final : public ILatencyBackend {
public:
    NvidiaReflexD3D11Backend();
    explicit NvidiaReflexD3D11Backend(const NvapiReflexOps& customOps);
    ~NvidiaReflexD3D11Backend() override;

    NvidiaReflexD3D11Backend(const NvidiaReflexD3D11Backend&) = delete;
    NvidiaReflexD3D11Backend& operator=(const NvidiaReflexD3D11Backend&) = delete;

    LatencyBackendKind kind() const override { return LatencyBackendKind::NvidiaReflexD3D11; }
    bool isAvailable() const override { return available_.load(std::memory_order_acquire); }
    const wchar_t* unavailableReason() const override { return unavailableReason_; }

    bool initialize(ID3D11Device* d3d11Dev, ID3D12Device* d3d12Dev = nullptr) override;
    void shutdown() override;
    void configure(LatencyMode mode, float maxFpsCap, bool fgActive) override;
    void sleep(uint64_t nextFrameId) override;
    void setMarker(LatencyMarker marker, uint64_t frameId) override;
    LatencyTelemetry queryTelemetry() const override;
    void abandonForProcessExit() override;

private:
    void failOpen(const wchar_t* reason, int nvStatus);

    bool useCustomOps_ = false;
    NvapiReflexOps customOps_{};

    HMODULE nvapiModule_ = nullptr;
    bool nvapiInitialized_ = false;
    ID3D11Device* d3d11Dev_ = nullptr; // Held with 1 AddRef while initialized

    void* pfnUnload_ = nullptr;
    void* pfnSetSleepMode_ = nullptr;
    void* pfnSleep_ = nullptr;
    void* pfnSetLatencyMarker_ = nullptr;
    void* pfnGetLatency_ = nullptr;

    std::atomic<bool> available_{false};
    std::atomic<bool> active_{false};
    std::atomic<LatencyMode> configuredMode_{LatencyMode::Off};
    bool hasAppliedConfig_ = false;
    bool lastLowLatency_ = false;
    bool lastBoost_ = false;
    std::atomic<uint32_t> lastMinIntervalUs_{0u};

    mutable std::mutex telemetryMutex_;
    mutable std::unique_ptr<struct NvLatencyResultStorage> resultStorage_;
    wchar_t unavailableReason_[128] = L"Not initialized";
};

} // namespace edpe
