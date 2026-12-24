#include "nvidia_sl_fg_backend.h"

#include "code_hook.h"
#include "guarded_call.h"
#include "log.h"
#include "renderdoc_support.h"
#include "sl_reflex_telemetry.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#if defined(EDPE_ENABLE_NGX) && EDPE_ENABLE_NGX
#include <nvsdk_ngx_defs.h>
#include <nvsdk_ngx_defs_dlssg.h>
#include <nvsdk_ngx_params.h>
#endif

#if defined(EDPE_ENABLE_STREAMLINE) && EDPE_ENABLE_STREAMLINE
#include <sl.h>
#include <sl_consts.h>
#include <sl_core_api.h>
#include <sl_core_types.h>
#include <sl_dlss_g.h>
#include <sl_pcl.h>
#include <sl_reflex.h>
#include <sl_result.h>
#include <sl_security.h>
#include <sl_version.h>
#endif

#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <mutex>
#include <optional>
#include <string>

namespace edpe {

namespace {

// EDPE-owned Project ID (also used for NGX DLSS SR; never reused from EDVR).
constexpr const char* kEdpeProjectId = "48d353f3-d07b-4048-876b-09f8622f5a27";

template <size_t N>
void copyWideTrunc(wchar_t (&dst)[N], const wchar_t* src) {
    if (!src) {
        dst[0] = L'\0';
        return;
    }
    std::wcsncpy(dst, src, N - 1);
    dst[N - 1] = L'\0';
}

bool isRunningUnderWine() {
    static const bool s_underWine = []() {
        HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
        return ntdll && (GetProcAddress(ntdll, "wine_get_version") != nullptr);
    }();
    return s_underWine;
}

std::wstring directoryOfModule(HMODULE mod) {
    wchar_t buf[MAX_PATH]{};
    const DWORD len = GetModuleFileNameW(mod, buf, MAX_PATH);
    if (len == 0 || len >= MAX_PATH) return {};
    std::wstring s(buf, len);
    const size_t slash = s.find_last_of(L"\\/");
    return (slash != std::wstring::npos) ? s.substr(0, slash) : std::wstring{};
}

std::wstring findInterposerPath(std::wstring* outPluginDir) {
    HMODULE selfMod = nullptr;
    GetModuleHandleExW(
        GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
        reinterpret_cast<LPCWSTR>(&findInterposerPath),
        &selfMod);

    const std::wstring selfDir = directoryOfModule(selfMod);
    const std::wstring exeDir = directoryOfModule(nullptr);

    const std::wstring candidates[] = {selfDir, exeDir};
    for (const auto& dir : candidates) {
        if (dir.empty()) continue;
        const std::wstring dllPath = dir + L"\\sl.interposer.dll";
        const DWORD attrs = GetFileAttributesW(dllPath.c_str());
        if (attrs != INVALID_FILE_ATTRIBUTES && !(attrs & FILE_ATTRIBUTE_DIRECTORY)) {
            if (outPluginDir) *outPluginDir = dir;
            return dllPath;
        }
    }
    return {};
}

#if defined(EDPE_ENABLE_STREAMLINE) && EDPE_ENABLE_STREAMLINE

std::atomic<uint32_t> g_dlssgRequestedPreset{static_cast<uint32_t>(kDefaultDlssgPreset)};
std::atomic<bool> g_dlssgNgxHookInstalled{false};
std::atomic<bool> g_dlssgNgxPresetApplied{false};
std::atomic<uint32_t> g_dlssgLastHookedUiRecomp{0u};
std::atomic<uint32_t> g_dlssgLastHookedLiteBlend{0u};

#if defined(EDPE_ENABLE_NGX) && EDPE_ENABLE_NGX
using PfnNgxD3D12CreateFeature = NVSDK_NGX_Result(NVSDK_CONV*)(
    ID3D12GraphicsCommandList*,
    NVSDK_NGX_Feature,
    NVSDK_NGX_Parameter*,
    NVSDK_NGX_Handle**);

std::atomic<PfnNgxD3D12CreateFeature> g_origNgxD3D12CreateFeature{nullptr};

NVSDK_NGX_Result NVSDK_CONV hookedNgxD3D12CreateFeature(
    ID3D12GraphicsCommandList* cmdList,
    NVSDK_NGX_Feature featureId,
    NVSDK_NGX_Parameter* params,
    NVSDK_NGX_Handle** outHandle) {
    const PfnNgxD3D12CreateFeature orig =
        g_origNgxD3D12CreateFeature.load(std::memory_order_acquire);
    if (featureId == NVSDK_NGX_Feature_FrameGeneration && params != nullptr) {
        const DlssgPreset preset = sanitizeDlssgPreset(
            static_cast<int>(g_dlssgRequestedPreset.load(std::memory_order_acquire)));
        const unsigned int liteBlend = shouldEnableNgxLiteCandidateBlending(preset) ? 1u : 0u;
        params->Set(NVSDK_NGX_DLSSG_Parameter_LiteCandidateBlendingEnabled, liteBlend);
        if (preset != DlssgPreset::PresetB) {
            params->Set(NVSDK_NGX_DLSSG_Parameter_UserInterfaceRecompositionEnabled, 0u);
        }
        unsigned int uiRecomp = 0u;
        params->Get(NVSDK_NGX_DLSSG_Parameter_UserInterfaceRecompositionEnabled, &uiRecomp);
        g_dlssgLastHookedUiRecomp.store(uiRecomp, std::memory_order_relaxed);
        g_dlssgLastHookedLiteBlend.store(liteBlend, std::memory_order_relaxed);
        g_dlssgNgxPresetApplied.store(true, std::memory_order_release);

        wchar_t msg[192]{};
        std::swprintf(
            msg,
            192,
            L"[EDPE][SL] NVSDK_NGX_D3D12_CreateFeature(DLSS-G): preset=%ls (uiRecomp=%u, liteBlend=%u)",
            dlssgPresetLetterW(preset),
            uiRecomp,
            liteBlend);
        EdpeLog(msg);
    }
    return orig ? orig(cmdList, featureId, params, outHandle) : NVSDK_NGX_Result_Fail;
}

class NgxDlssgPresetHook {
public:
    static NgxDlssgPresetHook& instance() {
        static NgxDlssgPresetHook s_hook;
        return s_hook;
    }

    bool ensureInstalled() {
        std::lock_guard<std::mutex> lock(mutex_);
        if (g_dlssgNgxHookInstalled.load(std::memory_order_acquire)) {
            return true;
        }
        HMODULE ngxMod = GetModuleHandleW(L"_nvngx.dll");
        if (!ngxMod) {
            ngxMod = GetModuleHandleW(L"nvngx.dll");
        }
        if (!ngxMod) {
            return false;
        }

        void* target = reinterpret_cast<void*>(GetProcAddress(ngxMod, "NVSDK_NGX_D3D12_CreateFeature"));
        if (!target) {
            if (!loggedFailure_) {
                loggedFailure_ = true;
                EdpeLog(L"[EDPE][SL] Failed to locate NVSDK_NGX_D3D12_CreateFeature export for DLSS-G preset selection; failing open.");
            }
            return false;
        }

        constexpr size_t kRelaySize = 64u;
        auto* relay = static_cast<uint8_t*>(CodeHook::allocateNear(target, kRelaySize));
        if (!relay) {
            if (!loggedFailure_) {
                loggedFailure_ = true;
                EdpeLog(L"[EDPE][SL] Failed to install NVSDK_NGX_D3D12_CreateFeature hook for DLSS-G preset selection; failing open.");
            }
            return false;
        }

        const intptr_t delta =
            reinterpret_cast<intptr_t>(relay) - (reinterpret_cast<intptr_t>(target) + 5);
        constexpr intptr_t kMaxDelta = static_cast<intptr_t>(INT32_MAX) - 0x10000;
        if (delta < -kMaxDelta || delta > kMaxDelta) {
            VirtualFree(relay, 0, MEM_RELEASE);
            if (!loggedFailure_) {
                loggedFailure_ = true;
                EdpeLog(L"[EDPE][SL] Failed to install NVSDK_NGX_D3D12_CreateFeature hook for DLSS-G preset selection; failing open.");
            }
            return false;
        }

        const uintptr_t absDetour = reinterpret_cast<uintptr_t>(&hookedNgxD3D12CreateFeature);
        relay[0] = 0xFF;
        relay[1] = 0x25;
        relay[2] = 0x00;
        relay[3] = 0x00;
        relay[4] = 0x00;
        relay[5] = 0x00;
        std::memcpy(relay + 6, &absDetour, sizeof(absDetour));
        DWORD oldProt = 0;
        VirtualProtect(relay, kRelaySize, PAGE_EXECUTE_READ, &oldProt);
        FlushInstructionCache(GetCurrentProcess(), relay, kRelaySize);

        hook_.setHoldOpen(true);
        void* origPtr = nullptr;
        if (!hook_.prepareTrampoline(target, &origPtr) || !origPtr) {
            hook_.discardPrepared();
            VirtualFree(relay, 0, MEM_RELEASE);
            if (!loggedFailure_) {
                loggedFailure_ = true;
                EdpeLog(L"[EDPE][SL] Failed to install NVSDK_NGX_D3D12_CreateFeature hook for DLSS-G preset selection; failing open.");
            }
            return false;
        }

        g_origNgxD3D12CreateFeature.store(
            reinterpret_cast<PfnNgxD3D12CreateFeature>(origPtr), std::memory_order_release);

        if (!hook_.commitPatch(relay)) {
            g_origNgxD3D12CreateFeature.store(nullptr, std::memory_order_release);
            VirtualFree(relay, 0, MEM_RELEASE);
            if (!loggedFailure_) {
                loggedFailure_ = true;
                EdpeLog(L"[EDPE][SL] Failed to install NVSDK_NGX_D3D12_CreateFeature hook for DLSS-G preset selection; failing open.");
            }
            return false;
        }

        relayPage_ = relay;
        g_dlssgNgxHookInstalled.store(true, std::memory_order_release);
        EdpeLog(L"[EDPE][SL] Installed NVSDK_NGX_D3D12_CreateFeature hook for DLSS-G presets (default=Preset C).");
        return true;
    }

private:
    NgxDlssgPresetHook() = default;

