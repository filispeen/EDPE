#pragma once

#include <cstdint>

struct ID3D11Device;
struct ID3D12Device;

namespace edpe {

enum class LatencyMode : uint32_t {
    Off = 0,
    On = 1,       // Low Latency (NVAPI Reflex On / sl.reflex / AMD Anti-Lag 2)
    OnBoost = 2   // Low Latency + Boost (NVIDIA clock boost; maps to On on AMD)
};

enum class LatencyBackendKind : uint32_t {
    None = 0,
    NvidiaReflexD3D11 = 1,     // Phase 17.3 (nvapi64.dll)
    NvidiaStreamlineReflex = 2,// Phase 17.4 (delegated to NvidiaStreamlineFgBackend)
    AmdAntiLag2D3D11 = 3,      // Phase 17.3 (ffx_antilag2_dx11.h)
    AmdAntiLag2D3D12 = 4,      // Phase 17.4 (ffx_antilag2_dx12.h)
    IntelXeLLD3D12 = 5         // Phase 17.5 / P2 Research (libxell.dll, D3D12-only)
};

enum class LatencyMarker : uint32_t {
    SimulationStart,
    SimulationEnd,
    InputSample,
    RenderSubmitStart,
    RenderSubmitEnd,
    PresentStart,
    PresentEnd,
    TriggerFlash
};

struct LatencyTelemetry {
    LatencyBackendKind activeBackend = LatencyBackendKind::None;
    LatencyMode activeMode = LatencyMode::Off;
    bool available = false;
    bool active = false;
    bool ownsFrameCap = false;
    bool flashIndicatorSupported = false;
    bool hasDriverTimingBreakdown = false;
    float totalPipelineLatencyMs = 0.0f;
    float simulationMs = 0.0f;
    float renderSubmitMs = 0.0f;
    float driverQueueMs = 0.0f;
    float gpuRenderMs = 0.0f;
    wchar_t statusText[128] = L"Off";
};

class ILatencyBackend {
public:
    virtual ~ILatencyBackend() = default;
    virtual LatencyBackendKind kind() const = 0;
    virtual bool isAvailable() const = 0;
    virtual const wchar_t* unavailableReason() const = 0;
    virtual bool initialize(ID3D11Device* d3d11Dev, ID3D12Device* d3d12Dev = nullptr) = 0;
    virtual void shutdown() = 0;
    virtual void configure(LatencyMode mode, float maxFpsCap, bool fgActive) = 0;
    virtual void sleep(uint64_t nextFrameId) = 0;
    virtual void setMarker(LatencyMarker marker, uint64_t frameId) = 0;
    virtual LatencyTelemetry queryTelemetry() const = 0;
    virtual void abandonForProcessExit() {}
};

} // namespace edpe
