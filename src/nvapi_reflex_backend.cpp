#include "nvapi_reflex_backend.h"
#include "log.h"

#include <d3d11.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <cwchar>

namespace edpe {

namespace {

// NVAPI ABI types & pinned interface IDs (no nvapi.h dependency leaked).
using NvStatus = int;
using NvBool = uint8_t;
constexpr NvStatus kNvApiOk = 0;
constexpr NvBool kNvTrue = 1;
constexpr NvBool kNvFalse = 0;

constexpr uint32_t kNvIdInitialize = 0x0150E828u;
constexpr uint32_t kNvIdUnload = 0xD22BDD7Eu;
constexpr uint32_t kNvIdD3DSetSleepMode = 0xAC1CA9E0u;
constexpr uint32_t kNvIdD3DSleep = 0x852CD1D2u;
constexpr uint32_t kNvIdD3DSetLatencyMarker = 0xD9984C05u;
constexpr uint32_t kNvIdD3DGetLatency = 0x1A587F9Cu;

template <typename T>
constexpr uint32_t makeNvApiVersion(uint32_t ver) {
    return static_cast<uint32_t>(sizeof(T) | (ver << 16));
}

#pragma pack(push, 8)
struct NvSetSleepModeParamsV1 {
    uint32_t version;
    NvBool bLowLatencyMode;
    NvBool bLowLatencyBoost;
    uint32_t minimumIntervalUs;
    NvBool bUseMarkersToOptimize;
    NvBool bUseMinQueueTime;
    uint8_t rsvd[30];
};
static_assert(sizeof(NvSetSleepModeParamsV1) == 44, "NV_SET_SLEEP_MODE_PARAMS_V1 size mismatch");

struct NvLatencyMarkerParamsV1 {
    uint32_t version;
    uint64_t frameID;
    uint32_t markerType;
    uint64_t rsvd0;
    uint8_t rsvd[56];
};
static_assert(sizeof(NvLatencyMarkerParamsV1) == 88, "NV_LATENCY_MARKER_PARAMS_V1 size mismatch");

struct NvLatencyResultParamsV1 {
    uint32_t version;
    struct FrameReport {
        uint64_t frameID;
        uint64_t inputSampleTime;
        uint64_t simStartTime;
        uint64_t simEndTime;
        uint64_t renderSubmitStartTime;
        uint64_t renderSubmitEndTime;
        uint64_t presentStartTime;
        uint64_t presentEndTime;
        uint64_t driverStartTime;
        uint64_t driverEndTime;
        uint64_t osRenderQueueStartTime;
        uint64_t osRenderQueueEndTime;
        uint64_t gpuRenderStartTime;
        uint64_t gpuRenderEndTime;
        uint32_t gpuActiveRenderTimeUs;
        uint32_t gpuFrameTimeUs;
        uint64_t cameraConstructedTime;
        uint32_t crossAdapterCopyTimeUs;
        uint32_t aiFrameTimeUs;
        uint8_t rsvd[104];
    } frameReport[64];
    uint8_t rsvd[32];
};
static_assert(sizeof(NvLatencyResultParamsV1::FrameReport) == 240, "FrameReport size mismatch");
static_assert(sizeof(NvLatencyResultParamsV1) == 15400, "NV_LATENCY_RESULT_PARAMS_V1 size mismatch");
#pragma pack(pop)

using NvQueryInterfaceFn = void*(__cdecl*)(uint32_t id);
using NvInitFn = NvStatus(__cdecl*)();
using NvUnloadFn = NvStatus(__cdecl*)();
using NvSetSleepModeFn = NvStatus(__cdecl*)(IUnknown*, NvSetSleepModeParamsV1*);
using NvSleepFn = NvStatus(__cdecl*)(IUnknown*);
using NvSetLatencyMarkerFn = NvStatus(__cdecl*)(IUnknown*, NvLatencyMarkerParamsV1*);
using NvGetLatencyFn = NvStatus(__cdecl*)(IUnknown*, NvLatencyResultParamsV1*);

uint32_t toNvMarkerType(LatencyMarker m) {
    switch (m) {
    case LatencyMarker::SimulationStart:   return 0u;
    case LatencyMarker::SimulationEnd:     return 1u;
    case LatencyMarker::RenderSubmitStart: return 2u;
    case LatencyMarker::RenderSubmitEnd:   return 3u;
    case LatencyMarker::PresentStart:      return 4u;
    case LatencyMarker::PresentEnd:        return 5u;
    case LatencyMarker::InputSample:       return 6u;
    case LatencyMarker::TriggerFlash:      return 7u;
    default:                               return 0u;
    }
}

uint32_t fpsToMinimumIntervalUs(float maxFpsCap) {
    if (!std::isfinite(maxFpsCap) || maxFpsCap < 10.0f) {
        return 0u;
    }
    const double us = 1'000'000.0 / static_cast<double>(maxFpsCap);
    return static_cast<uint32_t>((std::max)(1.0, std::llround(us) * 1.0));
}

float deltaUsToMs(uint64_t endUs, uint64_t startUs) {
    if (startUs == 0 || endUs <= startUs) return 0.0f;
    const double diff = static_cast<double>(endUs - startUs) / 1000.0;
    return (diff <= 1000.0) ? static_cast<float>(diff) : 0.0f;
}

} // namespace

struct NvLatencyResultStorage {
    NvLatencyResultParamsV1 params{};
};

NvidiaReflexD3D11Backend::NvidiaReflexD3D11Backend() = default;

NvidiaReflexD3D11Backend::NvidiaReflexD3D11Backend(const NvapiReflexOps& customOps)
    : useCustomOps_(true)
    , customOps_(customOps) {}

NvidiaReflexD3D11Backend::~NvidiaReflexD3D11Backend() {
    shutdown();
}

void NvidiaReflexD3D11Backend::failOpen(const wchar_t* reason, int nvStatus) {
    if (reason) {
        wcsncpy_s(unavailableReason_, reason, _TRUNCATE);
    }
    available_.store(false, std::memory_order_release);
    active_.store(false, std::memory_order_release);
    configuredMode_.store(LatencyMode::Off, std::memory_order_release);
    hasAppliedConfig_ = false;
    lastLowLatency_ = false;
    lastBoost_ = false;
    lastMinIntervalUs_.store(0u, std::memory_order_release);
    wchar_t msg[256]{};
    swprintf_s(msg, L"EDPE: NVIDIA Reflex D3D11 disabled (%ls, status=%d)", unavailableReason_, nvStatus);
    EdpeLog(msg);
}

bool NvidiaReflexD3D11Backend::initialize(ID3D11Device* d3d11Dev, ID3D12Device* /*d3d12Dev*/) {
    if (!d3d11Dev) {
        wcsncpy_s(unavailableReason_, L"Null D3D11 device", _TRUNCATE);
        return false;
    }
    if (available_.load(std::memory_order_acquire) && d3d11Dev_ == d3d11Dev) {
        return true;
    }
    shutdown();

    d3d11Dev->AddRef();
    d3d11Dev_ = d3d11Dev;
    if (!resultStorage_) {
        resultStorage_ = std::make_unique<NvLatencyResultStorage>();
    }

    if (useCustomOps_) {
        if (!customOps_.initialize || !customOps_.setSleepMode) {
            failOpen(L"Invalid NVAPI ops", -1);
            shutdown();
            return false;
        }
        const int stInit = customOps_.initialize(customOps_.ctx);
        if (stInit != kNvApiOk) {
            failOpen(L"NvAPI_Initialize failed", stInit);
            shutdown();
            return false;
        }
        nvapiInitialized_ = true;
        const int stProbe = customOps_.setSleepMode(customOps_.ctx, d3d11Dev_, false, false, 0u);
        if (stProbe != kNvApiOk) {
            failOpen(L"Reflex unsupported on adapter/driver", stProbe);
            shutdown();
            return false;
        }
        hasAppliedConfig_ = true;
        lastLowLatency_ = false;
        lastBoost_ = false;
        lastMinIntervalUs_.store(0u, std::memory_order_release);
        available_.store(true, std::memory_order_release);
        wcsncpy_s(unavailableReason_, L"OK", _TRUNCATE);
        return true;
    }

    nvapiModule_ = LoadLibraryW(L"nvapi64.dll");
    if (!nvapiModule_) {
        wcsncpy_s(unavailableReason_, L"nvapi64.dll not found", _TRUNCATE);
        d3d11Dev_->Release();
        d3d11Dev_ = nullptr;
        return false;
    }

    auto queryInterface = reinterpret_cast<NvQueryInterfaceFn>(
        GetProcAddress(nvapiModule_, "nvapi_QueryInterface"));
    if (!queryInterface) {
        failOpen(L"nvapi_QueryInterface missing", -1);
        shutdown();
        return false;
    }

    auto pInit = reinterpret_cast<NvInitFn>(queryInterface(kNvIdInitialize));
    pfnUnload_ = queryInterface(kNvIdUnload);
    pfnSetSleepMode_ = queryInterface(kNvIdD3DSetSleepMode);
    pfnSleep_ = queryInterface(kNvIdD3DSleep);
    pfnSetLatencyMarker_ = queryInterface(kNvIdD3DSetLatencyMarker);
    pfnGetLatency_ = queryInterface(kNvIdD3DGetLatency);

    if (!pInit || !pfnUnload_ || !pfnSetSleepMode_ || !pfnSleep_ || !pfnSetLatencyMarker_) {
        failOpen(L"Reflex NVAPI interfaces unavailable", -1);
        shutdown();
        return false;
    }

    const NvStatus initHr = pInit();
    if (initHr != kNvApiOk) {
        failOpen(L"NvAPI_Initialize failed", initHr);
        shutdown();
        return false;
    }
    nvapiInitialized_ = true;

    NvSetSleepModeParamsV1 probe{};
    probe.version = makeNvApiVersion<NvSetSleepModeParamsV1>(1);
    probe.bLowLatencyMode = kNvFalse;
    probe.bLowLatencyBoost = kNvFalse;
    probe.minimumIntervalUs = 0u;
    const NvStatus probeHr = reinterpret_cast<NvSetSleepModeFn>(pfnSetSleepMode_)(d3d11Dev_, &probe);
    if (probeHr != kNvApiOk) {
        failOpen(L"Reflex unsupported on GPU/driver", probeHr);
        shutdown();
        return false;
    }

    hasAppliedConfig_ = true;
    lastLowLatency_ = false;
    lastBoost_ = false;
    lastMinIntervalUs_.store(0u, std::memory_order_release);
    available_.store(true, std::memory_order_release);
    wcsncpy_s(unavailableReason_, L"OK", _TRUNCATE);
    EdpeLog(L"EDPE: NVIDIA Reflex D3D11 (NVAPI) initialized");
    return true;
}

void NvidiaReflexD3D11Backend::shutdown() {
    if (available_.load(std::memory_order_acquire) && d3d11Dev_ && hasAppliedConfig_ && lastLowLatency_) {
        if (useCustomOps_) {
            if (customOps_.setSleepMode) {
                customOps_.setSleepMode(customOps_.ctx, d3d11Dev_, false, false, 0u);
            }
        } else if (pfnSetSleepMode_) {
            NvSetSleepModeParamsV1 params{};
            params.version = makeNvApiVersion<NvSetSleepModeParamsV1>(1);
            reinterpret_cast<NvSetSleepModeFn>(pfnSetSleepMode_)(d3d11Dev_, &params);
        }
    }

    available_.store(false, std::memory_order_release);
    active_.store(false, std::memory_order_release);
    configuredMode_.store(LatencyMode::Off, std::memory_order_release);
    hasAppliedConfig_ = false;
    lastLowLatency_ = false;
    lastBoost_ = false;
    lastMinIntervalUs_.store(0u, std::memory_order_release);

    if (d3d11Dev_) {
        d3d11Dev_->Release();
        d3d11Dev_ = nullptr;
    }
    if (nvapiInitialized_) {
        if (useCustomOps_) {
            if (customOps_.unload) customOps_.unload(customOps_.ctx);
        } else if (pfnUnload_) {
            reinterpret_cast<NvUnloadFn>(pfnUnload_)();
        }
        nvapiInitialized_ = false;
    }
    pfnUnload_ = nullptr;
    pfnSetSleepMode_ = nullptr;
    pfnSleep_ = nullptr;
    pfnSetLatencyMarker_ = nullptr;
    pfnGetLatency_ = nullptr;
    if (nvapiModule_) {
        FreeLibrary(nvapiModule_);
        nvapiModule_ = nullptr;
    }
}

void NvidiaReflexD3D11Backend::abandonForProcessExit() {
    available_.store(false, std::memory_order_release);
    active_.store(false, std::memory_order_release);
    configuredMode_.store(LatencyMode::Off, std::memory_order_release);
    lastMinIntervalUs_.store(0u, std::memory_order_release);
    hasAppliedConfig_ = false;
    lastLowLatency_ = false;
    lastBoost_ = false;
    d3d11Dev_ = nullptr;
    nvapiInitialized_ = false;
    pfnUnload_ = nullptr;
    pfnSetSleepMode_ = nullptr;
    pfnSleep_ = nullptr;
    pfnSetLatencyMarker_ = nullptr;
    pfnGetLatency_ = nullptr;
    nvapiModule_ = nullptr;
}

void NvidiaReflexD3D11Backend::configure(LatencyMode mode, float maxFpsCap, bool fgActive) {
    if (!available_.load(std::memory_order_acquire) || !d3d11Dev_) {
        active_.store(false, std::memory_order_release);
        configuredMode_.store(LatencyMode::Off, std::memory_order_release);
        return;
    }

    const bool enable = !fgActive && (mode != LatencyMode::Off);
    const bool boost = enable && (mode == LatencyMode::OnBoost);
    const uint32_t minIntervalUs = enable ? fpsToMinimumIntervalUs(maxFpsCap) : 0u;

    if (hasAppliedConfig_ &&
        lastLowLatency_ == enable &&
        lastBoost_ == boost &&
        lastMinIntervalUs_.load(std::memory_order_acquire) == minIntervalUs) {
        return;
    }

    NvStatus st = kNvApiOk;
    if (useCustomOps_) {
        st = customOps_.setSleepMode
            ? customOps_.setSleepMode(customOps_.ctx, d3d11Dev_, enable, boost, minIntervalUs)
            : -1;
    } else {
        NvSetSleepModeParamsV1 params{};
        params.version = makeNvApiVersion<NvSetSleepModeParamsV1>(1);
        params.bLowLatencyMode = enable ? kNvTrue : kNvFalse;
        params.bLowLatencyBoost = boost ? kNvTrue : kNvFalse;
        params.minimumIntervalUs = minIntervalUs;
        st = reinterpret_cast<NvSetSleepModeFn>(pfnSetSleepMode_)(d3d11Dev_, &params);
    }

    if (st != kNvApiOk) {
        if (enable) {
            if (useCustomOps_ && customOps_.setSleepMode) {
                customOps_.setSleepMode(customOps_.ctx, d3d11Dev_, false, false, 0u);
            } else if (pfnSetSleepMode_) {
                NvSetSleepModeParamsV1 offParams{};
                offParams.version = makeNvApiVersion<NvSetSleepModeParamsV1>(1);
                reinterpret_cast<NvSetSleepModeFn>(pfnSetSleepMode_)(d3d11Dev_, &offParams);
            }
        }
        failOpen(L"NvAPI_D3D_SetSleepMode failed", st);
        return;
    }

    hasAppliedConfig_ = true;
    lastLowLatency_ = enable;
    lastBoost_ = boost;
    lastMinIntervalUs_.store(minIntervalUs, std::memory_order_release);
    active_.store(enable, std::memory_order_release);
    configuredMode_.store(enable ? mode : LatencyMode::Off, std::memory_order_release);
}

void NvidiaReflexD3D11Backend::sleep(uint64_t /*nextFrameId*/) {
    if (!available_.load(std::memory_order_acquire) || !active_.load(std::memory_order_acquire) || !d3d11Dev_) {
        return;
    }

    NvStatus st = kNvApiOk;
    if (useCustomOps_) {
        st = customOps_.sleep ? customOps_.sleep(customOps_.ctx, d3d11Dev_) : -1;
    } else {
        st = reinterpret_cast<NvSleepFn>(pfnSleep_)(d3d11Dev_);
    }

    if (st != kNvApiOk) {
        if (useCustomOps_ && customOps_.setSleepMode) {
            customOps_.setSleepMode(customOps_.ctx, d3d11Dev_, false, false, 0u);
        } else if (pfnSetSleepMode_) {
            NvSetSleepModeParamsV1 offParams{};
            offParams.version = makeNvApiVersion<NvSetSleepModeParamsV1>(1);
            reinterpret_cast<NvSetSleepModeFn>(pfnSetSleepMode_)(d3d11Dev_, &offParams);
        }
        failOpen(L"NvAPI_D3D_Sleep failed", st);
    }
}

void NvidiaReflexD3D11Backend::setMarker(LatencyMarker marker, uint64_t frameId) {
    if (!available_.load(std::memory_order_acquire) || !active_.load(std::memory_order_acquire) ||
        !d3d11Dev_ || frameId == 0) {
        return;
    }

    const uint32_t nvType = toNvMarkerType(marker);
    if (useCustomOps_) {
        if (customOps_.setLatencyMarker) {
            customOps_.setLatencyMarker(customOps_.ctx, d3d11Dev_, frameId, nvType);
        }
        return;
    }

    NvLatencyMarkerParamsV1 params{};
    params.version = makeNvApiVersion<NvLatencyMarkerParamsV1>(1);
    params.frameID = frameId;
    params.markerType = nvType;
    reinterpret_cast<NvSetLatencyMarkerFn>(pfnSetLatencyMarker_)(d3d11Dev_, &params);
}

LatencyTelemetry NvidiaReflexD3D11Backend::queryTelemetry() const {
    LatencyTelemetry tel{};
    tel.activeBackend = LatencyBackendKind::NvidiaReflexD3D11;
    tel.available = available_.load(std::memory_order_acquire);
    tel.active = active_.load(std::memory_order_acquire);
    tel.activeMode = tel.active ? configuredMode_.load(std::memory_order_acquire) : LatencyMode::Off;
    tel.ownsFrameCap = tel.active && (lastMinIntervalUs_.load(std::memory_order_acquire) > 0u);
    tel.flashIndicatorSupported = tel.available;

    if (!tel.available) {
        wcsncpy_s(tel.statusText, unavailableReason_, _TRUNCATE);
        return tel;
    }
    if (!tel.active) {
        wcsncpy_s(tel.statusText, L"Standby", _TRUNCATE);
        return tel;
    }
    wcsncpy_s(tel.statusText,
              (tel.activeMode == LatencyMode::OnBoost) ? L"Reflex + Boost" : L"Reflex On",
              _TRUNCATE);

    if (useCustomOps_) {
        if (customOps_.getLatency) {
            LatencyTelemetry driverTel{};
            if (customOps_.getLatency(customOps_.ctx, d3d11Dev_, &driverTel) == kNvApiOk) {
                tel.hasDriverTimingBreakdown = driverTel.hasDriverTimingBreakdown;
                tel.simulationMs = driverTel.simulationMs;
                tel.renderSubmitMs = driverTel.renderSubmitMs;
                tel.driverQueueMs = driverTel.driverQueueMs;
                tel.gpuRenderMs = driverTel.gpuRenderMs;
                tel.totalPipelineLatencyMs = driverTel.totalPipelineLatencyMs;
            }
        }
        return tel;
    }

    if (!pfnGetLatency_ || !d3d11Dev_ || !resultStorage_) {
        return tel;
    }

    std::lock_guard<std::mutex> lock(telemetryMutex_);
    std::memset(&resultStorage_->params, 0, sizeof(resultStorage_->params));
    resultStorage_->params.version = makeNvApiVersion<NvLatencyResultParamsV1>(1);
    const NvStatus st = reinterpret_cast<NvGetLatencyFn>(pfnGetLatency_)(d3d11Dev_, &resultStorage_->params);
    if (st != kNvApiOk) {
        return tel;
    }

    for (int i = 63; i >= 0; --i) {
        const auto& r = resultStorage_->params.frameReport[i];
        if (r.frameID == 0 || r.gpuRenderEndTime == 0) continue;
        tel.simulationMs = deltaUsToMs(r.simEndTime, r.simStartTime);
        tel.renderSubmitMs = deltaUsToMs(r.renderSubmitEndTime, r.renderSubmitStartTime);
        tel.driverQueueMs = deltaUsToMs(r.osRenderQueueEndTime, r.osRenderQueueStartTime);
        tel.gpuRenderMs = (r.gpuActiveRenderTimeUs > 0u && r.gpuActiveRenderTimeUs <= 1'000'000u)
            ? static_cast<float>(r.gpuActiveRenderTimeUs) / 1000.0f
            : deltaUsToMs(r.gpuRenderEndTime, r.gpuRenderStartTime);
        const uint64_t baseStart = (r.inputSampleTime > 0 && r.inputSampleTime <= r.gpuRenderEndTime)
            ? r.inputSampleTime
            : r.simStartTime;
        tel.totalPipelineLatencyMs = deltaUsToMs(r.gpuRenderEndTime, baseStart);
        tel.hasDriverTimingBreakdown = true;
        break;
    }
    return tel;
}

} // namespace edpe