    std::mutex mutex_;
    CodeHook hook_;
    uint8_t* relayPage_ = nullptr;
    bool loggedFailure_ = false;
};
#else
class NgxDlssgPresetHook {
public:
    static NgxDlssgPresetHook& instance() {
        static NgxDlssgPresetHook s_hook;
        return s_hook;
    }
    bool ensureInstalled() { return false; }
};
#endif

const char* slResultToString(sl::Result r) {
    switch (r) {
    case sl::Result::eOk: return "eOk";
    case sl::Result::eErrorIO: return "eErrorIO";
    case sl::Result::eErrorDriverOutOfDate: return "eErrorDriverOutOfDate";
    case sl::Result::eErrorOSOutOfDate: return "eErrorOSOutOfDate";
    case sl::Result::eErrorOSDisabledHWS: return "eErrorOSDisabledHWS";
    case sl::Result::eErrorDeviceNotCreated: return "eErrorDeviceNotCreated";
    case sl::Result::eErrorNoSupportedAdapterFound: return "eErrorNoSupportedAdapterFound";
    case sl::Result::eErrorAdapterNotSupported: return "eErrorAdapterNotSupported";
    case sl::Result::eErrorNoPlugins: return "eErrorNoPlugins";
    case sl::Result::eErrorVulkanAPI: return "eErrorVulkanAPI";
    case sl::Result::eErrorDXGIAPI: return "eErrorDXGIAPI";
    case sl::Result::eErrorD3DAPI: return "eErrorD3DAPI";
    case sl::Result::eErrorNVAPI: return "eErrorNVAPI";
    case sl::Result::eErrorReflexAPI: return "eErrorReflexAPI";
    case sl::Result::eErrorNGXFailed: return "eErrorNGXFailed";
    case sl::Result::eErrorJSONParsing: return "eErrorJSONParsing";
    case sl::Result::eErrorMissingProxy: return "eErrorMissingProxy";
    case sl::Result::eErrorMissingResourceState: return "eErrorMissingResourceState";
    case sl::Result::eErrorInvalidIntegration: return "eErrorInvalidIntegration";
    case sl::Result::eErrorMissingInputParameter: return "eErrorMissingInputParameter";
    case sl::Result::eErrorNotInitialized: return "eErrorNotInitialized";
    case sl::Result::eErrorComputeFailed: return "eErrorComputeFailed";
    case sl::Result::eErrorInitNotCalled: return "eErrorInitNotCalled";
    case sl::Result::eErrorInvalidParameter: return "eErrorInvalidParameter";
    case sl::Result::eErrorMissingConstants: return "eErrorMissingConstants";
    case sl::Result::eErrorDuplicatedConstants: return "eErrorDuplicatedConstants";
    case sl::Result::eErrorMissingOrInvalidAPI: return "eErrorMissingOrInvalidAPI";
    case sl::Result::eErrorCommonConstantsMissing: return "eErrorCommonConstantsMissing";
    case sl::Result::eErrorUnsupportedInterface: return "eErrorUnsupportedInterface";
    case sl::Result::eErrorFeatureMissing: return "eErrorFeatureMissing";
    case sl::Result::eErrorFeatureNotSupported: return "eErrorFeatureNotSupported";
    case sl::Result::eErrorFeatureMissingHooks: return "eErrorFeatureMissingHooks";
    case sl::Result::eErrorFeatureFailedToLoad: return "eErrorFeatureFailedToLoad";
    case sl::Result::eErrorFeatureWrongPriority: return "eErrorFeatureWrongPriority";
    case sl::Result::eErrorFeatureMissingDependency: return "eErrorFeatureMissingDependency";
    case sl::Result::eErrorFeatureManagerInvalidState: return "eErrorFeatureManagerInvalidState";
    case sl::Result::eErrorInvalidState: return "eErrorInvalidState";
    case sl::Result::eWarnOutOfVRAM: return "eWarnOutOfVRAM";
    default: return "eUnknownError";
    }
}

template <typename Call>
sl::Result callSlGuarded(const wchar_t* stage, std::atomic<bool>* threw, Call&& call) {
    return callGuarded<sl::Result>(
        sl::Result::eErrorInvalidState, threw, std::forward<Call>(call), [&](const char* what) {
            wchar_t buf[384]{};
            if (what && what[0]) {
                std::swprintf(buf, 384, L"[EDPE][SL] %ls threw an exception: %.200hs", stage, what);
            } else {
                std::swprintf(buf, 384, L"[EDPE][SL] %ls threw an exception", stage);
            }
            EdpeLog(buf);
        });
}

void slApiErrorCallback(const sl::APIError& err) {
    wchar_t buf[160]{};
    std::swprintf(buf, 160, L"[EDPE][Streamline] Async APIError HRESULT=0x%08X",
                  static_cast<unsigned>(err.hres));
    EdpeLog(buf);
}

sl::float4x4 toSlMatrix(const float (&m)[16]) {
    sl::float4x4 out{};
    out.setRow(0, {m[0], m[1], m[2], m[3]});
    out.setRow(1, {m[4], m[5], m[6], m[7]});
    out.setRow(2, {m[8], m[9], m[10], m[11]});
    out.setRow(3, {m[12], m[13], m[14], m[15]});
    return out;
}

struct SlApiTable {
    HMODULE interposer = nullptr;
    PFun_slInit* slInit = nullptr;
    PFun_slShutdown* slShutdown = nullptr;
    PFun_slIsFeatureSupported* slIsFeatureSupported = nullptr;
    PFun_slIsFeatureLoaded* slIsFeatureLoaded = nullptr;
    PFun_slSetFeatureLoaded* slSetFeatureLoaded = nullptr;
    PFun_slGetFeatureRequirements* slGetFeatureRequirements = nullptr;
    PFun_slGetFeatureVersion* slGetFeatureVersion = nullptr;
    PFun_slUpgradeInterface* slUpgradeInterface = nullptr;
    PFun_slGetNativeInterface* slGetNativeInterface = nullptr;
    PFun_slGetFeatureFunction* slGetFeatureFunction = nullptr;
    PFun_slGetNewFrameToken* slGetNewFrameToken = nullptr;
    PFun_slSetD3DDevice* slSetD3DDevice = nullptr;
    PFun_slSetConstants* slSetConstants = nullptr;
    PFun_slSetTagForFrame* slSetTagForFrame = nullptr;

    PFun_slDLSSGGetState* slDLSSGGetState = nullptr;
    PFun_slDLSSGSetOptions* slDLSSGSetOptions = nullptr;

    PFun_slReflexGetState* slReflexGetState = nullptr;
    PFun_slReflexSetOptions* slReflexSetOptions = nullptr;
    PFun_slReflexSleep* slReflexSleep = nullptr;

    PFun_slPCLSetOptions* slPCLSetOptions = nullptr;
    PFun_slPCLSetMarker* slPCLSetMarker = nullptr;

    bool loadInterposer(StreamlineStatusSnapshot& snap) {
        if (interposer) return true;

        std::wstring pluginDir;
        const std::wstring dllPath = findInterposerPath(&pluginDir);
        if (dllPath.empty()) {
            std::wcsncpy(snap.unavailableReason,
                         L"sl.interposer.dll not found alongside binary.",
                         255);
            return false;
        }
        snap.interposerFound = true;

        if (!sl::security::verifyEmbeddedSignature(dllPath.c_str())) {
            if (isRunningUnderWine()) {
                std::wcsncpy(
                    snap.unavailableReason,
                    L"sl.interposer.dll embedded signature verification failed under Wine/Proton.",
                    255);
            } else {
                std::wcsncpy(
                    snap.unavailableReason,
                    L"sl.interposer.dll failed NVIDIA embedded digital signature verification.",
                    255);
            }
            return false;
        }
        snap.signatureVerified = true;

        HMODULE mod = LoadLibraryW(dllPath.c_str());
        if (!mod) {
            std::swprintf(snap.unavailableReason, 255,
                          L"LoadLibraryW(sl.interposer.dll) failed (err=%lu).", GetLastError());
            return false;
        }

        auto resolve = [&](auto& fn, const char* sym) -> bool {
            fn = reinterpret_cast<std::decay_t<decltype(fn)>>(GetProcAddress(mod, sym));
            return fn != nullptr;
        };

        const bool coreOk =
            resolve(slInit, "slInit") &&
            resolve(slShutdown, "slShutdown") &&
            resolve(slIsFeatureSupported, "slIsFeatureSupported") &&
            resolve(slIsFeatureLoaded, "slIsFeatureLoaded") &&
            resolve(slSetFeatureLoaded, "slSetFeatureLoaded") &&
            resolve(slGetFeatureRequirements, "slGetFeatureRequirements") &&
            resolve(slGetFeatureVersion, "slGetFeatureVersion") &&
            resolve(slUpgradeInterface, "slUpgradeInterface") &&
            resolve(slGetNativeInterface, "slGetNativeInterface") &&
            resolve(slGetFeatureFunction, "slGetFeatureFunction") &&
            resolve(slGetNewFrameToken, "slGetNewFrameToken") &&
            resolve(slSetD3DDevice, "slSetD3DDevice") &&
            resolve(slSetConstants, "slSetConstants") &&
            resolve(slSetTagForFrame, "slSetTagForFrame");

        if (!coreOk) {
            FreeLibrary(mod);
            std::wcsncpy(snap.unavailableReason,
                         L"sl.interposer.dll is missing required Streamline v2 exports.",
                         255);
            return false;
        }

        interposer = mod;
        return true;
    }

    bool resolveFeatureFunctions() {
        void* fn = nullptr;
        if (slGetFeatureFunction(sl::kFeatureDLSS_G, "slDLSSGGetState", fn) == sl::Result::eOk) {
            slDLSSGGetState = reinterpret_cast<PFun_slDLSSGGetState*>(fn);
        }
        if (slGetFeatureFunction(sl::kFeatureDLSS_G, "slDLSSGSetOptions", fn) == sl::Result::eOk) {
            slDLSSGSetOptions = reinterpret_cast<PFun_slDLSSGSetOptions*>(fn);
        }
        if (slGetFeatureFunction(sl::kFeatureReflex, "slReflexGetState", fn) == sl::Result::eOk) {
            slReflexGetState = reinterpret_cast<PFun_slReflexGetState*>(fn);
        }
        if (slGetFeatureFunction(sl::kFeatureReflex, "slReflexSetOptions", fn) == sl::Result::eOk) {
            slReflexSetOptions = reinterpret_cast<PFun_slReflexSetOptions*>(fn);
        }
        if (slGetFeatureFunction(sl::kFeatureReflex, "slReflexSleep", fn) == sl::Result::eOk) {
            slReflexSleep = reinterpret_cast<PFun_slReflexSleep*>(fn);
        }
        if (slGetFeatureFunction(sl::kFeaturePCL, "slPCLSetOptions", fn) == sl::Result::eOk) {
            slPCLSetOptions = reinterpret_cast<PFun_slPCLSetOptions*>(fn);
        }
        if (slGetFeatureFunction(sl::kFeaturePCL, "slPCLSetMarker", fn) == sl::Result::eOk) {
            slPCLSetMarker = reinterpret_cast<PFun_slPCLSetMarker*>(fn);
        }
        return (slReflexSetOptions != nullptr);
    }

    void resetNonOwning() {
        slDLSSGGetState = nullptr;
        slDLSSGSetOptions = nullptr;
        slReflexGetState = nullptr;
        slReflexSetOptions = nullptr;
        slReflexSleep = nullptr;
        slPCLSetOptions = nullptr;
        slPCLSetMarker = nullptr;

        slInit = nullptr;
        slShutdown = nullptr;
        slIsFeatureSupported = nullptr;
        slIsFeatureLoaded = nullptr;
        slSetFeatureLoaded = nullptr;
        slGetFeatureRequirements = nullptr;
        slGetFeatureVersion = nullptr;
        slUpgradeInterface = nullptr;
        slGetNativeInterface = nullptr;
        slGetFeatureFunction = nullptr;
        slGetNewFrameToken = nullptr;
        slSetD3DDevice = nullptr;
        slSetConstants = nullptr;
        slSetTagForFrame = nullptr;
        interposer = nullptr;
    }

    void unload() {
        HMODULE mod = interposer;
        resetNonOwning();
        if (mod) {
            FreeLibrary(mod);
        }
    }
};

sl::Preferences buildBaseSlPreferences(const wchar_t* const* pluginPaths,
                                       uint32_t numPaths,
                                       const sl::Feature* features,
                                       uint32_t numFeatures) {
    sl::Preferences pref{};
    pref.showConsole = false;
    // CRITICAL: pref.logLevel MUST remain eOff with logMessageCallback = nullptr.
    // Streamline's sl.common.dll installs its own ngxLog function pointer into _nvngx.dll's
    // process-global logging hook whenever logLevel != eOff and NGX initializes during
    // slSetD3DDevice(). Unloading sl.common.dll in slShutdown() leaves _nvngx.dll with a
    // dangling callback pointer and crashes (0xC0000005) on subsequent D3D11 NGX calls (#19).
    pref.logLevel = sl::LogLevel::eOff;
    pref.pathsToPlugins = const_cast<const wchar_t**>(pluginPaths);
    pref.numPathsToPlugins = numPaths;
    pref.pathToLogsAndData = nullptr;
    pref.logMessageCallback = nullptr;
    pref.flags = sl::PreferenceFlags::eDisableCLStateTracking |
                 sl::PreferenceFlags::eDisableDebugText |
                 sl::PreferenceFlags::eUseManualHooking |
                 sl::PreferenceFlags::eUseFrameBasedResourceTagging;
    pref.featuresToLoad = features;
    pref.numFeaturesToLoad = numFeatures;
    pref.engine = sl::EngineType::eCustom;
    pref.engineVersion = "1.0";
    pref.projectId = kEdpeProjectId;
    pref.renderAPI = sl::RenderAPI::eD3D12;
    return pref;
}

void queryAdapterCapabilitiesWithApi(const SlApiTable& sl,
                                     LUID adapterLuid,
                                     StreamlineStatusSnapshot& snapshot) {
    sl::AdapterInfo adapterInfo{};
    adapterInfo.deviceLUID = reinterpret_cast<uint8_t*>(&adapterLuid);
    adapterInfo.deviceLUIDSizeInBytes = sizeof(adapterLuid);

    const sl::Result reflexRc = sl.slIsFeatureSupported(sl::kFeatureReflex, adapterInfo);
    const sl::Result pclRc = sl.slIsFeatureSupported(sl::kFeaturePCL, adapterInfo);
    const sl::Result dlssgRc = sl.slIsFeatureSupported(sl::kFeatureDLSS_G, adapterInfo);

    snapshot.lastReflexSupportCode = static_cast<int32_t>(reflexRc);
    snapshot.lastDlssgSupportCode = static_cast<int32_t>(dlssgRc);
    snapshot.reflexSupported = (reflexRc == sl::Result::eOk);
    snapshot.pclSupported = (pclRc == sl::Result::eOk);
    snapshot.dlssgSupported = (dlssgRc == sl::Result::eOk);

    sl::FeatureVersion fv{};
    if (sl.slGetFeatureVersion(sl::kFeatureDLSS_G, fv) == sl::Result::eOk && fv.versionSL) {
        std::snprintf(snapshot.dlssgVersion, sizeof(snapshot.dlssgVersion), "%u.%u.%u",
                      fv.versionSL.major, fv.versionSL.minor, fv.versionSL.build);
    }
    fv = {};
    if (sl.slGetFeatureVersion(sl::kFeatureReflex, fv) == sl::Result::eOk && fv.versionSL) {
        std::snprintf(snapshot.reflexVersion, sizeof(snapshot.reflexVersion), "%u.%u.%u",
                      fv.versionSL.major, fv.versionSL.minor, fv.versionSL.build);
    }

    if (!snapshot.dlssgSupported) {
        std::swprintf(snapshot.unavailableReason, 255,
                      L"DLSS-G unsupported on active GPU/OS (%S; Reflex=%S).",
                      slResultToString(dlssgRc), slResultToString(reflexRc));
    } else if (!snapshot.reflexSupported) {
        std::wcsncpy(snapshot.unavailableReason,
                     L"Mandatory sl.reflex unavailable for DLSS-G.",
                     255);
    } else {
        snapshot.unavailableReason[0] = L'\0';
    }
}

// Streamline's DLSS-G plugin forbids re-calling slInit() after slShutdown() in the same process
// (eErrorInitNotCalled). Keep sl.interposer.dll and slInit() alive for the process lifetime
// once DLSS-G runtime initialization has started, while startup LUID probes remain transient.
struct SlPersistentCore {
    static SlPersistentCore& instance() {
        static SlPersistentCore s_core;
        return s_core;
    }

