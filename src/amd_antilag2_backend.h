#pragma once

#include "latency_backend.h"

#include <atomic>
#include <cstdint>
#include <memory>
#include <windows.h>

namespace edpe {

// Injectable Anti-Lag 2 DX11 ops table for deterministic unit testing without amdxx64.dll.
struct AntiLag2Dx11Ops {
    void* ctx = nullptr;
    HRESULT (*initialize)(void* ctx) = nullptr;
    ULONG (*deinitialize)(void* ctx) = nullptr;
    HRESULT (*update)(void* ctx, bool enabled, unsigned int maxFPS) = nullptr;
};

// Standalone D3D11 AMD Anti-Lag 2 backend via vendored MIT ffx_antilag2_dx11.h.
class AmdAntiLag2D3D11Backend final : public ILatencyBackend {
public:
    AmdAntiLag2D3D11Backend();
    explicit AmdAntiLag2D3D11Backend(const AntiLag2Dx11Ops& customOps);
    ~AmdAntiLag2D3D11Backend() override;

    AmdAntiLag2D3D11Backend(const AmdAntiLag2D3D11Backend&) = delete;
    AmdAntiLag2D3D11Backend& operator=(const AmdAntiLag2D3D11Backend&) = delete;

    LatencyBackendKind kind() const override { return LatencyBackendKind::AmdAntiLag2D3D11; }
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
    bool useCustomOps_ = false;
    AntiLag2Dx11Ops customOps_{};
    std::unique_ptr<struct AntiLag2Dx11CtxStorage> storage_;

    std::atomic<bool> available_{false};
    std::atomic<bool> active_{false};
    std::atomic<LatencyMode> configuredMode_{LatencyMode::Off};
    std::atomic<unsigned int> maxFps_{0u};
    bool initializedCtx_ = false;
    wchar_t unavailableReason_[128] = L"Not initialized";
};

} // namespace edpe
