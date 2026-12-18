#pragma once

#include "latency_backend.h"

#include <atomic>
#include <cstdint>
#include <memory>
#include <windows.h>

struct IDXGISwapChain;

namespace edpe {

// Injectable Anti-Lag 2 DX12 ops table for deterministic unit testing without amdxc64.dll.
struct AntiLag2Dx12Ops {
    void* ctx = nullptr;
    HRESULT (*initialize)(void* ctx, ID3D12Device* device) = nullptr;
    ULONG (*deinitialize)(void* ctx) = nullptr;
    HRESULT (*update)(void* ctx, bool enabled, unsigned int maxFPS) = nullptr;
    HRESULT (*markEndOfFrameRendering)(void* ctx) = nullptr;
    HRESULT (*registerSwapChainPrivateData)(void* ctx,
                                            IDXGISwapChain* swapChain,
                                            void* nativeContext,
                                            bool enabled) = nullptr;
};

// FG-coupled D3D12 AMD Anti-Lag 2 backend via vendored MIT ffx_antilag2_dx12.h.
// Invariants:
// - Always passes maxFPS = 0 to Update() (AntiLag2-SDK#3) so FrameLimiter retains FPS-cap ownership.
// - Never calls SetFrameGenFrameType manually; registers Context* via DXGI private data
//   (IID_IFfxAntiLag2Data) so FidelityFX SDK 2.4+ FrameInterpolationSwapChain owns frame types.
class AmdAntiLag2D3D12Backend final : public ILatencyBackend {
public:
    AmdAntiLag2D3D12Backend();
    explicit AmdAntiLag2D3D12Backend(const AntiLag2Dx12Ops& customOps);
    ~AmdAntiLag2D3D12Backend() override;

    AmdAntiLag2D3D12Backend(const AmdAntiLag2D3D12Backend&) = delete;
    AmdAntiLag2D3D12Backend& operator=(const AmdAntiLag2D3D12Backend&) = delete;

    LatencyBackendKind kind() const override { return LatencyBackendKind::AmdAntiLag2D3D12; }
    bool isAvailable() const override { return available_.load(std::memory_order_acquire); }
    const wchar_t* unavailableReason() const override { return unavailableReason_; }

    bool initialize(ID3D11Device* d3d11Dev, ID3D12Device* d3d12Dev = nullptr) override;
    void shutdown() override;
    void configure(LatencyMode mode, float maxFpsCap, bool fgActive) override;
    void sleep(uint64_t nextFrameId) override;
    void setMarker(LatencyMarker marker, uint64_t frameId) override;
    LatencyTelemetry queryTelemetry() const override;
    void abandonForProcessExit() override;

    // Signals end of game rendering workload before FSR FG dispatch/present.
    void markEndOfFrameRendering();

    // Registers (or unregisters when enabled==false) the Anti-Lag 2 DX12 context pointer
    // on the FidelityFX FrameInterpolationSwapChain via IID_IFfxAntiLag2Data private data.
    HRESULT registerWithFsrSwapChain(IDXGISwapChain* swapChain, bool enabled);

    bool isActive() const { return active_.load(std::memory_order_acquire); }

private:
    bool useCustomOps_ = false;
    AntiLag2Dx12Ops customOps_{};
    std::unique_ptr<struct AntiLag2Dx12CtxStorage> storage_;

    std::atomic<bool> available_{false};
    std::atomic<bool> active_{false};
    std::atomic<bool> abandoned_{false};
    std::atomic<LatencyMode> configuredMode_{LatencyMode::Off};
    bool initializedCtx_ = false;
    bool loggedRegFailure_ = false;
    wchar_t unavailableReason_[128] = L"Not initialized";
};

} // namespace edpe