    bool ensureInitialized(StreamlineStatusSnapshot& outSnap, SlApiTable& outApi, std::atomic<bool>* faultFlag = nullptr) {
        std::lock_guard<std::mutex> lock(mutex);
        if (!slInitialized) {
            std::wstring pluginDir;
            findInterposerPath(&pluginDir);
            if (!sl.loadInterposer(outSnap)) {
                return false;
            }
            interposerFound = outSnap.interposerFound;
            signatureVerified = outSnap.signatureVerified;

            const wchar_t* pluginPaths[] = {pluginDir.c_str()};
            const sl::Feature features[] = {
                sl::kFeatureDLSS_G,
                sl::kFeatureReflex,
                sl::kFeaturePCL,
            };
            const sl::Preferences pref = buildBaseSlPreferences(
                pluginPaths, pluginDir.empty() ? 0u : 1u,
                features, static_cast<uint32_t>(std::size(features)));

            const sl::Result res = callSlGuarded(
                L"slInit", faultFlag, [&] { return sl.slInit(pref, sl::kSDKVersion); });
            lastSlResult = static_cast<int32_t>(res);
            outSnap.lastSlResult = lastSlResult;
            if (res != sl::Result::eOk) {
                std::swprintf(outSnap.unavailableReason, 255,
                              L"slInit failed: %S", slResultToString(res));
                sl.unload();
                return false;
            }
            slInitialized = true;
            std::snprintf(slVersion, sizeof(slVersion), "%u.%u.%u",
                          SL_VERSION_MAJOR, SL_VERSION_MINOR, SL_VERSION_PATCH);
        }

        outSnap.interposerFound = interposerFound;
        outSnap.signatureVerified = signatureVerified;
        outSnap.slInitialized = slInitialized;
        outSnap.lastSlResult = lastSlResult;
        std::memcpy(outSnap.slVersion, slVersion, sizeof(slVersion));
        outApi = sl;
        outApi.interposer = nullptr; // SlPersistentCore retains process-lifetime ownership.
        return true;
    }

    bool ensureDeviceBound(ID3D12Device* d3d12Device,
                           uint64_t deviceId,
                           StreamlineStatusSnapshot& outSnap,
                           std::atomic<bool>* faultFlag = nullptr) {
        std::lock_guard<std::mutex> lock(mutex);
        if (!slInitialized || !sl.slSetD3DDevice || !d3d12Device) {
            return false;
        }
        if (boundDevice == d3d12Device && boundDeviceId == deviceId && deviceId != 0) {
            outSnap.lastSlResult = static_cast<int32_t>(sl::Result::eOk);
            return true;
        }
        const sl::Result res = callSlGuarded(
            L"slSetD3DDevice", faultFlag, [&] { return sl.slSetD3DDevice(d3d12Device); });
        lastSlResult = static_cast<int32_t>(res);
        outSnap.lastSlResult = lastSlResult;
        if (res != sl::Result::eOk) {
            std::swprintf(outSnap.unavailableReason, 255,
                          L"slSetD3DDevice failed: %S", slResultToString(res));
            return false;
        }
        boundDevice = d3d12Device;
        boundDeviceId = deviceId;
        return true;
    }

    bool probeCapabilitiesForLuid(LUID adapterLuid, StreamlineStatusSnapshot& outSnap) {
        std::lock_guard<std::mutex> lock(mutex);
        if (slInitialized) {
            outSnap.interposerFound = interposerFound;
            outSnap.signatureVerified = signatureVerified;
            outSnap.slInitialized = true;
            outSnap.lastSlResult = lastSlResult;
            std::memcpy(outSnap.slVersion, slVersion, sizeof(slVersion));
            queryAdapterCapabilitiesWithApi(sl, adapterLuid, outSnap);
            return outSnap.dlssgSupported && outSnap.reflexSupported;
        }

        std::wstring pluginDir;
        findInterposerPath(&pluginDir);
        SlApiTable localSl;
        if (!localSl.loadInterposer(outSnap)) {
            return false;
        }

        const wchar_t* pluginPaths[] = {pluginDir.c_str()};
        const sl::Feature features[] = {
            sl::kFeatureDLSS_G,
            sl::kFeatureReflex,
            sl::kFeaturePCL,
        };
        const sl::Preferences pref = buildBaseSlPreferences(
            pluginPaths, pluginDir.empty() ? 0u : 1u,
            features, static_cast<uint32_t>(std::size(features)));

        const sl::Result res = localSl.slInit(pref, sl::kSDKVersion);
        outSnap.lastSlResult = static_cast<int32_t>(res);
        if (res != sl::Result::eOk) {
            std::swprintf(outSnap.unavailableReason, 255,
                          L"slInit failed: %S", slResultToString(res));
            localSl.unload();
            return false;
        }
        outSnap.slInitialized = true;
        std::snprintf(outSnap.slVersion, sizeof(outSnap.slVersion), "%u.%u.%u",
                      SL_VERSION_MAJOR, SL_VERSION_MINOR, SL_VERSION_PATCH);

        queryAdapterCapabilitiesWithApi(localSl, adapterLuid, outSnap);

        localSl.slShutdown();
        outSnap.slInitialized = false;
        localSl.unload();
        return outSnap.dlssgSupported && outSnap.reflexSupported;
    }

    std::mutex mutex;
    SlApiTable sl;
    bool slInitialized = false;
    bool interposerFound = false;
    bool signatureVerified = false;
    ID3D12Device* boundDevice = nullptr;
    uint64_t boundDeviceId = 0;
    char slVersion[32]{};
    int32_t lastSlResult = 0;
};

#endif // EDPE_ENABLE_STREAMLINE

} // namespace

struct NvidiaStreamlineFgBackend::Impl {
    std::mutex mutex;
    D3D12ProxyPresenter* presenter = nullptr;
    bool initialized = false;
    bool lowLatencyBoost = false;
    bool dynamicMfg = false;
    float dynamicTargetFps = 0.0f;
    DlssgPreset dlssgPreset = kDefaultDlssgPreset;
    bool presetRecreatePending = false;
    bool debugView = false;
    bool forceResetNext = true;
    uint32_t lastRenderW = 0;
    uint32_t lastRenderH = 0;
    bool activeInLastEvaluate = false;
    bool renderSubmitActive = false;
    bool probeAttempted = false;
    uint32_t lastAppliedReflexMode = 0;
    float frameLimitFps = 0.0f;
    uint32_t lastAppliedFrameLimitUs = 0;
    std::atomic<bool> reflexFrameLimiterActive{false};
    std::atomic<bool> renderSubmitStartedThisFrame{false};
    std::atomic<bool> faulted{false};

    StreamlineStatusSnapshot snapshot{};

#if defined(EDPE_ENABLE_STREAMLINE) && EDPE_ENABLE_STREAMLINE
    SlApiTable sl;
    sl::ViewportHandle viewport{0};
    sl::FrameToken* currentToken = nullptr;
    uint32_t currentFrameIdx = 0;
    bool hasCurrentFrameIdx = false;
    sl::FrameToken* pendingNextToken = nullptr;
    uint32_t pendingNextFrameIdx = 0;
    bool hasPendingNextToken = false;
    SlInputSampleGate inputSampleGate;
    std::atomic<PFun_slPCLSetMarker*> pclSetMarkerForInput{nullptr};
    mutable std::mutex telemetryMutex;
    LatencyTelemetry reflexTelemetry{};
    uint64_t lastReflexStatePollTickMs = 0;
    bool hasCachedDlssgOpts = false;
    sl::DLSSGOptions cachedDlssgOpts{};
    uint64_t setOptionsCount = 0;
    uint64_t setOptionsErrorCount = 0;
    uint64_t setConstantsErrorCount = 0;
    uint64_t setTagErrorCount = 0;
    bool lastLoggedDebugFlag = false;
    Microsoft::WRL::ComPtr<ID3D12Device> slProxyDevice;
    Microsoft::WRL::ComPtr<IDXGIFactory4> slProxyFactory;
    Microsoft::WRL::ComPtr<ID3D12CommandQueue> slProxyQueue;
    bool swapChainWrapped = false;

    static void onPrePresent(void* userCtx) {
        auto* self = static_cast<Impl*>(userCtx);
        if (!self) return;
        std::lock_guard<std::mutex> lock(self->mutex);
        if (!self->initialized || self->faulted.load(std::memory_order_acquire) || !self->currentToken) return;
        if (self->sl.slPCLSetMarker && self->snapshot.pclSupported) {
            if (self->renderSubmitActive) {
                callSlGuarded(L"slPCLSetMarker(eRenderSubmitEnd)", &self->faulted, [&] {
                    return self->sl.slPCLSetMarker(sl::PCLMarker::eRenderSubmitEnd, *self->currentToken);
                });
                self->renderSubmitActive = false;
            }
            if (!self->faulted.load(std::memory_order_acquire)) {
                callSlGuarded(L"slPCLSetMarker(ePresentStart)", &self->faulted, [&] {
                    return self->sl.slPCLSetMarker(sl::PCLMarker::ePresentStart, *self->currentToken);
                });
            }
        }
    }

    static void onSubmitAborted(void* userData) {
        auto* self = static_cast<Impl*>(userData);
        if (!self) return;
        std::lock_guard<std::mutex> lk(self->mutex);
        if (!self->initialized) return;
        if (self->currentToken && self->renderSubmitActive) {
            // presentFromD3D11Texture failed after prePresentCb_, before prePresentMarkerCb_ (e.g. submitAfterD3D11Signal == 0).
            if (self->sl.slPCLSetMarker && self->snapshot.pclSupported) {
                self->sl.slPCLSetMarker(sl::PCLMarker::eRenderSubmitEnd, *self->currentToken);
            }
            self->renderSubmitActive = false;
            self->activeInLastEvaluate = false;
            self->currentToken = nullptr;
            self->hasCurrentFrameIdx = false;
        } else if (self->hasPendingNextToken && self->pendingNextToken) {
            // presentFromD3D11Texture failed before prePresentCb_ (with or without markRenderSubmitStart()).
            const bool hadEarlySubmit =
                self->renderSubmitStartedThisFrame.exchange(false, std::memory_order_acq_rel);
            if (self->sl.slPCLSetMarker && self->snapshot.pclSupported) {
                self->sl.slPCLSetMarker(
                    hadEarlySubmit ? sl::PCLMarker::eRenderSubmitEnd
                                   : sl::PCLMarker::eSimulationEnd,
                    *self->pendingNextToken);
            }
            self->inputSampleGate.clearToken();
            self->hasPendingNextToken = false;
            self->pendingNextToken = nullptr;
        }
    }

