#include "amd_antilag2_backend.h"
#include "log.h"

#include <d3d11.h>
#include <ffx_antilag2_dx11.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cwchar>

namespace edpe {

struct AntiLag2Dx11CtxStorage {
    AMD::AntiLag2DX11::Context ctx{};
};

AmdAntiLag2D3D11Backend::AmdAntiLag2D3D11Backend()
    : useCustomOps_(false)
    , storage_(std::make_unique<AntiLag2Dx11CtxStorage>()) {}

AmdAntiLag2D3D11Backend::AmdAntiLag2D3D11Backend(const AntiLag2Dx11Ops& customOps)
    : useCustomOps_(true)
    , customOps_(customOps) {}

AmdAntiLag2D3D11Backend::~AmdAntiLag2D3D11Backend() {
    shutdown();
}

bool AmdAntiLag2D3D11Backend::initialize(ID3D11Device* d3d11Dev, ID3D12Device* /*d3d12Dev*/) {
    if (!d3d11Dev) {
        wcsncpy_s(unavailableReason_, L"Null D3D11 device", _TRUNCATE);
        return false;
    }
    if (available_.load(std::memory_order_acquire)) {
        return true;
    }
    shutdown();

    HRESULT hr = E_FAIL;
    if (useCustomOps_) {
        hr = customOps_.initialize ? customOps_.initialize(customOps_.ctx) : E_NOINTERFACE;
    } else {
        if (!storage_) storage_ = std::make_unique<AntiLag2Dx11CtxStorage>();
        storage_->ctx = {};
        hr = AMD::AntiLag2DX11::Initialize(&storage_->ctx);
    }

    if (FAILED(hr)) {
        available_.store(false, std::memory_order_release);
        active_.store(false, std::memory_order_release);
        if (hr == E_HANDLE) {
            wcsncpy_s(unavailableReason_, L"amdxx64.dll unavailable (non-AMD or Wine DXVK)", _TRUNCATE);
        } else {
            swprintf_s(unavailableReason_, L"Anti-Lag 2 DX11 unsupported (hr=0x%08X)", static_cast<unsigned>(hr));
        }
        wchar_t msg[256]{};
        swprintf_s(msg, L"EDPE: AMD Anti-Lag 2 DX11 unavailable (%ls)", unavailableReason_);
        EdpeLog(msg);
        return false;
    }

    initializedCtx_ = true;
    available_.store(true, std::memory_order_release);
    wcsncpy_s(unavailableReason_, L"OK", _TRUNCATE);
    EdpeLog(L"EDPE: AMD Anti-Lag 2 DX11 initialized");
    return true;
}

void AmdAntiLag2D3D11Backend::shutdown() {
    if (initializedCtx_) {
        if (active_.load(std::memory_order_acquire)) {
            if (useCustomOps_) {
                if (customOps_.update) customOps_.update(customOps_.ctx, false, 0u);
            } else if (storage_) {
                AMD::AntiLag2DX11::Update(&storage_->ctx, false, 0u);
            }
        }
        if (useCustomOps_) {
            if (customOps_.deinitialize) customOps_.deinitialize(customOps_.ctx);
        } else if (storage_) {
            AMD::AntiLag2DX11::DeInitialize(&storage_->ctx);
            storage_->ctx = {};
        }
        initializedCtx_ = false;
    }
    available_.store(false, std::memory_order_release);
    active_.store(false, std::memory_order_release);
    configuredMode_.store(LatencyMode::Off, std::memory_order_release);
    maxFps_.store(0u, std::memory_order_release);
}

void AmdAntiLag2D3D11Backend::abandonForProcessExit() {
    available_.store(false, std::memory_order_release);
    active_.store(false, std::memory_order_release);
    configuredMode_.store(LatencyMode::Off, std::memory_order_release);
    maxFps_.store(0u, std::memory_order_release);
    initializedCtx_ = false;
    if (storage_) {
        storage_->ctx.m_pAntiLagAPI = nullptr;
        storage_->ctx.m_enabled = false;
        storage_->ctx.m_maxFPS = 0u;
    }
}

void AmdAntiLag2D3D11Backend::configure(LatencyMode mode, float maxFpsCap, bool fgActive) {
    if (!available_.load(std::memory_order_acquire) || !initializedCtx_) {
        active_.store(false, std::memory_order_release);
        configuredMode_.store(LatencyMode::Off, std::memory_order_release);
        return;
    }

    const bool enable = !fgActive && (mode != LatencyMode::Off);
    const unsigned int capFps = (enable && std::isfinite(maxFpsCap) && maxFpsCap >= 10.0f)
        ? static_cast<unsigned int>((std::max)(10L, std::lround(maxFpsCap)))
        : 0u;

    const bool prevActive = active_.load(std::memory_order_acquire);

    maxFps_.store(capFps, std::memory_order_release);
    active_.store(enable, std::memory_order_release);
    // AMD Anti-Lag 2 DX11 maps OnBoost -> On.
    configuredMode_.store(enable ? LatencyMode::On : LatencyMode::Off, std::memory_order_release);

    // Only invoke Update(..., false, 0) immediately when disabling; enabling/updating
    // calls Update(..., true, maxFPS) once inside sleep() so we never double-sleep on transition.
    if (!enable && prevActive) {
        if (useCustomOps_) {
            if (customOps_.update) customOps_.update(customOps_.ctx, false, 0u);
        } else if (storage_) {
            AMD::AntiLag2DX11::Update(&storage_->ctx, false, 0u);
        }
    }
}

void AmdAntiLag2D3D11Backend::sleep(uint64_t /*nextFrameId*/) {
    if (!available_.load(std::memory_order_acquire) || !active_.load(std::memory_order_acquire) || !initializedCtx_) {
        return;
    }
    HRESULT hr = S_OK;
    const unsigned int capFps = maxFps_.load(std::memory_order_acquire);
    if (useCustomOps_) {
        hr = customOps_.update ? customOps_.update(customOps_.ctx, true, capFps) : E_NOINTERFACE;
    } else if (storage_) {
        hr = AMD::AntiLag2DX11::Update(&storage_->ctx, true, capFps);
    }
    if (FAILED(hr)) {
        if (useCustomOps_) {
            if (customOps_.update) customOps_.update(customOps_.ctx, false, 0u);
        } else if (storage_) {
            AMD::AntiLag2DX11::Update(&storage_->ctx, false, 0u);
        }
        available_.store(false, std::memory_order_release);
        active_.store(false, std::memory_order_release);
        configuredMode_.store(LatencyMode::Off, std::memory_order_release);
        swprintf_s(unavailableReason_, L"Anti-Lag 2 Update failed (hr=0x%08X)", static_cast<unsigned>(hr));
        EdpeLog(unavailableReason_);
    }
}

void AmdAntiLag2D3D11Backend::setMarker(LatencyMarker /*marker*/, uint64_t /*frameId*/) {
    // Intentional no-op: Anti-Lag 2 DX11 does not expose per-stage pipeline markers.
}

LatencyTelemetry AmdAntiLag2D3D11Backend::queryTelemetry() const {
    LatencyTelemetry tel{};
    tel.activeBackend = LatencyBackendKind::AmdAntiLag2D3D11;
    tel.available = available_.load(std::memory_order_acquire);
    tel.active = active_.load(std::memory_order_acquire);
    tel.activeMode = tel.active ? configuredMode_.load(std::memory_order_acquire) : LatencyMode::Off;
    tel.ownsFrameCap = tel.active && (maxFps_.load(std::memory_order_acquire) > 0u);
    tel.flashIndicatorSupported = false;
    tel.hasDriverTimingBreakdown = false;

    if (!tel.available) {
        wcsncpy_s(tel.statusText, unavailableReason_, _TRUNCATE);
    } else if (!tel.active) {
        wcsncpy_s(tel.statusText, L"Standby", _TRUNCATE);
    } else {
        wcsncpy_s(tel.statusText, L"Anti-Lag 2 On", _TRUNCATE);
    }
    return tel;
}

} // namespace edpe
