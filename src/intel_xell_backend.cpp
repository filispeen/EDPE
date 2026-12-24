#include "intel_xell_backend.h"

#include "log.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <string>

namespace edpe {

namespace {

// Private Intel XeLL C ABI definitions (matching Intel XeSS SDK 3.0.2 xell.h / xell_d3d12.h).
// Strictly isolated to this TU (Invariant #3).
constexpr int32_t kXellResultSuccess = 0;
constexpr size_t kXellFrameReportCount = 64;

enum XellMarkerType : uint32_t {
    kXellSimulationStart = 0,
    kXellSimulationEnd = 1,
    kXellRenderSubmitStart = 2,
    kXellRenderSubmitEnd = 3,
    kXellPresentStart = 4,
    kXellPresentEnd = 5,
    kXellInputSample = 6,
};

#pragma pack(push, 8)
struct XellSleepParamsAbi {
    uint32_t minimumIntervalUs;
    uint32_t bLowLatencyMode : 1;
    uint32_t bLowLatencyBoost : 1;
    uint32_t reserved : 30;
};

struct XellFrameReportAbi {
    uint32_t m_frame_id;
    uint64_t m_sim_start_ts;
    uint64_t m_sim_end_ts;
    uint64_t m_render_submit_start_ts;
    uint64_t m_render_submit_end_ts;
    uint64_t m_present_start_ts;
    uint64_t m_present_end_ts;
    uint64_t reserved1;
    uint64_t reserved2;
    uint64_t reserved3;
    uint64_t reserved4;
    uint64_t reserved5;
};
#pragma pack(pop)

using PFN_xellD3D12CreateContext = int32_t (*)(ID3D12Device*, void**);
using PFN_xellDestroyContext = int32_t (*)(void*);
using PFN_xellSetSleepMode = int32_t (*)(void*, const XellSleepParamsAbi*);
using PFN_xellSleep = int32_t (*)(void*, uint32_t);
using PFN_xellAddMarkerData = int32_t (*)(void*, uint32_t, uint32_t);
using PFN_xellGetFramesReports = int32_t (*)(void*, XellFrameReportAbi*);

float safeNanosDeltaMs(uint64_t startNs, uint64_t endNs) {
    // Reject missing, reversed/wrapped, or implausibly large (> 10 s) nanosecond deltas.
    constexpr uint64_t kMaxPlausibleDeltaNs = 10'000'000'000ULL;
    if (startNs == 0 || endNs <= startNs) {
        return 0.0f;
    }
    const uint64_t delta = endNs - startNs;
    if (delta > kMaxPlausibleDeltaNs) {
        return 0.0f;
    }
    return static_cast<float>(delta) / 1'000'000.0f;
}

bool isRunningUnderWineLocal() {
    HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    return ntdll && (GetProcAddress(ntdll, "wine_get_version") != nullptr);
}

std::wstring moduleDirectory(HMODULE mod) {
    wchar_t buf[MAX_PATH]{};
    const DWORD len = GetModuleFileNameW(mod, buf, MAX_PATH);
    if (len == 0 || len >= MAX_PATH) return {};
    std::wstring s(buf, len);
    const size_t slash = s.find_last_of(L"\\/");
    return (slash != std::wstring::npos) ? s.substr(0, slash) : std::wstring{};
}

HMODULE tryLoadLibXeLL() {
    HMODULE selfMod = nullptr;
    GetModuleHandleExW(
        GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
        reinterpret_cast<LPCWSTR>(&tryLoadLibXeLL),
        &selfMod);

    const std::wstring selfDir = moduleDirectory(selfMod);
    const std::wstring exeDir = moduleDirectory(nullptr);
    const std::wstring dirs[] = {selfDir, exeDir};

    for (const auto& dir : dirs) {
        if (dir.empty()) continue;
        const std::wstring path = dir + L"\\libxell.dll";
        const DWORD attrs = GetFileAttributesW(path.c_str());
        if (attrs != INVALID_FILE_ATTRIBUTES && !(attrs & FILE_ATTRIBUTE_DIRECTORY)) {
            if (HMODULE m = LoadLibraryExW(path.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH)) {
                return m;
            }
        }
    }
    return LoadLibraryExW(L"libxell.dll", nullptr, 0);
}

bool mapLatencyMarkerToXeLL(LatencyMarker marker, uint32_t& outType) {
    switch (marker) {
    case LatencyMarker::SimulationStart:   outType = kXellSimulationStart;   return true;
    case LatencyMarker::SimulationEnd:     outType = kXellSimulationEnd;     return true;
    case LatencyMarker::RenderSubmitStart: outType = kXellRenderSubmitStart; return true;
    case LatencyMarker::RenderSubmitEnd:   outType = kXellRenderSubmitEnd;   return true;
    case LatencyMarker::PresentStart:      outType = kXellPresentStart;      return true;
    case LatencyMarker::PresentEnd:        outType = kXellPresentEnd;        return true;
    case LatencyMarker::InputSample:       outType = kXellInputSample;       return true;
    default:                               return false;
    }
}

} // namespace

bool parseXeLLFrameReports(const XeLLFrameReportSample* reports,
                           size_t count,
                           LatencyTelemetry& outTelemetry) {
    outTelemetry.hasDriverTimingBreakdown = false;
    outTelemetry.totalPipelineLatencyMs = 0.0f;
    outTelemetry.simulationMs = 0.0f;
    outTelemetry.renderSubmitMs = 0.0f;
    outTelemetry.driverQueueMs = 0.0f;
    outTelemetry.gpuRenderMs = 0.0f;

    if (!reports || count == 0) {
        return false;
    }

    const XeLLFrameReportSample* best = nullptr;
    for (size_t i = 0; i < count; ++i) {
        const auto& r = reports[i];
        if (r.frameId == 0 || r.simStartNs == 0 || r.presentEndNs <= r.simStartNs) {
            continue;
        }
        const float totalMs = safeNanosDeltaMs(r.simStartNs, r.presentEndNs);
        if (totalMs <= 0.0f) {
            continue;
        }
        if (!best || r.frameId > best->frameId) {
            best = &r;
        }
    }

    if (!best) {
        return false;
    }

    const float totalMs = safeNanosDeltaMs(best->simStartNs, best->presentEndNs);
    if (totalMs <= 0.0f) {
        return false;
    }
    const float simMs = safeNanosDeltaMs(best->simStartNs, best->simEndNs);
    const float submitMs = safeNanosDeltaMs(best->renderSubmitStartNs, best->renderSubmitEndNs);
    const float presentMs = safeNanosDeltaMs(best->presentStartNs, best->presentEndNs);

    outTelemetry.hasDriverTimingBreakdown = true;
    outTelemetry.totalPipelineLatencyMs = totalMs;
    outTelemetry.simulationMs = simMs;
    outTelemetry.renderSubmitMs = submitMs;
    outTelemetry.driverQueueMs = presentMs;
    outTelemetry.gpuRenderMs = (totalMs > (simMs + submitMs)) ? (totalMs - simMs - submitMs) : 0.0f;
    return true;
}

IntelXeLLBackend::IntelXeLLBackend(const IntelXeLLOps& customOps)
    : useCustomOps_(true), customOps_(customOps) {}

IntelXeLLBackend::~IntelXeLLBackend() {
    shutdown();
}

bool IntelXeLLBackend::initialize(ID3D11Device* /*d3d11Dev*/, ID3D12Device* d3d12Dev) {
    shutdown();
    abandoned_.store(false, std::memory_order_release);

    // Invariant #6: Intel XeLL is strictly D3D12-only; never activates in pure D3D11 mode.
    if (!d3d12Dev) {
        wcsncpy_s(unavailableReason_,
                  L"Intel XeLL requires an active D3D12 device (unavailable in pure D3D11 mode).",
                  _TRUNCATE);
        return false;
    }

    if (!useCustomOps_) {
        if (isRunningUnderWineLocal()) {
            wcsncpy_s(unavailableReason_, L"Intel XeLL bypassed under Wine/Proton.", _TRUNCATE);
            return false;
        }
        if (GetModuleHandleW(L"renderdoc.dll") != nullptr) {
            wcsncpy_s(unavailableReason_, L"Intel XeLL bypassed under RenderDoc.", _TRUNCATE);
            return false;
        }

        HMODULE mod = tryLoadLibXeLL();
        if (!mod) {
            wcsncpy_s(unavailableReason_,
                      L"libxell.dll not found alongside game/EDPE binary (Intel XeSS SDK 3.0+).",
                      _TRUNCATE);
            return false;
        }

        fnCreateContext_ = reinterpret_cast<void*>(GetProcAddress(mod, "xellD3D12CreateContext"));
        fnDestroyContext_ = reinterpret_cast<void*>(GetProcAddress(mod, "xellDestroyContext"));
        fnSetSleepMode_ = reinterpret_cast<void*>(GetProcAddress(mod, "xellSetSleepMode"));
        fnSleep_ = reinterpret_cast<void*>(GetProcAddress(mod, "xellSleep"));
        fnAddMarkerData_ = reinterpret_cast<void*>(GetProcAddress(mod, "xellAddMarkerData"));
        fnGetFramesReports_ = reinterpret_cast<void*>(GetProcAddress(mod, "xellGetFramesReports"));

        if (!fnCreateContext_ || !fnDestroyContext_ || !fnSetSleepMode_ || !fnSleep_ || !fnAddMarkerData_) {
            FreeLibrary(mod);
            fnCreateContext_ = fnDestroyContext_ = fnSetSleepMode_ = fnSleep_ = fnAddMarkerData_ = fnGetFramesReports_ = nullptr;
            wcsncpy_s(unavailableReason_, L"libxell.dll is missing required XeLL D3D12 exports.", _TRUNCATE);
            return false;
        }

        void* handle = nullptr;
        const int32_t rc = reinterpret_cast<PFN_xellD3D12CreateContext>(fnCreateContext_)(d3d12Dev, &handle);
        if (rc != kXellResultSuccess || !handle) {
            FreeLibrary(mod);
            fnCreateContext_ = fnDestroyContext_ = fnSetSleepMode_ = fnSleep_ = fnAddMarkerData_ = fnGetFramesReports_ = nullptr;
            swprintf_s(unavailableReason_, L"xellD3D12CreateContext failed (rc=%d).", rc);
            return false;
        }

        dllModule_ = static_cast<void*>(mod);
        xellHandle_ = handle;
    } else {
        if (!customOps_.createContext) {
            wcsncpy_s(unavailableReason_, L"Custom XeLL ops missing createContext.", _TRUNCATE);
            return false;
        }
        void* handle = nullptr;
        const int32_t rc = customOps_.createContext(customOps_.ctx, d3d12Dev, &handle);
        if (rc != kXellResultSuccess || !handle) {
            swprintf_s(unavailableReason_, L"xellD3D12CreateContext failed (rc=%d).", rc);
            return false;
        }
        xellHandle_ = handle;
    }

    hasAppliedSleepMode_ = false;
    lastAppliedIntervalUs_.store(0u, std::memory_order_release);
    lastAppliedLowLatency_ = false;
    lastAppliedBoost_ = false;
    lastTelemetryPollTickMs_ = 0;
    unavailableReason_[0] = L'\0';
    available_.store(true, std::memory_order_release);
    active_.store(false, std::memory_order_release);
    configuredMode_.store(LatencyMode::Off, std::memory_order_release);
    {
        std::lock_guard<std::mutex> lock(telemetryMutex_);
        cachedTelemetry_ = {};
    }
    EdpeLog(L"EDPE: Intel XeLL (D3D12) latency backend initialized.");
    return true;
}

void IntelXeLLBackend::shutdown() {
    if (abandoned_.load(std::memory_order_acquire)) {
        return;
    }
    if (xellHandle_) {
        if (active_.load(std::memory_order_acquire)) {
            configure(LatencyMode::Off, 0.0f, false);
        }
        if (useCustomOps_) {
            if (customOps_.destroyContext) {
                customOps_.destroyContext(customOps_.ctx, xellHandle_);
            }
        } else if (fnDestroyContext_) {
            reinterpret_cast<PFN_xellDestroyContext>(fnDestroyContext_)(xellHandle_);
        }
        xellHandle_ = nullptr;
    }
    if (dllModule_) {
        FreeLibrary(static_cast<HMODULE>(dllModule_));
        dllModule_ = nullptr;
    }
    fnCreateContext_ = fnDestroyContext_ = fnSetSleepMode_ = fnSleep_ = fnAddMarkerData_ = fnGetFramesReports_ = nullptr;
    hasAppliedSleepMode_ = false;
    available_.store(false, std::memory_order_release);
    active_.store(false, std::memory_order_release);
    configuredMode_.store(LatencyMode::Off, std::memory_order_release);
    {
        std::lock_guard<std::mutex> lock(telemetryMutex_);
        cachedTelemetry_ = {};
    }
}

void IntelXeLLBackend::abandonForProcessExit() {
    abandoned_.store(true, std::memory_order_release);
    available_.store(false, std::memory_order_release);
    active_.store(false, std::memory_order_release);
    configuredMode_.store(LatencyMode::Off, std::memory_order_release);
    xellHandle_ = nullptr;
    dllModule_ = nullptr;
}

void IntelXeLLBackend::configure(LatencyMode mode, float maxFpsCap, bool /*fgActive*/) {
    if (abandoned_.load(std::memory_order_acquire) || !available_.load(std::memory_order_acquire) || !xellHandle_) {
        return;
    }
    const bool enable = (mode != LatencyMode::Off);
    const bool boost = (mode == LatencyMode::OnBoost);
    const uint32_t intervalUs = (enable && maxFpsCap >= 10.0f)
        ? static_cast<uint32_t>(std::lround(1'000'000.0f / maxFpsCap))
        : 0u;

    if (hasAppliedSleepMode_ &&
        lastAppliedLowLatency_ == enable &&
        lastAppliedBoost_ == boost &&
        lastAppliedIntervalUs_.load(std::memory_order_acquire) == intervalUs) {
        return;
    }

    int32_t rc = kXellResultSuccess;
    if (useCustomOps_) {
        if (customOps_.setSleepMode) {
            rc = customOps_.setSleepMode(customOps_.ctx, xellHandle_, intervalUs, enable, boost);
        }
    } else if (fnSetSleepMode_) {
        XellSleepParamsAbi params{};
        params.minimumIntervalUs = intervalUs;
        params.bLowLatencyMode = enable ? 1u : 0u;
        params.bLowLatencyBoost = boost ? 1u : 0u;
        rc = reinterpret_cast<PFN_xellSetSleepMode>(fnSetSleepMode_)(xellHandle_, &params);
    }

    if (rc == kXellResultSuccess) {
        hasAppliedSleepMode_ = true;
        lastAppliedLowLatency_ = enable;
        lastAppliedBoost_ = boost;
        lastAppliedIntervalUs_.store(intervalUs, std::memory_order_release);
        configuredMode_.store(mode, std::memory_order_release);
        active_.store(enable, std::memory_order_release);
    } else {
        active_.store(false, std::memory_order_release);
    }
}

void IntelXeLLBackend::sleep(uint64_t nextFrameId) {
    if (abandoned_.load(std::memory_order_acquire) || !available_.load(std::memory_order_acquire) ||
        !active_.load(std::memory_order_acquire) || !xellHandle_) {
        return;
    }
    const uint32_t fid = static_cast<uint32_t>(nextFrameId & 0xFFFFFFFFULL);
    if (useCustomOps_) {
        if (customOps_.sleep) {
            customOps_.sleep(customOps_.ctx, xellHandle_, fid);
        }
    } else if (fnSleep_) {
        reinterpret_cast<PFN_xellSleep>(fnSleep_)(xellHandle_, fid);
    }
    pollTelemetryLocked();
}

void IntelXeLLBackend::setMarker(LatencyMarker marker, uint64_t frameId) {
    if (abandoned_.load(std::memory_order_acquire) || !available_.load(std::memory_order_acquire) ||
        !active_.load(std::memory_order_acquire) || !xellHandle_) {
        return;
    }
    uint32_t xellMarker = 0;
    if (!mapLatencyMarkerToXeLL(marker, xellMarker)) {
        return;
    }
    const uint32_t fid = static_cast<uint32_t>(frameId & 0xFFFFFFFFULL);
    if (useCustomOps_) {
        if (customOps_.addMarkerData) {
            customOps_.addMarkerData(customOps_.ctx, xellHandle_, fid, xellMarker);
        }
    } else if (fnAddMarkerData_) {
        reinterpret_cast<PFN_xellAddMarkerData>(fnAddMarkerData_)(xellHandle_, fid, xellMarker);
    }
}

void IntelXeLLBackend::pollTelemetryLocked() {
    if (!useCustomOps_) {
        const uint64_t nowTick = GetTickCount64();
        if (lastTelemetryPollTickMs_ != 0 && (nowTick - lastTelemetryPollTickMs_) < 100ULL) {
            return;
        }
        lastTelemetryPollTickMs_ = nowTick;
    }

    XeLLFrameReportSample samples[kXellFrameReportCount]{};
    int32_t rc = -1;
    if (useCustomOps_) {
        if (customOps_.getFramesReports) {
            rc = customOps_.getFramesReports(customOps_.ctx, xellHandle_, samples);
        }
    } else if (fnGetFramesReports_) {
        XellFrameReportAbi raw[kXellFrameReportCount]{};
        rc = reinterpret_cast<PFN_xellGetFramesReports>(fnGetFramesReports_)(xellHandle_, raw);
        if (rc == kXellResultSuccess) {
            for (size_t i = 0; i < kXellFrameReportCount; ++i) {
                samples[i].frameId = raw[i].m_frame_id;
                samples[i].simStartNs = raw[i].m_sim_start_ts;
                samples[i].simEndNs = raw[i].m_sim_end_ts;
                samples[i].renderSubmitStartNs = raw[i].m_render_submit_start_ts;
                samples[i].renderSubmitEndNs = raw[i].m_render_submit_end_ts;
                samples[i].presentStartNs = raw[i].m_present_start_ts;
                samples[i].presentEndNs = raw[i].m_present_end_ts;
            }
        }
    }

    if (rc == kXellResultSuccess) {
        LatencyTelemetry tel{};
        parseXeLLFrameReports(samples, kXellFrameReportCount, tel);
        std::lock_guard<std::mutex> lock(telemetryMutex_);
        cachedTelemetry_ = tel;
    }
}

LatencyTelemetry IntelXeLLBackend::queryTelemetry() const {
    LatencyTelemetry tel{};
    const bool isAvail = available_.load(std::memory_order_acquire);
    const bool isActive = active_.load(std::memory_order_acquire);
    {
        std::lock_guard<std::mutex> lock(telemetryMutex_);
        tel = cachedTelemetry_;
        if (!isAvail) {
            wcsncpy_s(tel.statusText, unavailableReason_, _TRUNCATE);
        } else if (!isActive) {
            wcsncpy_s(tel.statusText, L"Standby", _TRUNCATE);
        } else {
            wcsncpy_s(tel.statusText, L"Intel XeLL (D3D12) On", _TRUNCATE);
        }
    }
    tel.activeBackend = LatencyBackendKind::IntelXeLLD3D12;
    tel.available = isAvail;
    tel.active = isActive;
    tel.activeMode = isActive ? configuredMode_.load(std::memory_order_acquire) : LatencyMode::Off;
    tel.ownsFrameCap = (isActive && lastAppliedIntervalUs_.load(std::memory_order_acquire) > 0u);
    tel.flashIndicatorSupported = false;
    return tel;
}

} // namespace edpe