    static void onPostPresent(void* userCtx) {
        auto* self = static_cast<Impl*>(userCtx);
        if (!self) return;
        std::lock_guard<std::mutex> lock(self->mutex);
        if (!self->initialized || self->faulted.load(std::memory_order_acquire)) return;
        if (self->currentToken && self->sl.slPCLSetMarker && self->snapshot.pclSupported) {
            callSlGuarded(L"slPCLSetMarker(ePresentEnd)", &self->faulted, [&] {
                return self->sl.slPCLSetMarker(sl::PCLMarker::ePresentEnd, *self->currentToken);
            });
        }
        if (!self->faulted.load(std::memory_order_acquire) &&
            self->sl.slDLSSGGetState && self->snapshot.dlssgSupported) {
            sl::DLSSGState state{};
            const sl::Result stateRc = callSlGuarded(L"slDLSSGGetState", &self->faulted, [&] {
                return self->sl.slDLSSGGetState(self->viewport, state, nullptr);
            });
            if (stateRc == sl::Result::eOk) {
                self->snapshot.lastPresentedFrames = state.numFramesActuallyPresented;
                self->snapshot.dlssgStatusFlags = static_cast<uint32_t>(state.status);
                self->snapshot.maxFramesToGenerate =
                    (std::max)(1u, state.numFramesToGenerateMax);
                self->snapshot.dynamicMfgSupported =
                    (state.bIsDynamicMFGSupported == sl::Boolean::eTrue);
                self->snapshot.vsyncSupported =
                    (state.bIsVsyncSupportAvailable == sl::Boolean::eTrue);

                self->snapshot.hasInputsCompletionFence =
                    (state.inputsProcessingCompletionFence != nullptr);

                if (state.inputsProcessingCompletionFence &&
                    state.lastPresentInputsProcessingCompletionFenceValue > 0 &&
                    self->presenter) {
                    self->presenter->recordCurrentSlotExternalFence(
                        static_cast<ID3D12Fence*>(state.inputsProcessingCompletionFence),
                        state.lastPresentInputsProcessingCompletionFenceValue);
                }

                const uint32_t statusMask = static_cast<uint32_t>(state.status);
                if (state.status != sl::DLSSGStatus::eOk && self->activeInLastEvaluate) {
                    wchar_t logBuf[256]{};
                    std::swprintf(logBuf, 255,
                                  L"[EDPE][Streamline] DLSS-G status error (%S); failing open to Off.",
                                  NvidiaStreamlineFgBackend::dlssgStatusToString(statusMask));
                    EdpeLog(logBuf);
                    if (self->sl.slDLSSGSetOptions) {
                        sl::DLSSGOptions offOpts{};
                        offOpts.mode = sl::DLSSGMode::eOff;
                        offOpts.flags = sl::DLSSGFlags::eRetainResourcesWhenOff;
                        callSlGuarded(L"slDLSSGSetOptions(Off on error)", &self->faulted, [&] {
                            return self->sl.slDLSSGSetOptions(self->viewport, offOpts);
                        });
                    }
                    self->hasCachedDlssgOpts = false;
                    self->activeInLastEvaluate = false;
                }
            }
        }
        self->renderSubmitStartedThisFrame.store(false, std::memory_order_relaxed);
        if (!self->faulted.load(std::memory_order_acquire) &&
            self->hasCurrentFrameIdx && self->sl.slGetNewFrameToken) {
            const uint32_t nextIdx = self->currentFrameIdx + 1u;
            sl::FrameToken* nextTok = nullptr;
            if (callSlGuarded(L"slGetNewFrameToken(postPresent)", &self->faulted, [&] {
                    return self->sl.slGetNewFrameToken(nextTok, &nextIdx);
                }) == sl::Result::eOk && nextTok) {
                if (self->sl.slReflexSleep && self->snapshot.reflexSupported) {
                    callSlGuarded(L"slReflexSleep(postPresent)", &self->faulted, [&] {
                        return self->sl.slReflexSleep(*nextTok);
                    });
                }
                if (!self->faulted.load(std::memory_order_acquire) &&
                    self->sl.slPCLSetMarker && self->snapshot.pclSupported) {
                    callSlGuarded(L"slPCLSetMarker(eSimulationStart)", &self->faulted, [&] {
                        return self->sl.slPCLSetMarker(sl::PCLMarker::eSimulationStart, *nextTok);
                    });
                }
                if (!self->faulted.load(std::memory_order_acquire)) {
                    self->pendingNextToken = nextTok;
                    self->pendingNextFrameIdx = nextIdx;
                    self->hasPendingNextToken = true;
                    // Publish token for lock-free off-thread eInputSample (nextIdx+1 avoids 0).
                    self->inputSampleGate.publishToken(nextTok, static_cast<uint64_t>(nextIdx) + 1ULL);
                }
            }
        }
        // Rate-limited slReflexGetState() telemetry poll (every 100 ms on present thread under mutex).
        if (!self->faulted.load(std::memory_order_acquire) &&
            self->sl.slReflexGetState && self->snapshot.reflexSupported) {
            const uint64_t nowTick = GetTickCount64();
            if (self->lastReflexStatePollTickMs == 0 ||
                (nowTick - self->lastReflexStatePollTickMs) >= 100ULL) {
                self->lastReflexStatePollTickMs = nowTick;
                sl::ReflexState rState{};
                const sl::Result rRc = callSlGuarded(L"slReflexGetState", &self->faulted, [&] {
                    return self->sl.slReflexGetState(rState);
                });
                if (rRc == sl::Result::eOk) {
                    constexpr size_t kReportCount = std::size(rState.frameReport);
                    SlReflexFrameReportSample samples[kReportCount]{};
                    for (size_t i = 0; i < kReportCount; ++i) {
                        const auto& src = rState.frameReport[i];
                        auto& dst = samples[i];
                        dst.frameID = src.frameID;
                        dst.inputSampleTime = src.inputSampleTime;
                        dst.simStartTime = src.simStartTime;
                        dst.simEndTime = src.simEndTime;
                        dst.renderSubmitStartTime = src.renderSubmitStartTime;
                        dst.renderSubmitEndTime = src.renderSubmitEndTime;
                        dst.presentStartTime = src.presentStartTime;
                        dst.presentEndTime = src.presentEndTime;
                        dst.driverStartTime = src.driverStartTime;
                        dst.driverEndTime = src.driverEndTime;
                        dst.osRenderQueueStartTime = src.osRenderQueueStartTime;
                        dst.osRenderQueueEndTime = src.osRenderQueueEndTime;
                        dst.gpuRenderStartTime = src.gpuRenderStartTime;
                        dst.gpuRenderEndTime = src.gpuRenderEndTime;
                        dst.gpuActiveRenderTimeUs = src.gpuActiveRenderTimeUs;
                        dst.gpuFrameTimeUs = src.gpuFrameTimeUs;
                    }
                    LatencyTelemetry tel{};
                    tel.activeBackend = LatencyBackendKind::NvidiaStreamlineReflex;
                    tel.available = rState.lowLatencyAvailable;
                    tel.active = rState.lowLatencyAvailable;
                    tel.activeMode = self->lowLatencyBoost ? LatencyMode::OnBoost : LatencyMode::On;
                    tel.ownsFrameCap = self->reflexFrameLimiterActive.load(std::memory_order_relaxed);
                    tel.flashIndicatorSupported = !rState.flashIndicatorDriverControlled;
                    parseStreamlineReflexTelemetry(
                        samples, kReportCount, rState.latencyReportAvailable, tel);
                    std::lock_guard<std::mutex> tLock(self->telemetryMutex);
                    self->reflexTelemetry = tel;
                }
            }
        }
        self->currentToken = nullptr;
    }

    bool initAndProbe(ID3D12Device* d3d12Device, uint64_t d3d12DeviceId) {
        if (!d3d12Device) {
            copyWideTrunc(snapshot.unavailableReason, L"Null ID3D12Device.");
            return false;
        }
        if (D3D12ProxyPresenter::isCrossApiPresentBlockedByRenderDoc()) {
            copyWideTrunc(snapshot.unavailableReason,
                          L"Blocked: Windows renderdoc.dll in-process.");
            return false;
        }

        if (!SlPersistentCore::instance().ensureInitialized(snapshot, sl, &faulted)) {
            return false;
        }

        if (!SlPersistentCore::instance().ensureDeviceBound(d3d12Device, d3d12DeviceId, snapshot, &faulted)) {
            sl.resetNonOwning();
            return false;
        }

        NgxDlssgPresetHook::instance().ensureInstalled();

        if (sl.slIsFeatureLoaded && sl.slSetFeatureLoaded) {
            bool isLoaded = false;
            if (sl.slIsFeatureLoaded(sl::kFeatureDLSS_G, isLoaded) == sl::Result::eOk && !isLoaded) {
                (void)sl.slSetFeatureLoaded(sl::kFeatureDLSS_G, true);
            }
        }

        if (!g_dlssgNgxHookInstalled.load(std::memory_order_acquire)) {
            NgxDlssgPresetHook::instance().ensureInstalled();
        }

        queryAdapterCapabilitiesWithApi(sl, d3d12Device->GetAdapterLuid(), snapshot);
        sl.resolveFeatureFunctions();

        auto rollbackDlssgFeature = [&]() {
            if (sl.slSetFeatureLoaded) {
                (void)sl.slSetFeatureLoaded(sl::kFeatureDLSS_G, false);
            }
            sl.resetNonOwning();
        };

        if (!snapshot.dlssgSupported) {
            rollbackDlssgFeature();
            return false;
        }

        if (!sl.slDLSSGGetState || !sl.slDLSSGSetOptions) {
            std::wcsncpy(snapshot.unavailableReason,
                         L"slDLSSGGetState/SetOptions unavailable after slInit.",
                         255);
            rollbackDlssgFeature();
            return false;
        }

        if (!snapshot.reflexSupported || !sl.slReflexSetOptions) {
            std::wcsncpy(snapshot.unavailableReason,
                         L"Mandatory sl.reflex unavailable for DLSS-G.",
                         255);
            rollbackDlssgFeature();
            return false;
        }

        return true;
    }

    bool applyReflexOptions(sl::ReflexMode mode) {
        if (!sl.slReflexSetOptions || !snapshot.reflexSupported) return false;
        const uint32_t desiredLimitUs =
            (frameLimitFps > 0.0f)
                ? static_cast<uint32_t>(
                      (std::max)(1L, std::lround(1000000.0 / static_cast<double>(frameLimitFps))))
                : 0u;
        if (lastAppliedReflexMode == static_cast<uint32_t>(mode) &&
            lastAppliedFrameLimitUs == desiredLimitUs) {
            reflexFrameLimiterActive.store(
                mode != sl::ReflexMode::eOff && desiredLimitUs > 0u,
                std::memory_order_relaxed);
            return true;
        }
        sl::ReflexOptions ro{};
        ro.mode = mode;
        ro.frameLimitUs = desiredLimitUs;
        const sl::Result r = callSlGuarded(L"slReflexSetOptions", &faulted, [&] {
            return sl.slReflexSetOptions(ro);
        });
        if (r == sl::Result::eOk) {
            lastAppliedReflexMode = static_cast<uint32_t>(mode);
            lastAppliedFrameLimitUs = desiredLimitUs;
            reflexFrameLimiterActive.store(
                mode != sl::ReflexMode::eOff && desiredLimitUs > 0u,
                std::memory_order_relaxed);
            if (sl.slPCLSetOptions && snapshot.pclSupported) {
                sl::PCLOptions po{};
                po.virtualKey = sl::PCLHotKey::eUsePingMessage;
                callSlGuarded(L"slPCLSetOptions", &faulted, [&] {
                    return sl.slPCLSetOptions(po);
                });
            }
            return true;
        }
        return false;
    }
#endif
};

NvidiaStreamlineFgBackend::NvidiaStreamlineFgBackend()
    : impl_(std::make_unique<Impl>()) {
#if defined(EDPE_ENABLE_STREAMLINE) && EDPE_ENABLE_STREAMLINE
    std::wstring dir;
    impl_->snapshot.interposerFound = !findInterposerPath(&dir).empty();
    if (!impl_->snapshot.interposerFound) {
        std::wcsncpy(impl_->snapshot.unavailableReason,
                     L"sl.interposer.dll not staged alongside binary.",
                     255);
    }
#else
    std::wcsncpy(impl_->snapshot.unavailableReason,
                 L"Built without Streamline SDK headers (EDPE_ENABLE_STREAMLINE=0).",
                 255);
#endif
}

NvidiaStreamlineFgBackend::~NvidiaStreamlineFgBackend() {
    shutdown();
}

bool NvidiaStreamlineFgBackend::isAvailable() const {
#if defined(EDPE_ENABLE_STREAMLINE) && EDPE_ENABLE_STREAMLINE
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (D3D12ProxyPresenter::isCrossApiPresentBlockedByRenderDoc()) return false;
    if (impl_->probeAttempted) return impl_->snapshot.dlssgSupported;
    if (!impl_->snapshot.interposerFound) {
        std::wstring dir;
        if (findInterposerPath(&dir).empty()) return false;
    }
    return true;
#else
    return false;
#endif
}

const wchar_t* NvidiaStreamlineFgBackend::unavailableReason() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->snapshot.unavailableReason;
}

