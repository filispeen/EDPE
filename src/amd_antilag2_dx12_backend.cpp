#include "amd_antilag2_dx12_backend.h"
#include "log.h"

#include <d3d12.h>
#include <dxgi.h>
#include <ffx_antilag2_dx12.h>

#include <cstdio>
#include <cwchar>

namespace edpe {

namespace {

// Official FidelityFX SDK 2.4+ / Anti-Lag 2 SDK swapchain private data GUID:
// {5083ae5b-8070-4fca-8ee5-3582dd367d13}
constexpr GUID kIidFfxAntiLag2Data = {
    0x5083ae5b, 0x8070, 0x4fca, {0x8e, 0xe5, 0x35, 0x82, 0xdd, 0x36, 0x7d, 0x13}
};

struct FfxAntiLag2PrivateData {
    AMD::AntiLag2DX12::Context* context = nullptr;
    bool enabled = false;
};

} // namespace

struct AntiLag2Dx12CtxStorage {
    AMD::AntiLag2DX12::Context ctx{};
};

AmdAntiLag2D3D12Backend::AmdAntiLag2D3D12Backend()
    : useCustomOps_(false)
    , storage_(std::make_unique<AntiLag2Dx12CtxStorage>()) {}

AmdAntiLag2D3D12Backend::AmdAntiLag2D3D12Backend(const AntiLag2Dx12Ops& customOps)
    : useCustomOps_(true)
    , customOps_(customOps) {}

AmdAntiLag2D3D12Backend::~AmdAntiLag2D3D12Backend() {
    shutdown();
}

bool AmdAntiLag2D3D12Backend::initialize(ID3D11Device* /*d3d11Dev*/, ID3D12Device* d3d12Dev) {
    if (!d3d12Dev) {
        wcsncpy_s(unavailableReason_, L"Null D3D12 device", _TRUNCATE);
        return false;
    }
    if (available_.load(std::memory_order_acquire)) {
        return true;
    }
    shutdown();

    HRESULT hr = E_FAIL;
    if (useCustomOps_) {
        hr = customOps_.initialize ? customOps_.initialize(customOps_.ctx, d3d12Dev) : E_NOINTERFACE;
    } else {
        if (!storage_) storage_ = std::make_unique<AntiLag2Dx12CtxStorage>();
        storage_->ctx = {};
        hr = AMD::AntiLag2DX12::Initialize(&storage_->ctx, d3d12Dev);
    }

    if (FAILED(hr)) {
        available_.store(false, std::memory_order_release);
        active_.store(false, std::memory_order_release);
        configuredMode_.store(LatencyMode::Off, std::memory_order_release);
        if (hr == E_HANDLE) {
            wcsncpy_s(unavailableReason_, L"amdxc64.dll unavailable (non-AMD or unsupported driver)", _TRUNCATE);
        } else {
            swprintf_s(unavailableReason_, L"Anti-Lag 2 DX12 unsupported (hr=0x%08X)", static_cast<unsigned>(hr));
        }
        wchar_t msg[256]{};
        swprintf_s(msg, L"EDPE: AMD Anti-Lag 2 DX12 unavailable (%ls)", unavailableReason_);
        EdpeLog(msg);
        return false;
    }

    initializedCtx_ = true;
    available_.store(true, std::memory_order_release);
    wcsncpy_s(unavailableReason_, L"OK", _TRUNCATE);
    EdpeLog(L"EDPE: AMD Anti-Lag 2 DX12 initialized");
    return true;
}

void AmdAntiLag2D3D12Backend::shutdown() {
    if (abandoned_.load(std::memory_order_acquire)) {
        return;
    }
    if (initializedCtx_) {
        if (active_.load(std::memory_order_acquire)) {
            if (useCustomOps_) {
                if (customOps_.update) customOps_.update(customOps_.ctx, false, 0u);
            } else if (storage_) {
                AMD::AntiLag2DX12::Update(&storage_->ctx, false, 0u);
            }
        }
        if (useCustomOps_) {
            if (customOps_.deinitialize) customOps_.deinitialize(customOps_.ctx);
        } else if (storage_) {
            AMD::AntiLag2DX12::DeInitialize(&storage_->ctx);
            storage_->ctx = {};
        }
        initializedCtx_ = false;
    }
    available_.store(false, std::memory_order_release);
    active_.store(false, std::memory_order_release);
    configuredMode_.store(LatencyMode::Off, std::memory_order_release);
    loggedRegFailure_ = false;
}

void AmdAntiLag2D3D12Backend::abandonForProcessExit() {
    abandoned_.store(true, std::memory_order_release);
    available_.store(false, std::memory_order_release);
    active_.store(false, std::memory_order_release);
    configuredMode_.store(LatencyMode::Off, std::memory_order_release);
    initializedCtx_ = false;
    if (storage_) {
        storage_->ctx.m_pAntiLagAPI = nullptr;
        storage_->ctx.m_enabled = false;
        storage_->ctx.m_maxFPS = 0u;
    }
}

void AmdAntiLag2D3D12Backend::configure(LatencyMode mode, float /*maxFpsCap*/, bool fgActive) {
    if (!available_.load(std::memory_order_acquire) || !initializedCtx_) {
        active_.store(false, std::memory_order_release);
        configuredMode_.store(LatencyMode::Off, std::memory_order_release);
        return;
    }

    // FG-coupled backend: active only when FSR FG is active and LatencyMode != Off.
    // AntiLag2-SDK#3: always pass maxFPS = 0 so FrameLimiter retains FPS-cap ownership.
    const bool enable = fgActive && (mode != LatencyMode::Off);
    const bool prevActive = active_.load(std::memory_order_acquire);

    active_.store(enable, std::memory_order_release);
    configuredMode_.store(enable ? LatencyMode::On : LatencyMode::Off, std::memory_order_release);

    // Immediately call Update(..., false, 0) when disabling so driver state stands down
    // before another backend (e.g. DX11) activates, while avoiding double-sleep on enable.
    if (!enable && prevActive) {
        if (useCustomOps_) {
            if (customOps_.update) customOps_.update(customOps_.ctx, false, 0u);
        } else if (storage_) {
            AMD::AntiLag2DX12::Update(&storage_->ctx, false, 0u);
        }
    }
}

void AmdAntiLag2D3D12Backend::sleep(uint64_t /*nextFrameId*/) {
    if (!available_.load(std::memory_order_acquire) || !active_.load(std::memory_order_acquire) || !initializedCtx_) {
        return;
    }

    HRESULT hr = S_OK;
    if (useCustomOps_) {
        hr = customOps_.update ? customOps_.update(customOps_.ctx, true, 0u) : E_NOINTERFACE;
    } else if (storage_) {
        hr = AMD::AntiLag2DX12::Update(&storage_->ctx, true, 0u);
    }

    if (FAILED(hr)) {
        if (useCustomOps_) {
            if (customOps_.update) customOps_.update(customOps_.ctx, false, 0u);
        } else if (storage_) {
            AMD::AntiLag2DX12::Update(&storage_->ctx, false, 0u);
        }
        available_.store(false, std::memory_order_release);
        active_.store(false, std::memory_order_release);
        configuredMode_.store(LatencyMode::Off, std::memory_order_release);
        swprintf_s(unavailableReason_, L"Anti-Lag 2 DX12 Update failed (hr=0x%08X)", static_cast<unsigned>(hr));
        EdpeLog(unavailableReason_);
    }
}

void AmdAntiLag2D3D12Backend::markEndOfFrameRendering() {
    if (!available_.load(std::memory_order_acquire) || !active_.load(std::memory_order_acquire) || !initializedCtx_) {
        return;
    }
    if (useCustomOps_) {
        if (customOps_.markEndOfFrameRendering) {
            customOps_.markEndOfFrameRendering(customOps_.ctx);
        }
    } else if (storage_) {
        AMD::AntiLag2DX12::MarkEndOfFrameRendering(&storage_->ctx);
    }
}

HRESULT AmdAntiLag2D3D12Backend::registerWithFsrSwapChain(IDXGISwapChain* swapChain, bool enabled) {
    if (abandoned_.load(std::memory_order_acquire)) {
        return S_OK;
    }
    if (!swapChain) return E_INVALIDARG;
    const bool effectiveEnable = enabled && available_.load(std::memory_order_acquire) && initializedCtx_;

    HRESULT hr = S_OK;
    if (useCustomOps_) {
        if (customOps_.registerSwapChainPrivateData) {
            hr = customOps_.registerSwapChainPrivateData(
                customOps_.ctx,
                swapChain,
                effectiveEnable ? customOps_.ctx : nullptr,
                effectiveEnable);
        }
    } else {
        FfxAntiLag2PrivateData data{};
        data.context = (effectiveEnable && storage_) ? &storage_->ctx : nullptr;
        data.enabled = effectiveEnable;
        hr = swapChain->SetPrivateData(kIidFfxAntiLag2Data, sizeof(data), &data);
    }
    if (FAILED(hr) && !loggedRegFailure_) {
        loggedRegFailure_ = true;
        wchar_t msg[192]{};
        swprintf_s(msg,
                      L"EDPE: Anti-Lag 2 DX12 SetPrivateData(IID_IFfxAntiLag2Data) failed (hr=0x%08lX)",
                      static_cast<unsigned long>(hr));
        EdpeLog(msg);
    }
    return hr;
}

void AmdAntiLag2D3D12Backend::setMarker(LatencyMarker /*marker*/, uint64_t /*frameId*/) {
    // Intentional no-op: end-of-frame rendering is explicitly signaled via markEndOfFrameRendering()
    // in the FSR FG pre-present callback before ffxDispatch.
}

LatencyTelemetry AmdAntiLag2D3D12Backend::queryTelemetry() const {
    LatencyTelemetry tel{};
    tel.activeBackend = LatencyBackendKind::AmdAntiLag2D3D12;
    tel.available = available_.load(std::memory_order_acquire);
    tel.active = active_.load(std::memory_order_acquire);
    tel.activeMode = tel.active ? configuredMode_.load(std::memory_order_acquire) : LatencyMode::Off;
    // AntiLag2-SDK#3: FrameLimiter always retains FPS-cap ownership under FSR FG.
    tel.ownsFrameCap = false;
    tel.flashIndicatorSupported = false;
    tel.hasDriverTimingBreakdown = false;

    if (!tel.available) {
        wcsncpy_s(tel.statusText, unavailableReason_, _TRUNCATE);
    } else if (!tel.active) {
        wcsncpy_s(tel.statusText, L"Standby", _TRUNCATE);
    } else {
        wcsncpy_s(tel.statusText, L"Anti-Lag 2 (DX12) On", _TRUNCATE);
    }
    return tel;
}

} // namespace edpe