uint32_t NvidiaStreamlineFgBackend::maxFramesToGenerate() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->snapshot.maxFramesToGenerate;
}

bool NvidiaStreamlineFgBackend::isDynamicMfgSupported() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->snapshot.dynamicMfgSupported;
}

bool NvidiaStreamlineFgBackend::isFaulted() const {
    return impl_->faulted.load(std::memory_order_acquire);
}

bool NvidiaStreamlineFgBackend::initialize(D3D12ProxyPresenter* presenter) {
#if defined(EDPE_ENABLE_STREAMLINE) && EDPE_ENABLE_STREAMLINE
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (impl_->initialized) return true;
    impl_->faulted.store(false, std::memory_order_release);
    if (!presenter || !presenter->isInitialized() || !presenter->bridge().d3d12Device() ||
        !presenter->dxgiFactory() || !presenter->bridge().commandQueue() ||
        !presenter->targetHwnd()) {
        copyWideTrunc(impl_->snapshot.unavailableReason,
                      L"Presenter not initialized for Streamline DLSS-G.");
        return false;
    }

    impl_->probeAttempted = true;
    if (!impl_->initAndProbe(presenter->bridge().d3d12Device(), presenter->bridge().sharedDeviceId())) {
        return false;
    }

    const bool hadPlainSc = (presenter->swapChain() != nullptr);

    auto cleanupInitFailure = [&](bool restorePlainSwapChain) {
        if (restorePlainSwapChain) {
            IDXGISwapChain4* partialSc = presenter->detachSwapChainForWrap();
            if (partialSc) partialSc->Release();
        }
        presenter->bridge().setOverrideCommandQueue(nullptr);
        impl_->slProxyQueue.Reset();
        impl_->slProxyDevice.Reset();
        impl_->slProxyFactory.Reset();
        if (impl_->sl.slSetFeatureLoaded && !impl_->faulted.load(std::memory_order_acquire)) {
            callSlGuarded(L"slSetFeatureLoaded(false)", &impl_->faulted, [&] {
                return impl_->sl.slSetFeatureLoaded(sl::kFeatureDLSS_G, false);
            });
        }
        impl_->sl.resetNonOwning();
        if (restorePlainSwapChain && hadPlainSc && !presenter->suppressPlainSwapChainRestore()) {
            presenter->recreatePlainSwapChain();
        }
    };

    // ManualHooking requires upgrading ID3D12Device + IDXGIFactory, then creating the
    // wrapped ID3D12CommandQueue via slProxyDevice->CreateCommandQueue (slUpgradeInterface
    // does not accept ID3D12CommandQueue directly) before creating the SL proxy swapchain.
    void* devicePtr = presenter->bridge().d3d12Device();
    sl::Result upDevRc = callSlGuarded(L"slUpgradeInterface(ID3D12Device)", &impl_->faulted, [&] {
        return impl_->sl.slUpgradeInterface(&devicePtr);
    });
    if (upDevRc != sl::Result::eOk || !devicePtr) {
        std::swprintf(impl_->snapshot.unavailableReason, 255,
                      L"slUpgradeInterface(ID3D12Device) failed: %S",
                      slResultToString(upDevRc));
        cleanupInitFailure(false);
        return false;
    }
    impl_->slProxyDevice.Attach(static_cast<ID3D12Device*>(devicePtr));

    void* factoryPtr = presenter->dxgiFactory();
    sl::Result upFactoryRc = callSlGuarded(L"slUpgradeInterface(IDXGIFactory)", &impl_->faulted, [&] {
        return impl_->sl.slUpgradeInterface(&factoryPtr);
    });
    if (upFactoryRc != sl::Result::eOk || !factoryPtr) {
        std::swprintf(impl_->snapshot.unavailableReason, 255,
                      L"slUpgradeInterface(IDXGIFactory) failed: %S",
                      slResultToString(upFactoryRc));
        cleanupInitFailure(false);
        return false;
    }
    impl_->slProxyFactory.Attach(static_cast<IDXGIFactory4*>(factoryPtr));

    D3D12_COMMAND_QUEUE_DESC qDesc{};
    qDesc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    qDesc.Priority = D3D12_COMMAND_QUEUE_PRIORITY_HIGH;
    HRESULT qHr = impl_->slProxyDevice->CreateCommandQueue(
        &qDesc, IID_PPV_ARGS(&impl_->slProxyQueue));
    if (FAILED(qHr)) {
        qDesc.Priority = D3D12_COMMAND_QUEUE_PRIORITY_NORMAL;
        qHr = impl_->slProxyDevice->CreateCommandQueue(
            &qDesc, IID_PPV_ARGS(&impl_->slProxyQueue));
    }
    if (FAILED(qHr) || !impl_->slProxyQueue) {
        std::swprintf(impl_->snapshot.unavailableReason, 255,
                      L"ID3D12Device(SL proxy)::CreateCommandQueue failed (0x%08X).",
                      static_cast<unsigned>(qHr));
        cleanupInitFailure(false);
        return false;
    }

    // Detach plain swapchain (if present) before installing the SL proxy queue and creating SL's proxy swapchain.
    if (hadPlainSc) {
        IDXGISwapChain4* rawSc = presenter->detachSwapChainForWrap();
        if (rawSc) rawSc->Release();
    }
    presenter->bridge().setOverrideCommandQueue(impl_->slProxyQueue.Get());

    // Do not request FRAME_LATENCY_WAITABLE_OBJECT per SL DLSS-G docs §12.1 (let SL pacer own it).
    UINT cleanFlags = presenter->swapChainFlags() & ~DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;
    const DXGI_SWAP_CHAIN_DESC1 scDesc = sanitizeFlipSwapChainDesc(
        presenter->width(), presenter->height(),
        presenter->format(), presenter->bufferCount(),
        cleanFlags, presenter->isTearingSupported());

    Microsoft::WRL::ComPtr<IDXGISwapChain1> proxySc1;
    const HRESULT hr = impl_->slProxyFactory->CreateSwapChainForHwnd(
        impl_->slProxyQueue.Get(),
        presenter->targetHwnd(),
        &scDesc,
        nullptr,
        nullptr,
        &proxySc1);

    Microsoft::WRL::ComPtr<IDXGISwapChain4> proxySc4;
    const HRESULT qiHr = SUCCEEDED(hr) ? proxySc1.As(&proxySc4) : hr;
    proxySc1.Reset();
    if (FAILED(hr) || FAILED(qiHr) ||
        !presenter->attachWrappedSwapChain(proxySc4.Detach())) {
        std::swprintf(impl_->snapshot.unavailableReason, 255,
                      L"CreateSwapChainForHwnd(Streamline proxy) failed (0x%08X).",
                      static_cast<unsigned>(hr));
        cleanupInitFailure(true);
        return false;
    }

    impl_->slProxyFactory->MakeWindowAssociation(presenter->targetHwnd(), DXGI_MWA_NO_ALT_ENTER);

    // Enable mandatory SL Reflex before any DLSS-G evaluation.
    impl_->lastAppliedReflexMode = 0;
    impl_->lastAppliedFrameLimitUs = 0;
    impl_->reflexFrameLimiterActive.store(false, std::memory_order_relaxed);
    impl_->renderSubmitStartedThisFrame.store(false, std::memory_order_relaxed);
    impl_->renderSubmitActive = false;
    impl_->hasCachedDlssgOpts = false;
    impl_->cachedDlssgOpts = {};
    impl_->setOptionsErrorCount = 0;
    impl_->setConstantsErrorCount = 0;
    impl_->setTagErrorCount = 0;
    impl_->snapshot.hasInputsCompletionFence = false;
    impl_->lastLoggedDebugFlag = false;
    impl_->applyReflexOptions(impl_->lowLatencyBoost
                                  ? sl::ReflexMode::eLowLatencyWithBoost
                                  : sl::ReflexMode::eLowLatency);

    // Re-query DLSS-G state now that proxy swapchain exists.
    sl::DLSSGState st{};
    if (impl_->sl.slDLSSGGetState(impl_->viewport, st, nullptr) == sl::Result::eOk) {
        impl_->snapshot.maxFramesToGenerate = (std::max)(1u, st.numFramesToGenerateMax);
        impl_->snapshot.dynamicMfgSupported = (st.bIsDynamicMFGSupported == sl::Boolean::eTrue);
        impl_->snapshot.vsyncSupported = (st.bIsVsyncSupportAvailable == sl::Boolean::eTrue);
    } else {
        impl_->snapshot.maxFramesToGenerate = 1;
    }

    static std::atomic<bool> s_loggedRenderingGameFramesField{false};
    if (!s_loggedRenderingGameFramesField.exchange(true, std::memory_order_relaxed)) {
        wchar_t capMsg[160]{};
        std::swprintf(capMsg, 160,
                      L"[EDPE][SL] sl::Constants::renderingGameFrames field=%d",
                      hasSlRenderingGameFramesField<sl::Constants>() ? 1 : 0);
        EdpeLog(capMsg);
    }

    presenter->setPresentMarkerHooks(&Impl::onPrePresent, &Impl::onPostPresent, impl_.get(),
                                     &Impl::onSubmitAborted);
    impl_->currentToken = nullptr;
    impl_->currentFrameIdx = 0;
    impl_->hasCurrentFrameIdx = false;
    impl_->pendingNextToken = nullptr;
    impl_->pendingNextFrameIdx = 0;
    impl_->hasPendingNextToken = false;
    impl_->presenter = presenter;
    impl_->swapChainWrapped = true;
    impl_->pclSetMarkerForInput.store(
        impl_->snapshot.pclSupported ? impl_->sl.slPCLSetMarker : nullptr,
        std::memory_order_release);
    impl_->inputSampleGate.arm();
    impl_->lastReflexStatePollTickMs = 0;
    {
        std::lock_guard<std::mutex> tLock(impl_->telemetryMutex);
        impl_->reflexTelemetry = {};
    }
    impl_->initialized = true;
    impl_->forceResetNext = true;
    impl_->lastRenderW = 0;
    impl_->lastRenderH = 0;
    impl_->presetRecreatePending = false;
    g_dlssgRequestedPreset.store(static_cast<uint32_t>(impl_->dlssgPreset), std::memory_order_release);
    impl_->snapshot.requestedPreset = impl_->dlssgPreset;
    impl_->snapshot.ngxPresetHookInstalled = g_dlssgNgxHookInstalled.load(std::memory_order_acquire);
    impl_->snapshot.ngxPresetApplied = g_dlssgNgxPresetApplied.load(std::memory_order_acquire);
    impl_->snapshot.lastHookedUiRecomposition = g_dlssgLastHookedUiRecomp.load(std::memory_order_relaxed);
    impl_->snapshot.lastHookedLiteCandidateBlending = g_dlssgLastHookedLiteBlend.load(std::memory_order_relaxed);
    impl_->snapshot.unavailableReason[0] = L'\0';
    return true;
#else
    (void)presenter;
    return false;
#endif
}

void NvidiaStreamlineFgBackend::shutdown() {
#if defined(EDPE_ENABLE_STREAMLINE) && EDPE_ENABLE_STREAMLINE
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->inputSampleGate.beginTeardown();
    impl_->pclSetMarkerForInput.store(nullptr, std::memory_order_release);
    {
        std::lock_guard<std::mutex> tLock(impl_->telemetryMutex);
        impl_->reflexTelemetry = {};
    }
    if (!impl_->initialized) return;

    if (impl_->presenter) {
        impl_->presenter->setPresentMarkerHooks(nullptr, nullptr, nullptr, nullptr);
        impl_->presenter->waitAllGpuIdle();
    }

    const bool alreadyFaulted = impl_->faulted.load(std::memory_order_acquire);
    if (!alreadyFaulted && impl_->sl.slPCLSetMarker && impl_->snapshot.pclSupported) {
        if (impl_->currentToken) {
            callSlGuarded(L"slPCLSetMarker(shutdown current)", &impl_->faulted, [&] {
                return impl_->sl.slPCLSetMarker(
                    impl_->renderSubmitActive ? sl::PCLMarker::eRenderSubmitEnd
                                              : sl::PCLMarker::eSimulationEnd,
                    *impl_->currentToken);
            });
        }
        if (!impl_->faulted.load(std::memory_order_acquire) &&
            impl_->hasPendingNextToken && impl_->pendingNextToken) {
            const bool hadEarlySubmit =
                impl_->renderSubmitStartedThisFrame.exchange(false, std::memory_order_acq_rel);
            callSlGuarded(L"slPCLSetMarker(shutdown pending)", &impl_->faulted, [&] {
                return impl_->sl.slPCLSetMarker(
                    hadEarlySubmit ? sl::PCLMarker::eRenderSubmitEnd
                                   : sl::PCLMarker::eSimulationEnd,
                    *impl_->pendingNextToken);
            });
        }
    }
    impl_->renderSubmitActive = false;
    impl_->currentToken = nullptr;
    impl_->hasCurrentFrameIdx = false;
    impl_->pendingNextToken = nullptr;
    impl_->hasPendingNextToken = false;

    if (!impl_->faulted.load(std::memory_order_acquire) && impl_->sl.slDLSSGSetOptions) {
        sl::DLSSGOptions offOpts{};
        offOpts.mode = sl::DLSSGMode::eOff;
        callSlGuarded(L"slDLSSGSetOptions(shutdown)", &impl_->faulted, [&] {
            return impl_->sl.slDLSSGSetOptions(impl_->viewport, offOpts);
        });
    }
    if (!impl_->faulted.load(std::memory_order_acquire) &&
        impl_->sl.slReflexSetOptions && impl_->snapshot.reflexSupported) {
        sl::ReflexOptions offReflex{};
        offReflex.mode = sl::ReflexMode::eOff;
        callSlGuarded(L"slReflexSetOptions(shutdown)", &impl_->faulted, [&] {
            return impl_->sl.slReflexSetOptions(offReflex);
        });
    }

    // Strict Streamline ManualHooking teardown (DLSS-G Programming Guide §18.0):
    // 1) Release SL proxy swapchain BEFORE slSetFeatureLoaded(false) so eIDXGISwapChain_Destroyed runs while SL is live.
    // 2) Clear bridge override queue, then release slProxyQueue before slProxyDevice/slProxyFactory.
    // 3) Unload only kFeatureDLSS_G (never slShutdown()/FreeLibrary), then recreate plain swapchain if needed.
    const bool needRestorePlainSwapChain =
        impl_->swapChainWrapped && impl_->presenter && impl_->presenter->isInitialized();
    if (needRestorePlainSwapChain) {
        IDXGISwapChain4* proxySc = impl_->presenter->detachSwapChainForWrap();
        if (proxySc) proxySc->Release();
    }
    if (impl_->presenter && impl_->presenter->isInitialized()) {
        impl_->presenter->bridge().setOverrideCommandQueue(nullptr);
    }

    impl_->slProxyQueue.Reset();
    impl_->slProxyDevice.Reset();
    impl_->slProxyFactory.Reset();
    if (!impl_->faulted.load(std::memory_order_acquire) && impl_->sl.slSetFeatureLoaded) {
        callSlGuarded(L"slSetFeatureLoaded(shutdown)", &impl_->faulted, [&] {
            return impl_->sl.slSetFeatureLoaded(sl::kFeatureDLSS_G, false);
        });
    }
    impl_->sl.resetNonOwning();

    if (needRestorePlainSwapChain && !impl_->presenter->suppressPlainSwapChainRestore()) {
        impl_->presenter->recreatePlainSwapChain();
    }

    impl_->currentToken = nullptr;
    impl_->currentFrameIdx = 0;
    impl_->hasCurrentFrameIdx = false;
    impl_->lastRenderW = 0;
    impl_->lastRenderH = 0;
    impl_->pendingNextToken = nullptr;
    impl_->pendingNextFrameIdx = 0;
    impl_->hasPendingNextToken = false;
    impl_->hasCachedDlssgOpts = false;
    impl_->cachedDlssgOpts = {};
    impl_->setOptionsErrorCount = 0;
    impl_->setConstantsErrorCount = 0;
    impl_->setTagErrorCount = 0;
    impl_->snapshot.hasInputsCompletionFence = false;
    impl_->lastLoggedDebugFlag = false;
    impl_->lastAppliedReflexMode = 0;
    impl_->lastAppliedFrameLimitUs = 0;
    impl_->reflexFrameLimiterActive.store(false, std::memory_order_relaxed);
    impl_->renderSubmitStartedThisFrame.store(false, std::memory_order_relaxed);
    impl_->renderSubmitActive = false;
    impl_->swapChainWrapped = false;
    impl_->presenter = nullptr;
    impl_->initialized = false;
    impl_->activeInLastEvaluate = false;
    impl_->presetRecreatePending = false;
#endif
}

bool NvidiaStreamlineFgBackend::evaluate(ID3D12GraphicsCommandList* cmdList,
                                         const FrameGenerationInputs& inputs,
                                         bool enabled,
                                         uint32_t requestedExtraFrames,
                                         uint32_t* outGeneratedFrames) {
    if (outGeneratedFrames) *outGeneratedFrames = 0;
#if defined(EDPE_ENABLE_STREAMLINE) && EDPE_ENABLE_STREAMLINE
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (!impl_->initialized || !impl_->presenter || !cmdList ||
        impl_->faulted.load(std::memory_order_acquire)) {
        return false;
    }

    const uint32_t frameIdx32 = static_cast<uint32_t>(inputs.frameIndex & 0xFFFFFFFFu);
    const bool hadEarlyRenderSubmit =
        impl_->renderSubmitStartedThisFrame.exchange(false, std::memory_order_acq_rel);
    bool usedPendingToken = false;
    sl::FrameToken* token = nullptr;
    if (impl_->hasPendingNextToken && impl_->pendingNextToken &&
        impl_->pendingNextFrameIdx == frameIdx32) {
        token = impl_->pendingNextToken;
        impl_->inputSampleGate.clearToken();
        impl_->pendingNextToken = nullptr;
        impl_->hasPendingNextToken = false;
        usedPendingToken = true;
    } else {
        if (impl_->hasPendingNextToken && impl_->pendingNextToken &&
            impl_->sl.slPCLSetMarker && impl_->snapshot.pclSupported) {
            callSlGuarded(L"slPCLSetMarker(discard pending)", &impl_->faulted, [&] {
                return impl_->sl.slPCLSetMarker(
                    hadEarlyRenderSubmit ? sl::PCLMarker::eRenderSubmitEnd
                                         : sl::PCLMarker::eSimulationEnd,
                    *impl_->pendingNextToken);
            });
        }
        impl_->hasPendingNextToken = false;
        impl_->pendingNextToken = nullptr;
        if (impl_->faulted.load(std::memory_order_acquire) ||
            callSlGuarded(L"slGetNewFrameToken(evaluate)", &impl_->faulted, [&] {
                return impl_->sl.slGetNewFrameToken(token, &frameIdx32);
            }) != sl::Result::eOk || !token) {
            impl_->activeInLastEvaluate = false;
            impl_->renderSubmitActive = false;
            impl_->currentToken = nullptr;
            impl_->hasCurrentFrameIdx = false;
            return false;
        }
        if (impl_->sl.slReflexSleep && impl_->snapshot.reflexSupported) {
            callSlGuarded(L"slReflexSleep(evaluate)", &impl_->faulted, [&] {
                return impl_->sl.slReflexSleep(*token);
            });
        }
        if (!impl_->faulted.load(std::memory_order_acquire) &&
            impl_->sl.slPCLSetMarker && impl_->snapshot.pclSupported) {
            callSlGuarded(L"slPCLSetMarker(eSimulationStart)", &impl_->faulted, [&] {
                return impl_->sl.slPCLSetMarker(sl::PCLMarker::eSimulationStart, *token);
            });
        }
    }
    if (impl_->faulted.load(std::memory_order_acquire)) {
        return false;
    }
    impl_->currentToken = token;
    impl_->currentFrameIdx = frameIdx32;
    impl_->hasCurrentFrameIdx = true;

    const bool earlyRenderSubmit = hadEarlyRenderSubmit && usedPendingToken;
    if (!earlyRenderSubmit && impl_->sl.slPCLSetMarker && impl_->snapshot.pclSupported) {
        callSlGuarded(L"slPCLSetMarker(renderSubmitStart)", &impl_->faulted, [&] {
            const sl::Result r1 = impl_->sl.slPCLSetMarker(sl::PCLMarker::eSimulationEnd, *token);
            if (r1 != sl::Result::eOk) return r1;
            return impl_->sl.slPCLSetMarker(sl::PCLMarker::eRenderSubmitStart, *token);
        });
    }
    impl_->renderSubmitActive = (impl_->sl.slPCLSetMarker && impl_->snapshot.pclSupported);

    const sl::ReflexMode desiredReflex = impl_->lowLatencyBoost
                                             ? sl::ReflexMode::eLowLatencyWithBoost
                                             : sl::ReflexMode::eLowLatency;
    impl_->applyReflexOptions(desiredReflex);

    const bool effectiveEnable = enabled && !inputs.isPauseOrMenu;

    auto failEvaluate = [&](std::optional<sl::Result> rc) -> bool {
        if (rc.has_value()) {
            impl_->snapshot.lastSlResult = static_cast<int32_t>(*rc);
        }
        if (!impl_->faulted.load(std::memory_order_acquire) &&
            impl_->currentToken && impl_->sl.slPCLSetMarker && impl_->snapshot.pclSupported) {
            callSlGuarded(L"slPCLSetMarker(failEvaluate)", &impl_->faulted, [&] {
                return impl_->sl.slPCLSetMarker(
                    impl_->renderSubmitActive ? sl::PCLMarker::eRenderSubmitEnd
                                              : sl::PCLMarker::eSimulationEnd,
                    *impl_->currentToken);
            });
        }
        impl_->renderSubmitActive = false;
        impl_->activeInLastEvaluate = false;
        impl_->currentToken = nullptr;
        impl_->hasCurrentFrameIdx = false;
        return false;
    };

    if (impl_->faulted.load(std::memory_order_acquire)) {
        return failEvaluate(std::nullopt);
    }

    FgCameraMatrices camMats{};
    if (!computeFgCameraMatrices(inputs.cameraNow, inputs.cameraPrevious, &camMats)) {
        if (!effectiveEnable) {
            CameraProjection idCam{};
            idCam.worldFromView[0] = 1.0f;
            idCam.worldFromView[5] = 1.0f;
            idCam.worldFromView[10] = 1.0f;
            idCam.scaleX = 1.0f;
            idCam.scaleY = (inputs.outputHeight > 0)
                               ? static_cast<float>(inputs.outputWidth) / static_cast<float>(inputs.outputHeight)
                               : 1.0f;
            idCam.depthB = 0.025f;
            computeFgCameraMatrices(idCam, idCam, &camMats);
        } else {
            if (impl_->sl.slDLSSGSetOptions) {
                sl::DLSSGOptions offOpts{};
                offOpts.mode = sl::DLSSGMode::eOff;
                offOpts.flags = sl::DLSSGFlags::eRetainResourcesWhenOff;
                callSlGuarded(L"slDLSSGSetOptions(invalid cam)", &impl_->faulted, [&] {
                    return impl_->sl.slDLSSGSetOptions(impl_->viewport, offOpts);
                });
            }
            impl_->hasCachedDlssgOpts = false;
            return failEvaluate(std::nullopt);
        }
    }

    const bool mvecDilated = shouldMarkSlMotionVectorsDilated(inputs);

    sl::Constants consts{};
    consts.cameraViewToClip = toSlMatrix(camMats.viewToClip);
    consts.clipToCameraView = toSlMatrix(camMats.clipToView);
    consts.clipToPrevClip = toSlMatrix(camMats.clipToPrevClip);
    consts.prevClipToClip = toSlMatrix(camMats.prevClipToClip);
    consts.jitterOffset = sl::float2(inputs.jitterX, inputs.jitterY);
    const float invW = (inputs.renderWidth > 0) ? (1.0f / static_cast<float>(inputs.renderWidth)) : 1.0f;
    const float invH = (inputs.renderHeight > 0) ? (1.0f / static_cast<float>(inputs.renderHeight)) : 1.0f;
    consts.mvecScale = sl::float2(inputs.motionScaleX * invW, inputs.motionScaleY * invH);
    consts.cameraPos = sl::float3(camMats.position.x, camMats.position.y, camMats.position.z);
    consts.cameraUp = sl::float3(camMats.up.x, camMats.up.y, camMats.up.z);
    consts.cameraRight = sl::float3(camMats.right.x, camMats.right.y, camMats.right.z);
    consts.cameraFwd = sl::float3(camMats.forward.x, camMats.forward.y, camMats.forward.z);
    consts.cameraNear = camMats.nearPlane;
    consts.cameraFar = 1.0e6f;
    consts.cameraFOV = camMats.verticalFovRad;
    consts.cameraAspectRatio = camMats.aspectRatio;
    consts.depthInverted = sl::Boolean::eTrue;
    consts.cameraMotionIncluded = sl::Boolean::eTrue;
    consts.motionVectors3D = sl::Boolean::eFalse;
    const bool renderSizeChanged =
        (impl_->lastRenderW != 0 && impl_->lastRenderH != 0) &&
        (impl_->lastRenderW != inputs.renderWidth || impl_->lastRenderH != inputs.renderHeight);
    if (renderSizeChanged) {
        impl_->forceResetNext = true;
    }
    impl_->lastRenderW = inputs.renderWidth;
    impl_->lastRenderH = inputs.renderHeight;
    consts.reset = (inputs.reset || impl_->forceResetNext) ? sl::Boolean::eTrue : sl::Boolean::eFalse;
    consts.orthographicProjection = sl::Boolean::eFalse;
    consts.motionVectorsDilated = mvecDilated ? sl::Boolean::eTrue : sl::Boolean::eFalse;
    consts.motionVectorsJittered = sl::Boolean::eFalse;
    consts.minRelativeLinearDepthObjectSeparation = 40.0f;
    // consts.motionVectorsInvalidValue intentionally left as INVALID_FLOAT (all pixels have valid MVs).
    assignSlRenderingGameFrames(consts, shouldSetSlRenderingGameFrames(inputs.isPauseOrMenu));

    const sl::Result constsRc = callSlGuarded(L"slSetConstants", &impl_->faulted, [&] {
        return impl_->sl.slSetConstants(consts, *token, impl_->viewport);
    });
    if (constsRc != sl::Result::eOk) {
        ++impl_->setConstantsErrorCount;
        if (impl_->setConstantsErrorCount <= 8 || (impl_->setConstantsErrorCount % 120) == 0) {
            wchar_t errMsg[224]{};
            std::swprintf(errMsg, 224,
                          L"[EDPE][SL] slSetConstants failed #%llu rc=%S",
                          static_cast<unsigned long long>(impl_->setConstantsErrorCount),
                          slResultToString(constsRc));
            EdpeLog(errMsg);
        }
        return failEvaluate(constsRc);
    }

    // Tag depth, motion vectors, HUD-less, and premultiplied UI color/alpha.
    // Per SL DLSS-G §5.1, UIAlpha and UIColorAndAlpha are mutually exclusive (we tag only UIColorAndAlpha).
    // Per SL DLSS-G §5.2, clear tags to null when paused/menus/disabled so stale buffers are ignored.
    const sl::Extent renderExtent{0u, 0u, inputs.renderWidth, inputs.renderHeight};
    const sl::Extent outExtent{0u, 0u, inputs.outputWidth, inputs.outputHeight};
    const bool attachDepth = effectiveEnable && (inputs.depth != nullptr);
    const bool attachMvec = effectiveEnable && (inputs.motionVectors != nullptr);
    const bool attachHudless = effectiveEnable && (inputs.hudlessColor != nullptr);
    const bool attachUi = effectiveEnable && (inputs.packedUiColorAndAlpha != nullptr);

    sl::Resource depthRes{sl::ResourceType::eTex2d,
                          attachDepth ? inputs.depth : nullptr,
                          static_cast<uint32_t>(D3D12_RESOURCE_STATE_COMMON)};
    depthRes.width = inputs.renderWidth;
    depthRes.height = inputs.renderHeight;
    depthRes.nativeFormat = DXGI_FORMAT_R32_FLOAT;

    sl::Resource mvecRes{sl::ResourceType::eTex2d,
                         attachMvec ? inputs.motionVectors : nullptr,
                         static_cast<uint32_t>(D3D12_RESOURCE_STATE_COMMON)};
    mvecRes.width = inputs.renderWidth;
    mvecRes.height = inputs.renderHeight;
    mvecRes.nativeFormat = DXGI_FORMAT_R16G16_FLOAT;

    sl::Resource hudlessRes{sl::ResourceType::eTex2d,
                            attachHudless ? inputs.hudlessColor : nullptr,
                            static_cast<uint32_t>(D3D12_RESOURCE_STATE_COMMON)};
    hudlessRes.width = inputs.outputWidth;
    hudlessRes.height = inputs.outputHeight;
    hudlessRes.nativeFormat =
        inputs.hudlessColor ? inputs.hudlessColor->GetDesc().Format : impl_->presenter->format();

    sl::Resource uiRes{sl::ResourceType::eTex2d,
                       attachUi ? inputs.packedUiColorAndAlpha : nullptr,
                       static_cast<uint32_t>(D3D12_RESOURCE_STATE_COMMON)};
    uiRes.width = inputs.outputWidth;
    uiRes.height = inputs.outputHeight;
    uiRes.nativeFormat = DXGI_FORMAT_R8G8B8A8_UNORM;

    const sl::ResourceTag tags[] = {
        sl::ResourceTag{attachDepth ? &depthRes : nullptr,
                        sl::kBufferTypeDepth, sl::ResourceLifecycle::eValidUntilPresent,
                        attachDepth ? &renderExtent : nullptr},
        sl::ResourceTag{attachMvec ? &mvecRes : nullptr,
                        sl::kBufferTypeMotionVectors, sl::ResourceLifecycle::eValidUntilPresent,
                        attachMvec ? &renderExtent : nullptr},
        sl::ResourceTag{attachHudless ? &hudlessRes : nullptr,
                        sl::kBufferTypeHUDLessColor, sl::ResourceLifecycle::eValidUntilPresent,
                        attachHudless ? &outExtent : nullptr},
        sl::ResourceTag{attachUi ? &uiRes : nullptr,
                        sl::kBufferTypeUIColorAndAlpha, sl::ResourceLifecycle::eValidUntilPresent,
                        attachUi ? &outExtent : nullptr},
    };
    const sl::Result tagRc = callSlGuarded(L"slSetTagForFrame", &impl_->faulted, [&] {
        return impl_->sl.slSetTagForFrame(
            *token, impl_->viewport, tags, static_cast<uint32_t>(std::size(tags)), cmdList);
    });
    if (tagRc != sl::Result::eOk) {
        ++impl_->setTagErrorCount;
        if (impl_->setTagErrorCount <= 8 || (impl_->setTagErrorCount % 120) == 0) {
            wchar_t errMsg[224]{};
            std::swprintf(errMsg, 224,
                          L"[EDPE][SL] slSetTagForFrame failed #%llu rc=%S",
                          static_cast<unsigned long long>(impl_->setTagErrorCount),
                          slResultToString(tagRc));
            EdpeLog(errMsg);
        }
        return failEvaluate(tagRc);
    }

    if (effectiveEnable && !g_dlssgNgxHookInstalled.load(std::memory_order_acquire)) {
        NgxDlssgPresetHook::instance().ensureInstalled();
    }

    if (impl_->presetRecreatePending) {
        sl::DLSSGOptions offOpts{};
        offOpts.mode = sl::DLSSGMode::eOff;
        offOpts.flags = sl::DLSSGFlags{};
        offOpts.enableUserInterfaceRecomposition = sl::Boolean::eFalse;
        offOpts.onErrorCallback = &slApiErrorCallback;

        const sl::Result optRc = callSlGuarded(L"slDLSSGSetOptions(preset recreate)", &impl_->faulted, [&] {
            return impl_->sl.slDLSSGSetOptions(impl_->viewport, offOpts);
        });
        impl_->snapshot.lastSlResult = static_cast<int32_t>(optRc);
        {
            wchar_t msg[192]{};
            std::swprintf(msg, 192, L"[EDPE][SL] Releasing DLSS-G feature to apply Preset %ls (rc=%S)",
                          dlssgPresetLetterW(impl_->dlssgPreset), slResultToString(optRc));
            EdpeLog(msg);
        }
        impl_->presetRecreatePending = false;
        impl_->hasCachedDlssgOpts = false;
        impl_->activeInLastEvaluate = false;
        if (optRc != sl::Result::eOk) {
            return failEvaluate(optRc);
        }
        if (outGeneratedFrames) *outGeneratedFrames = 0;
        return true;
    }

    sl::DLSSGOptions opts{};
    if (!effectiveEnable) {
        opts.mode = sl::DLSSGMode::eOff;
    } else if (impl_->dynamicMfg && impl_->snapshot.dynamicMfgSupported) {
        opts.mode = sl::DLSSGMode::eDynamic;
        opts.dynamicTargetFrameRate = impl_->dynamicTargetFps;
    } else {
        opts.mode = sl::DLSSGMode::eOn;
        const uint32_t maxGen = (std::max)(1u, impl_->snapshot.maxFramesToGenerate);
        opts.numFramesToGenerate = (std::min)((std::max)(1u, requestedExtraFrames), maxGen);
    }

    opts.flags = sl::DLSSGFlags::eRetainResourcesWhenOff;
    if (effectiveEnable && inputs.packedUiColorAndAlpha) {
        opts.flags |= sl::DLSSGFlags::eEnableFullscreenMenuDetection;
    }
    if (effectiveEnable && impl_->debugView) {
        opts.flags |= sl::DLSSGFlags::eShowOnlyInterpolatedFrame;
    }
    const bool keepOverlayVisible = impl_->debugView && inputs.overlayMenuVisible;
    opts.enableUserInterfaceRecomposition =
        shouldEnableSlUiRecomposition(impl_->dlssgPreset, effectiveEnable, keepOverlayVisible,
                                      attachHudless, inputs.packedUiColorAndAlpha != nullptr)
            ? sl::Boolean::eTrue
            : sl::Boolean::eFalse;
    opts.onErrorCallback = &slApiErrorCallback;

    const bool sameDlssgOpts =
        impl_->hasCachedDlssgOpts &&
        impl_->cachedDlssgOpts.mode == opts.mode &&
        impl_->cachedDlssgOpts.numFramesToGenerate == opts.numFramesToGenerate &&
        impl_->cachedDlssgOpts.dynamicTargetFrameRate == opts.dynamicTargetFrameRate &&
        impl_->cachedDlssgOpts.flags == opts.flags &&
        impl_->cachedDlssgOpts.enableUserInterfaceRecomposition == opts.enableUserInterfaceRecomposition;

    sl::Result optRc = sl::Result::eOk;
    if (!sameDlssgOpts) {
        optRc = callSlGuarded(L"slDLSSGSetOptions", &impl_->faulted, [&] {
            return impl_->sl.slDLSSGSetOptions(impl_->viewport, opts);
        });
        impl_->snapshot.lastSlResult = static_cast<int32_t>(optRc);
        const bool debugFlag =
            (static_cast<uint32_t>(opts.flags) &
             static_cast<uint32_t>(sl::DLSSGFlags::eShowOnlyInterpolatedFrame)) != 0u;
        const bool debugFlagChanged = (debugFlag != impl_->lastLoggedDebugFlag);
        ++impl_->setOptionsCount;
        if (optRc != sl::Result::eOk) {
            ++impl_->setOptionsErrorCount;
        }
        const bool shouldLogOpt =
            (impl_->setOptionsCount <= 8) ||
            debugFlagChanged ||
            (optRc != sl::Result::eOk &&
             (impl_->setOptionsErrorCount <= 8 || (impl_->setOptionsErrorCount % 120) == 0));
        if (shouldLogOpt) {
            wchar_t optMsg[224]{};
            std::swprintf(optMsg, 224,
                          L"[EDPE][SL] slDLSSGSetOptions #%llu mode=%d gen=%u flags=0x%X preset=%ls uiRecomp=%d rc=%S",
                          static_cast<unsigned long long>(impl_->setOptionsCount),
                          static_cast<int>(opts.mode),
                          opts.numFramesToGenerate,
                          static_cast<unsigned>(opts.flags),
                          dlssgPresetLetterW(impl_->dlssgPreset),
                          opts.enableUserInterfaceRecomposition == sl::Boolean::eTrue ? 1 : 0,
                          slResultToString(optRc));
            EdpeLog(optMsg);
            impl_->lastLoggedDebugFlag = debugFlag;
        }
        if (optRc == sl::Result::eOk) {
            impl_->cachedDlssgOpts = opts;
            impl_->hasCachedDlssgOpts = true;
            impl_->lastLoggedDebugFlag = debugFlag;
            impl_->snapshot.lastPresentedFrames = 0;
        } else {
            impl_->hasCachedDlssgOpts = false;
        }
    }

    if (optRc != sl::Result::eOk) {
        return failEvaluate(optRc);
    }

    impl_->forceResetNext = false;
    impl_->activeInLastEvaluate = effectiveEnable;
    if (outGeneratedFrames) {
        if (!effectiveEnable) {
            *outGeneratedFrames = 0;
        } else if (impl_->debugView) {
            if (impl_->snapshot.lastPresentedFrames > 0) {
                *outGeneratedFrames = impl_->snapshot.lastPresentedFrames;
            } else if (opts.mode == sl::DLSSGMode::eOn) {
                *outGeneratedFrames = opts.numFramesToGenerate;
            } else {
                *outGeneratedFrames = 1;
            }
        } else if (impl_->snapshot.lastPresentedFrames > 1) {
            *outGeneratedFrames = impl_->snapshot.lastPresentedFrames - 1;
        } else if (opts.mode == sl::DLSSGMode::eOn) {
            *outGeneratedFrames = opts.numFramesToGenerate;
        } else {
            *outGeneratedFrames = 1;
        }
    }
    return true;
#else
    (void)cmdList;
    (void)inputs;
    (void)enabled;
    (void)requestedExtraFrames;
    return false;
#endif
}

void NvidiaStreamlineFgBackend::resetHistory() {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->forceResetNext = true;
}

void NvidiaStreamlineFgBackend::setLowLatencyBoost(bool boost) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->lowLatencyBoost = boost;
}

bool NvidiaStreamlineFgBackend::isLowLatencyBoost() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->lowLatencyBoost;
}

void NvidiaStreamlineFgBackend::setDynamicMfgMode(bool enableDynamic, float targetFps) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->dynamicMfg = enableDynamic;
    impl_->dynamicTargetFps = targetFps;
}

bool NvidiaStreamlineFgBackend::isDynamicMfgEnabled() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->dynamicMfg;
}

void NvidiaStreamlineFgBackend::setDlssgPreset(DlssgPreset preset) {
    const DlssgPreset clean = sanitizeDlssgPreset(static_cast<int>(preset));
#if defined(EDPE_ENABLE_STREAMLINE) && EDPE_ENABLE_STREAMLINE
    g_dlssgRequestedPreset.store(static_cast<uint32_t>(clean), std::memory_order_release);
#endif
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (clean != impl_->dlssgPreset) {
        impl_->dlssgPreset = clean;
        impl_->snapshot.requestedPreset = clean;
        if (impl_->initialized) {
            impl_->presetRecreatePending = true;
#if defined(EDPE_ENABLE_STREAMLINE) && EDPE_ENABLE_STREAMLINE
            impl_->hasCachedDlssgOpts = false;
#endif
            impl_->forceResetNext = true;
        }
    }
}

DlssgPreset NvidiaStreamlineFgBackend::dlssgPreset() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->dlssgPreset;
}

void NvidiaStreamlineFgBackend::setDebugView(bool enabled) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->debugView = enabled;
}

bool NvidiaStreamlineFgBackend::isDebugViewEnabled() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->debugView;
}

bool NvidiaStreamlineFgBackend::presentsRealFrame() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return !impl_->debugView;
}

bool NvidiaStreamlineFgBackend::reflexSleepCurrentFrame() {
#if defined(EDPE_ENABLE_STREAMLINE) && EDPE_ENABLE_STREAMLINE
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (!impl_->initialized || !impl_->snapshot.reflexSupported || !impl_->sl.slReflexSleep) {
        return false;
    }
    if (!impl_->currentToken) {
        sl::FrameToken* token = nullptr;
        if (impl_->sl.slGetNewFrameToken(token, nullptr) == sl::Result::eOk) {
            impl_->currentToken = token;
        }
    }
    if (!impl_->currentToken) return false;
    return impl_->sl.slReflexSleep(*impl_->currentToken) == sl::Result::eOk;
#else
    return false;
#endif
}

void NvidiaStreamlineFgBackend::setFrameLimitFps(float fps) {
    const float clamped = (fps > 0.0f) ? fps : 0.0f;
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (impl_->frameLimitFps == clamped) return;
    impl_->frameLimitFps = clamped;
#if defined(EDPE_ENABLE_STREAMLINE) && EDPE_ENABLE_STREAMLINE
    if (impl_->initialized && impl_->snapshot.reflexSupported) {
        const sl::ReflexMode desiredReflex = impl_->lowLatencyBoost
                                                 ? sl::ReflexMode::eLowLatencyWithBoost
                                                 : sl::ReflexMode::eLowLatency;
        impl_->applyReflexOptions(desiredReflex);
    }
#endif
}

bool NvidiaStreamlineFgBackend::isReflexFrameLimiterActive() const {
    return impl_->reflexFrameLimiterActive.load(std::memory_order_relaxed);
}

void NvidiaStreamlineFgBackend::markRenderSubmitStart() {
#if defined(EDPE_ENABLE_STREAMLINE) && EDPE_ENABLE_STREAMLINE
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (!impl_->initialized || impl_->faulted.load(std::memory_order_acquire) ||
        !impl_->snapshot.pclSupported || !impl_->sl.slPCLSetMarker) {
        return;
    }
    if (!impl_->hasPendingNextToken || !impl_->pendingNextToken) {
        return;
    }
    if (!impl_->renderSubmitStartedThisFrame.exchange(true, std::memory_order_acq_rel)) {
        impl_->inputSampleGate.clearToken();
        callSlGuarded(L"slPCLSetMarker(markRenderSubmitStart)", &impl_->faulted, [&] {
            const sl::Result r1 = impl_->sl.slPCLSetMarker(sl::PCLMarker::eSimulationEnd, *impl_->pendingNextToken);
            if (r1 != sl::Result::eOk) return r1;
            return impl_->sl.slPCLSetMarker(sl::PCLMarker::eRenderSubmitStart, *impl_->pendingNextToken);
        });
    }
#endif
}

void NvidiaStreamlineFgBackend::notifyInputSample() {
#if defined(EDPE_ENABLE_STREAMLINE) && EDPE_ENABLE_STREAMLINE
    if (!impl_ || impl_->faulted.load(std::memory_order_acquire)) {
        return;
    }
    PFun_slPCLSetMarker* fn = impl_->pclSetMarkerForInput.load(std::memory_order_acquire);
    if (!fn) {
        return;
    }
    impl_->inputSampleGate.dispatchOncePerFrame([&](void* tok, uint64_t /*fid*/) {
        auto* slTok = static_cast<sl::FrameToken*>(tok);
        if (slTok && !impl_->faulted.load(std::memory_order_acquire)) {
            callSlGuarded(L"slPCLSetMarker(eControllerInputSample)", &impl_->faulted, [&] {
                return fn(sl::PCLMarker::eControllerInputSample, *slTok);
            });
        }
    });
#endif
}

LatencyTelemetry NvidiaStreamlineFgBackend::latencyTelemetry() const {
#if defined(EDPE_ENABLE_STREAMLINE) && EDPE_ENABLE_STREAMLINE
    if (!impl_) return {};
    std::lock_guard<std::mutex> tLock(impl_->telemetryMutex);
    return impl_->reflexTelemetry;
#else
    return {};
#endif
}

void NvidiaStreamlineFgBackend::abandonForProcessExit() {
#if defined(EDPE_ENABLE_STREAMLINE) && EDPE_ENABLE_STREAMLINE
    if (!impl_) return;
    impl_->pclSetMarkerForInput.store(nullptr, std::memory_order_release);
    impl_->inputSampleGate.abandonForProcessExit();
#endif
}

StreamlineStatusSnapshot NvidiaStreamlineFgBackend::statusSnapshot() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    StreamlineStatusSnapshot snap = impl_->snapshot;
    snap.requestedPreset = impl_->dlssgPreset;
#if defined(EDPE_ENABLE_STREAMLINE) && EDPE_ENABLE_STREAMLINE
    snap.ngxPresetHookInstalled = g_dlssgNgxHookInstalled.load(std::memory_order_acquire);
    snap.ngxPresetApplied = g_dlssgNgxPresetApplied.load(std::memory_order_acquire);
    snap.lastHookedUiRecomposition = g_dlssgLastHookedUiRecomp.load(std::memory_order_relaxed);
    snap.lastHookedLiteCandidateBlending = g_dlssgLastHookedLiteBlend.load(std::memory_order_relaxed);
#endif
    return snap;
}

bool NvidiaStreamlineFgBackend::probeCapabilities(ID3D12Device* d3d12Device,
                                                  StreamlineStatusSnapshot* outSnapshot) {
    if (!outSnapshot) return false;
    *outSnapshot = {};
#if defined(EDPE_ENABLE_STREAMLINE) && EDPE_ENABLE_STREAMLINE
    if (!d3d12Device) {
        std::wcsncpy(outSnapshot->unavailableReason, L"Null ID3D12Device.", 255);
        return false;
    }
    return probeCapabilitiesForLuid(d3d12Device->GetAdapterLuid(), outSnapshot);
#else
    (void)d3d12Device;
    std::wcsncpy(outSnapshot->unavailableReason,
                 L"Built without Streamline SDK headers (EDPE_ENABLE_STREAMLINE=0).",
                 255);
    return false;
#endif
}

bool NvidiaStreamlineFgBackend::probeCapabilitiesForLuid(LUID adapterLuid,
                                                         StreamlineStatusSnapshot* outSnapshot) {
    if (!outSnapshot) return false;
    *outSnapshot = {};
#if defined(EDPE_ENABLE_STREAMLINE) && EDPE_ENABLE_STREAMLINE
    if (D3D12ProxyPresenter::isCrossApiPresentBlockedByRenderDoc()) {
        std::wcsncpy(outSnapshot->unavailableReason,
                     L"Blocked: Windows renderdoc.dll in-process.",
                     255);
        return false;
    }
    return SlPersistentCore::instance().probeCapabilitiesForLuid(adapterLuid, *outSnapshot);
#else
    (void)adapterLuid;
    std::wcsncpy(outSnapshot->unavailableReason,
                 L"Built without Streamline SDK headers (EDPE_ENABLE_STREAMLINE=0).",
                 255);
    return false;
#endif
}

const char* NvidiaStreamlineFgBackend::dlssgStatusToString(uint32_t statusMask) {
    if (statusMask == 0) return "eOk";
    if (statusMask & (1u << 1)) return "eFailReflexNotDetectedAtRuntime";
    if (statusMask & (1u << 0)) return "eFailResolutionTooLow";
    if (statusMask & (1u << 2)) return "eFailHDRFormatNotSupported";
    if (statusMask & (1u << 3)) return "eFailCommonConstantsInvalid";
    if (statusMask & (1u << 4)) return "eFailGetCurrentBackBufferIndexNotCalled";
    return "eFailUnknown";
}

} // namespace edpe
