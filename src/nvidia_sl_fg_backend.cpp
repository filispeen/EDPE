#include "nvidia_sl_fg_backend.h"

#include "log.h"
#include "renderdoc_support.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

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
#include <mutex>
#include <optional>
#include <string>

namespace edpe {

namespace {

// EDPE-owned Project ID (also used for NGX DLSS SR; never reused from EDVR).
constexpr const char* kEdpeProjectId = "48d353f3-d07b-4048-876b-09f8622f5a27";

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

sl::float4x4 toSlMatrixTransposed(const float (&m)[16]) {
    sl::float4x4 out{};
    out.setRow(0, {m[0], m[4], m[8],  m[12]});
    out.setRow(1, {m[1], m[5], m[9],  m[13]});
    out.setRow(2, {m[2], m[6], m[10], m[14]});
    out.setRow(3, {m[3], m[7], m[11], m[15]});
    return out;
}

sl::float4x4 makeIdentitySlMatrix() {
    sl::float4x4 out{};
    out.setRow(0, {1.0f, 0.0f, 0.0f, 0.0f});
    out.setRow(1, {0.0f, 1.0f, 0.0f, 0.0f});
    out.setRow(2, {0.0f, 0.0f, 1.0f, 0.0f});
    out.setRow(3, {0.0f, 0.0f, 0.0f, 1.0f});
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

    bool ensureInitialized(StreamlineStatusSnapshot& outSnap, SlApiTable& outApi) {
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

            const sl::Result res = sl.slInit(pref, sl::kSDKVersion);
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

    bool ensureDeviceBound(ID3D12Device* d3d12Device, StreamlineStatusSnapshot& outSnap) {
        std::lock_guard<std::mutex> lock(mutex);
        if (!slInitialized || !sl.slSetD3DDevice || !d3d12Device) {
            return false;
        }
        if (boundDevice == d3d12Device) {
            outSnap.lastSlResult = static_cast<int32_t>(sl::Result::eOk);
            return true;
        }
        const sl::Result res = sl.slSetD3DDevice(d3d12Device);
        lastSlResult = static_cast<int32_t>(res);
        outSnap.lastSlResult = lastSlResult;
        if (res != sl::Result::eOk) {
            std::swprintf(outSnap.unavailableReason, 255,
                          L"slSetD3DDevice failed: %S", slResultToString(res));
            return false;
        }
        boundDevice = d3d12Device;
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
    bool debugView = false;
    bool forceResetNext = true;
    bool activeInLastEvaluate = false;
    bool renderSubmitActive = false;
    bool probeAttempted = false;
    uint32_t lastAppliedReflexMode = 0;
    float frameLimitFps = 0.0f;
    uint32_t lastAppliedFrameLimitUs = 0;
    std::atomic<bool> reflexFrameLimiterActive{false};
    std::atomic<bool> renderSubmitStartedThisFrame{false};

    DlssgDiagOptions diagOpts_{};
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
    bool hasCachedDlssgOpts = false;
    sl::DLSSGOptions cachedDlssgOpts{};
    uint64_t setOptionsCount = 0;
    uint64_t setOptionsErrorCount = 0;
    uint64_t setConstantsErrorCount = 0;
    uint64_t setTagErrorCount = 0;
    bool lastLoggedDebugFlag = false;
    bool hasEvalDiagSample = false;
    float lastEvalCameraNear = 0.0f;
    bool lastEvalDilated = false;
    bool hasLoggedDiagState = false;
    DlssgDiagOptions lastLoggedDiagOpts{};
    float lastLoggedCameraNear = 0.0f;
    bool lastLoggedDilated = false;
    bool lastLoggedHasFence = false;
    uint32_t lastLoggedStatusMask = 0;
    Microsoft::WRL::ComPtr<ID3D12Device> slProxyDevice;
    Microsoft::WRL::ComPtr<IDXGIFactory4> slProxyFactory;
    Microsoft::WRL::ComPtr<ID3D12CommandQueue> slProxyQueue;
    bool swapChainWrapped = false;

    void logDiagStateIfChanged(float cameraNear,
                               bool dilated,
                               uint32_t statusMask,
                               bool hasFence,
                               uint32_t presentedFrames) {
        if (hasLoggedDiagState &&
            diagOpts_ == lastLoggedDiagOpts &&
            std::fabs(cameraNear - lastLoggedCameraNear) <= 1e-4f &&
            dilated == lastLoggedDilated &&
            hasFence == lastLoggedHasFence &&
            statusMask == lastLoggedStatusMask) {
            return;
        }
        hasLoggedDiagState = true;
        lastLoggedDiagOpts = diagOpts_;
        lastLoggedCameraNear = cameraNear;
        lastLoggedDilated = dilated;
        lastLoggedHasFence = hasFence;
        lastLoggedStatusMask = statusMask;

        wchar_t diagBuf[448]{};
        std::swprintf(
            diagBuf, 448,
            L"[EDPE][SL] DLSS-G diag: depthSep=%.4g camMat=%S proj=%S mvScale=%S camMot=%d lifecycle=%S depth=%d hudless=%d immFence=%d barriers=%d mvJit=%d camNear=%.4f camFar=%.3g dilated=%d fence=%d status=%S presented=%u",
            resolveDlssgDepthSeparation(diagOpts_.depthSeparationPreset),
            dlssgCameraMatrixModeToString(diagOpts_.cameraMatrixMode),
            dlssgProjMatrixModeToString(diagOpts_.projMatrixMode),
            dlssgMvecScaleModeToString(diagOpts_.mvecScaleMode),
            diagOpts_.cameraMotionIncluded ? 1 : 0,
            dlssgTagLifecycleToString(diagOpts_.tagLifecycle),
            diagOpts_.tagDepth ? 1 : 0,
            diagOpts_.tagHudless ? 1 : 0,
            diagOpts_.immediateFenceWait ? 1 : 0,
            diagOpts_.explicitD3D12Barriers ? 1 : 0,
            diagOpts_.motionVectorsJittered ? 1 : 0,
            cameraNear,
            resolveDlssgCameraFar(diagOpts_.useInfiniteCameraFar),
            dilated ? 1 : 0,
            hasFence ? 1 : 0,
            NvidiaStreamlineFgBackend::dlssgStatusToString(statusMask),
            presentedFrames);
        EdpeLog(diagBuf);
    }

    static void onPrePresent(void* userCtx) {
        auto* self = static_cast<Impl*>(userCtx);
        if (!self) return;
        std::lock_guard<std::mutex> lock(self->mutex);
        if (!self->initialized || !self->currentToken) return;
        if (self->sl.slPCLSetMarker && self->snapshot.pclSupported) {
            if (self->renderSubmitActive) {
                self->sl.slPCLSetMarker(sl::PCLMarker::eRenderSubmitEnd, *self->currentToken);
                self->renderSubmitActive = false;
            }
            self->sl.slPCLSetMarker(sl::PCLMarker::ePresentStart, *self->currentToken);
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
            self->hasPendingNextToken = false;
            self->pendingNextToken = nullptr;
        }
    }

    static void onPostPresent(void* userCtx) {
        auto* self = static_cast<Impl*>(userCtx);
        if (!self) return;
        std::lock_guard<std::mutex> lock(self->mutex);
        if (!self->initialized) return;
        if (self->currentToken && self->sl.slPCLSetMarker && self->snapshot.pclSupported) {
            self->sl.slPCLSetMarker(sl::PCLMarker::ePresentEnd, *self->currentToken);
        }
        if (self->sl.slDLSSGGetState && self->snapshot.dlssgSupported) {
            sl::DLSSGState state{};
            if (self->sl.slDLSSGGetState(self->viewport, state, nullptr) == sl::Result::eOk) {
                self->snapshot.lastPresentedFrames = state.numFramesActuallyPresented;
                self->snapshot.dlssgStatusFlags = static_cast<uint32_t>(state.status);
                self->snapshot.maxFramesToGenerate =
                    (std::max)(1u, state.numFramesToGenerateMax);
                self->snapshot.dynamicMfgSupported =
                    (state.bIsDynamicMFGSupported == sl::Boolean::eTrue);
                self->snapshot.vsyncSupported =
                    (state.bIsVsyncSupportAvailable == sl::Boolean::eTrue);

                const bool hasFence = (state.inputsProcessingCompletionFence != nullptr);
                self->snapshot.hasInputsCompletionFence = hasFence;

                if (state.inputsProcessingCompletionFence &&
                    state.lastPresentInputsProcessingCompletionFenceValue > 0 &&
                    self->presenter) {
                    if (self->diagOpts_.immediateFenceWait) {
                        if (auto* q = self->presenter->bridge().commandQueue()) {
                            q->Wait(static_cast<ID3D12Fence*>(state.inputsProcessingCompletionFence),
                                    state.lastPresentInputsProcessingCompletionFenceValue);
                        }
                    } else {
                        self->presenter->recordCurrentSlotExternalFence(
                            static_cast<ID3D12Fence*>(state.inputsProcessingCompletionFence),
                            state.lastPresentInputsProcessingCompletionFenceValue);
                    }
                }

                const uint32_t statusMask = static_cast<uint32_t>(state.status);
                if (state.status != sl::DLSSGStatus::eOk && self->activeInLastEvaluate) {
                    bool suppressFailOpen = false;
                    if ((statusMask & (1u << 3)) != 0u && self->diagOpts_.useInfiniteCameraFar) {
                        EdpeLog(L"[EDPE][Streamline] DLSS-G reported eFailCommonConstantsInvalid with CameraFar=FLT_MAX; auto-reverting to 1e6.");
                        self->diagOpts_.useInfiniteCameraFar = false;
                        self->snapshot.cameraFarAutoReverted = true;
                        self->forceResetNext = true;
                        suppressFailOpen = (statusMask == (1u << 3));
                    }
                    if (!suppressFailOpen) {
                        wchar_t logBuf[256]{};
                        std::swprintf(logBuf, 255,
                                      L"[EDPE][Streamline] DLSS-G status error (%S); failing open to Off.",
                                      NvidiaStreamlineFgBackend::dlssgStatusToString(statusMask));
                        EdpeLog(logBuf);
                        if (self->sl.slDLSSGSetOptions) {
                            sl::DLSSGOptions offOpts{};
                            offOpts.mode = sl::DLSSGMode::eOff;
                            offOpts.flags = sl::DLSSGFlags::eRetainResourcesWhenOff;
                            self->sl.slDLSSGSetOptions(self->viewport, offOpts);
                        }
                        self->hasCachedDlssgOpts = false;
                        self->activeInLastEvaluate = false;
                    }
                }

                if (self->hasEvalDiagSample) {
                    self->logDiagStateIfChanged(
                        self->lastEvalCameraNear,
                        self->lastEvalDilated,
                        statusMask,
                        hasFence,
                        state.numFramesActuallyPresented);
                }
            }
        }
        self->renderSubmitStartedThisFrame.store(false, std::memory_order_relaxed);
        if (self->hasCurrentFrameIdx && self->sl.slGetNewFrameToken) {
            const uint32_t nextIdx = self->currentFrameIdx + 1u;
            sl::FrameToken* nextTok = nullptr;
            if (self->sl.slGetNewFrameToken(nextTok, &nextIdx) == sl::Result::eOk && nextTok) {
                if (self->sl.slReflexSleep && self->snapshot.reflexSupported) {
                    self->sl.slReflexSleep(*nextTok);
                }
                if (self->sl.slPCLSetMarker && self->snapshot.pclSupported) {
                    self->sl.slPCLSetMarker(sl::PCLMarker::eSimulationStart, *nextTok);
                }
                self->pendingNextToken = nextTok;
                self->pendingNextFrameIdx = nextIdx;
                self->hasPendingNextToken = true;
            }
        }
        self->currentToken = nullptr;
    }

    bool initAndProbe(ID3D12Device* d3d12Device) {
        if (!d3d12Device) {
            std::wcsncpy(snapshot.unavailableReason, L"Null ID3D12Device.", 255);
            return false;
        }
        if (D3D12ProxyPresenter::isCrossApiPresentBlockedByRenderDoc()) {
            std::wcsncpy(snapshot.unavailableReason,
                         L"Blocked: Windows renderdoc.dll in-process.",
                         255);
            return false;
        }

        if (!SlPersistentCore::instance().ensureInitialized(snapshot, sl)) {
            return false;
        }

        if (!SlPersistentCore::instance().ensureDeviceBound(d3d12Device, snapshot)) {
            sl.resetNonOwning();
            return false;
        }

        if (sl.slIsFeatureLoaded && sl.slSetFeatureLoaded) {
            bool isLoaded = false;
            if (sl.slIsFeatureLoaded(sl::kFeatureDLSS_G, isLoaded) == sl::Result::eOk && !isLoaded) {
                (void)sl.slSetFeatureLoaded(sl::kFeatureDLSS_G, true);
            }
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
        const sl::Result r = sl.slReflexSetOptions(ro);
        if (r == sl::Result::eOk) {
            lastAppliedReflexMode = static_cast<uint32_t>(mode);
            lastAppliedFrameLimitUs = desiredLimitUs;
            reflexFrameLimiterActive.store(
                mode != sl::ReflexMode::eOff && desiredLimitUs > 0u,
                std::memory_order_relaxed);
            if (sl.slPCLSetOptions && snapshot.pclSupported) {
                sl::PCLOptions po{};
                po.virtualKey = sl::PCLHotKey::eUsePingMessage;
                sl.slPCLSetOptions(po);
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
    return impl_->snapshot.unavailableReason;
}

uint32_t NvidiaStreamlineFgBackend::maxFramesToGenerate() const {
    return impl_->snapshot.maxFramesToGenerate;
}

bool NvidiaStreamlineFgBackend::isDynamicMfgSupported() const {
    return impl_->snapshot.dynamicMfgSupported;
}

bool NvidiaStreamlineFgBackend::initialize(D3D12ProxyPresenter* presenter) {
#if defined(EDPE_ENABLE_STREAMLINE) && EDPE_ENABLE_STREAMLINE
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (impl_->initialized) return true;
    if (!presenter || !presenter->isInitialized() || !presenter->bridge().d3d12Device() ||
        !presenter->dxgiFactory() || !presenter->bridge().commandQueue() ||
        !presenter->targetHwnd()) {
        std::wcsncpy(impl_->snapshot.unavailableReason,
                     L"Presenter not initialized for Streamline DLSS-G.",
                     255);
        return false;
    }

    impl_->probeAttempted = true;
    if (!impl_->initAndProbe(presenter->bridge().d3d12Device())) {
        return false;
    }

    auto cleanupInitFailure = [&](bool restorePlainSwapChain) {
        if (restorePlainSwapChain) {
            IDXGISwapChain4* partialSc = presenter->detachSwapChainForWrap();
            if (partialSc) partialSc->Release();
        }
        presenter->bridge().setOverrideCommandQueue(nullptr);
        impl_->slProxyQueue.Reset();
        impl_->slProxyDevice.Reset();
        impl_->slProxyFactory.Reset();
        if (impl_->sl.slSetFeatureLoaded) {
            (void)impl_->sl.slSetFeatureLoaded(sl::kFeatureDLSS_G, false);
        }
        impl_->sl.resetNonOwning();
        if (restorePlainSwapChain) {
            presenter->recreatePlainSwapChain();
        }
    };

    // ManualHooking requires upgrading ID3D12Device + IDXGIFactory, then creating the
    // wrapped ID3D12CommandQueue via slProxyDevice->CreateCommandQueue (slUpgradeInterface
    // does not accept ID3D12CommandQueue directly) before creating the SL proxy swapchain.
    void* devicePtr = presenter->bridge().d3d12Device();
    sl::Result upDevRc = impl_->sl.slUpgradeInterface(&devicePtr);
    if (upDevRc != sl::Result::eOk || !devicePtr) {
        std::swprintf(impl_->snapshot.unavailableReason, 255,
                      L"slUpgradeInterface(ID3D12Device) failed: %S",
                      slResultToString(upDevRc));
        cleanupInitFailure(false);
        return false;
    }
    impl_->slProxyDevice.Attach(static_cast<ID3D12Device*>(devicePtr));

    void* factoryPtr = presenter->dxgiFactory();
    sl::Result upFactoryRc = impl_->sl.slUpgradeInterface(&factoryPtr);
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

    // Detach plain swapchain before installing the SL proxy queue and creating SL's proxy swapchain.
    IDXGISwapChain4* rawSc = presenter->detachSwapChainForWrap();
    if (rawSc) rawSc->Release();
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
    impl_->hasEvalDiagSample = false;
    impl_->lastEvalCameraNear = 0.0f;
    impl_->lastEvalDilated = false;
    impl_->hasLoggedDiagState = false;
    impl_->snapshot.cameraFarAutoReverted = false;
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
    impl_->initialized = true;
    impl_->forceResetNext = true;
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
    if (!impl_->initialized) return;

    if (impl_->presenter) {
        impl_->presenter->setPresentMarkerHooks(nullptr, nullptr, nullptr, nullptr);
        impl_->presenter->bridge().waitGpuIdle();
    }

    if (impl_->sl.slPCLSetMarker && impl_->snapshot.pclSupported) {
        if (impl_->currentToken) {
            impl_->sl.slPCLSetMarker(
                impl_->renderSubmitActive ? sl::PCLMarker::eRenderSubmitEnd
                                          : sl::PCLMarker::eSimulationEnd,
                *impl_->currentToken);
        }
        if (impl_->hasPendingNextToken && impl_->pendingNextToken) {
            const bool hadEarlySubmit =
                impl_->renderSubmitStartedThisFrame.exchange(false, std::memory_order_acq_rel);
            impl_->sl.slPCLSetMarker(
                hadEarlySubmit ? sl::PCLMarker::eRenderSubmitEnd
                               : sl::PCLMarker::eSimulationEnd,
                *impl_->pendingNextToken);
        }
    }
    impl_->renderSubmitActive = false;
    impl_->currentToken = nullptr;
    impl_->hasCurrentFrameIdx = false;
    impl_->pendingNextToken = nullptr;
    impl_->hasPendingNextToken = false;

    if (impl_->sl.slDLSSGSetOptions) {
        sl::DLSSGOptions offOpts{};
        offOpts.mode = sl::DLSSGMode::eOff;
        impl_->sl.slDLSSGSetOptions(impl_->viewport, offOpts);
    }
    if (impl_->sl.slReflexSetOptions && impl_->snapshot.reflexSupported) {
        sl::ReflexOptions offReflex{};
        offReflex.mode = sl::ReflexMode::eOff;
        impl_->sl.slReflexSetOptions(offReflex);
    }

    // Strict Streamline ManualHooking teardown (DLSS-G Programming Guide §18.0):
    // 1) Release SL proxy swapchain BEFORE slSetFeatureLoaded(false) so eIDXGISwapChain_Destroyed runs while SL is live.
    // 2) Clear bridge override queue, then release slProxyQueue before slProxyDevice/slProxyFactory.
    // 3) Unload only kFeatureDLSS_G (never slShutdown()/FreeLibrary), then recreate plain swapchain.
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
    if (impl_->sl.slSetFeatureLoaded) {
        (void)impl_->sl.slSetFeatureLoaded(sl::kFeatureDLSS_G, false);
    }
    impl_->sl.resetNonOwning();

    if (needRestorePlainSwapChain) {
        impl_->presenter->recreatePlainSwapChain();
    }

    impl_->currentToken = nullptr;
    impl_->currentFrameIdx = 0;
    impl_->hasCurrentFrameIdx = false;
    impl_->pendingNextToken = nullptr;
    impl_->pendingNextFrameIdx = 0;
    impl_->hasPendingNextToken = false;
    impl_->hasCachedDlssgOpts = false;
    impl_->cachedDlssgOpts = {};
    impl_->setOptionsErrorCount = 0;
    impl_->setConstantsErrorCount = 0;
    impl_->setTagErrorCount = 0;
    impl_->hasEvalDiagSample = false;
    impl_->lastEvalCameraNear = 0.0f;
    impl_->lastEvalDilated = false;
    impl_->hasLoggedDiagState = false;
    impl_->snapshot.cameraFarAutoReverted = false;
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
    if (!impl_->initialized || !impl_->presenter || !cmdList) return false;

    const uint32_t frameIdx32 = static_cast<uint32_t>(inputs.frameIndex & 0xFFFFFFFFu);
    const bool hadEarlyRenderSubmit =
        impl_->renderSubmitStartedThisFrame.exchange(false, std::memory_order_acq_rel);
    bool usedPendingToken = false;
    sl::FrameToken* token = nullptr;
    if (impl_->hasPendingNextToken && impl_->pendingNextToken &&
        impl_->pendingNextFrameIdx == frameIdx32) {
        token = impl_->pendingNextToken;
        impl_->pendingNextToken = nullptr;
        impl_->hasPendingNextToken = false;
        usedPendingToken = true;
    } else {
        if (impl_->hasPendingNextToken && impl_->pendingNextToken &&
            impl_->sl.slPCLSetMarker && impl_->snapshot.pclSupported) {
            impl_->sl.slPCLSetMarker(
                hadEarlyRenderSubmit ? sl::PCLMarker::eRenderSubmitEnd
                                     : sl::PCLMarker::eSimulationEnd,
                *impl_->pendingNextToken);
        }
        impl_->hasPendingNextToken = false;
        impl_->pendingNextToken = nullptr;
        if (impl_->sl.slGetNewFrameToken(token, &frameIdx32) != sl::Result::eOk || !token) {
            impl_->activeInLastEvaluate = false;
            impl_->renderSubmitActive = false;
            impl_->currentToken = nullptr;
            impl_->hasCurrentFrameIdx = false;
            return false;
        }
        if (impl_->sl.slReflexSleep && impl_->snapshot.reflexSupported) {
            impl_->sl.slReflexSleep(*token);
        }
        if (impl_->sl.slPCLSetMarker && impl_->snapshot.pclSupported) {
            impl_->sl.slPCLSetMarker(sl::PCLMarker::eSimulationStart, *token);
        }
    }
    impl_->currentToken = token;
    impl_->currentFrameIdx = frameIdx32;
    impl_->hasCurrentFrameIdx = true;

    const bool earlyRenderSubmit = hadEarlyRenderSubmit && usedPendingToken;
    if (!earlyRenderSubmit && impl_->sl.slPCLSetMarker && impl_->snapshot.pclSupported) {
        impl_->sl.slPCLSetMarker(sl::PCLMarker::eSimulationEnd, *token);
        impl_->sl.slPCLSetMarker(sl::PCLMarker::eRenderSubmitStart, *token);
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
        if (impl_->currentToken && impl_->sl.slPCLSetMarker && impl_->snapshot.pclSupported) {
            impl_->sl.slPCLSetMarker(
                impl_->renderSubmitActive ? sl::PCLMarker::eRenderSubmitEnd
                                          : sl::PCLMarker::eSimulationEnd,
                *impl_->currentToken);
        }
        impl_->renderSubmitActive = false;
        impl_->activeInLastEvaluate = false;
        impl_->currentToken = nullptr;
        impl_->hasCurrentFrameIdx = false;
        return false;
    };

    FgCameraMatrices camMats{};
    if (!computeFgCameraMatrices(inputs.cameraNow, inputs.cameraPrevious, &camMats)) {
        if (impl_->sl.slDLSSGSetOptions) {
            sl::DLSSGOptions offOpts{};
            offOpts.mode = sl::DLSSGMode::eOff;
            offOpts.flags = sl::DLSSGFlags::eRetainResourcesWhenOff;
            impl_->sl.slDLSSGSetOptions(impl_->viewport, offOpts);
        }
        impl_->hasCachedDlssgOpts = false;
        return failEvaluate(std::nullopt);
    }

    const bool mvecDilated = shouldMarkSlMotionVectorsDilated(inputs);
    impl_->lastEvalCameraNear = camMats.nearPlane;
    impl_->lastEvalDilated = mvecDilated;
    impl_->hasEvalDiagSample = true;

    sl::Constants consts{};
    if (impl_->diagOpts_.projMatrixMode == DlssgProjMatrixMode::Transposed) {
        consts.cameraViewToClip = toSlMatrixTransposed(camMats.viewToClip);
        consts.clipToCameraView = toSlMatrixTransposed(camMats.clipToView);
    } else {
        consts.cameraViewToClip = toSlMatrix(camMats.viewToClip);
        consts.clipToCameraView = toSlMatrix(camMats.clipToView);
    }
    if (impl_->diagOpts_.cameraMatrixMode == DlssgCameraMatrixMode::IdentityClipToPrev) {
        const sl::float4x4 identity = makeIdentitySlMatrix();
        consts.clipToPrevClip = identity;
        consts.prevClipToClip = identity;
    } else if (shouldTransposeSlReprojMatrices(impl_->diagOpts_)) {
        consts.clipToPrevClip = toSlMatrixTransposed(camMats.clipToPrevClip);
        consts.prevClipToClip = toSlMatrixTransposed(camMats.prevClipToClip);
    } else {
        consts.clipToPrevClip = toSlMatrix(camMats.clipToPrevClip);
        consts.prevClipToClip = toSlMatrix(camMats.prevClipToClip);
    }
    consts.jitterOffset = sl::float2(inputs.jitterX, inputs.jitterY);
    if (isDlssgMvecScaleRaw(impl_->diagOpts_.mvecScaleMode)) {
        consts.mvecScale = sl::float2(inputs.motionScaleX, inputs.motionScaleY);
    } else {
        const float invW = (inputs.renderWidth > 0) ? (1.0f / static_cast<float>(inputs.renderWidth)) : 1.0f;
        const float invH = (inputs.renderHeight > 0) ? (1.0f / static_cast<float>(inputs.renderHeight)) : 1.0f;
        const float mvMulX = resolveDlssgMvecScaleMultiplierX(impl_->diagOpts_.mvecScaleMode);
        const float mvMulY = resolveDlssgMvecScaleMultiplierY(impl_->diagOpts_.mvecScaleMode);
        consts.mvecScale = sl::float2(inputs.motionScaleX * invW * mvMulX, inputs.motionScaleY * invH * mvMulY);
    }
    consts.cameraPos = sl::float3(camMats.position.x, camMats.position.y, camMats.position.z);
    consts.cameraUp = sl::float3(camMats.up.x, camMats.up.y, camMats.up.z);
    consts.cameraRight = sl::float3(camMats.right.x, camMats.right.y, camMats.right.z);
    consts.cameraFwd = sl::float3(camMats.forward.x, camMats.forward.y, camMats.forward.z);
    consts.cameraNear = camMats.nearPlane;
    consts.cameraFar = resolveDlssgCameraFar(impl_->diagOpts_.useInfiniteCameraFar);
    consts.cameraFOV = camMats.verticalFovRad;
    consts.cameraAspectRatio = camMats.aspectRatio;
    consts.depthInverted = sl::Boolean::eTrue;
    consts.cameraMotionIncluded =
        impl_->diagOpts_.cameraMotionIncluded ? sl::Boolean::eTrue : sl::Boolean::eFalse;
    consts.motionVectors3D = sl::Boolean::eFalse;
    consts.reset = (inputs.reset || impl_->forceResetNext) ? sl::Boolean::eTrue : sl::Boolean::eFalse;
    consts.orthographicProjection = sl::Boolean::eFalse;
    consts.motionVectorsDilated = mvecDilated ? sl::Boolean::eTrue : sl::Boolean::eFalse;
    consts.motionVectorsJittered =
        impl_->diagOpts_.motionVectorsJittered ? sl::Boolean::eTrue : sl::Boolean::eFalse;
    consts.minRelativeLinearDepthObjectSeparation =
        resolveDlssgDepthSeparation(impl_->diagOpts_.depthSeparationPreset);
    // consts.motionVectorsInvalidValue intentionally left as INVALID_FLOAT (all pixels have valid MVs).
    assignSlRenderingGameFrames(consts, shouldSetSlRenderingGameFrames(inputs.isPauseOrMenu));

    sl::Result constsRc = impl_->sl.slSetConstants(consts, *token, impl_->viewport);
    if (constsRc != sl::Result::eOk && impl_->diagOpts_.useInfiniteCameraFar) {
        wchar_t revertMsg[224]{};
        std::swprintf(revertMsg, 224,
                      L"[EDPE][SL] slSetConstants failed with CameraFar=FLT_MAX (rc=%S); retrying with 1e6.",
                      slResultToString(constsRc));
        EdpeLog(revertMsg);
        consts.cameraFar = 1.0e6f;
        const sl::Result retryRc = impl_->sl.slSetConstants(consts, *token, impl_->viewport);
        if (retryRc == sl::Result::eOk) {
            impl_->diagOpts_.useInfiniteCameraFar = false;
            impl_->snapshot.cameraFarAutoReverted = true;
            constsRc = retryRc;
        } else {
            wchar_t retryMsg[224]{};
            std::swprintf(retryMsg, 224,
                          L"[EDPE][SL] slSetConstants retry with CameraFar=1e6 also failed (rc=%S).",
                          slResultToString(retryRc));
            EdpeLog(retryMsg);
            constsRc = retryRc;
        }
    }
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
    const bool useExplicitBarriers =
        impl_->diagOpts_.explicitD3D12Barriers && effectiveEnable && (cmdList != nullptr);
    const sl::ResourceLifecycle tagLife =
        (useExplicitBarriers || impl_->diagOpts_.tagLifecycle == DlssgTagLifecycle::OnlyValidNow)
            ? sl::ResourceLifecycle::eOnlyValidNow
            : sl::ResourceLifecycle::eValidUntilPresent;
    const uint32_t taggedResState = static_cast<uint32_t>(
        useExplicitBarriers ? D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE
                            : D3D12_RESOURCE_STATE_COMMON);
    const bool attachDepth = shouldTagSlDepth(effectiveEnable, inputs, impl_->diagOpts_);
    const bool attachMvec = effectiveEnable && (inputs.motionVectors != nullptr);
    const bool attachHudless = shouldTagSlHudless(effectiveEnable, inputs, impl_->diagOpts_);
    const bool attachUi = effectiveEnable && (inputs.packedUiColorAndAlpha != nullptr);

    D3D12_RESOURCE_BARRIER preBarriers[4]{};
    D3D12_RESOURCE_BARRIER postBarriers[4]{};
    UINT barrierCount = 0;
    if (useExplicitBarriers) {
        auto addBarrier = [&](ID3D12Resource* res) {
            if (!res) return;
            for (UINT i = 0; i < barrierCount; ++i) {
                if (preBarriers[i].Transition.pResource == res) return;
            }
            D3D12_RESOURCE_BARRIER& pre = preBarriers[barrierCount];
            pre.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            pre.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
            pre.Transition.pResource = res;
            pre.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            pre.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
            pre.Transition.StateAfter = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;

            D3D12_RESOURCE_BARRIER& post = postBarriers[barrierCount];
            post.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            post.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
            post.Transition.pResource = res;
            post.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            post.Transition.StateBefore = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
            post.Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
            ++barrierCount;
        };
        if (attachDepth) addBarrier(inputs.depth);
        if (attachMvec) addBarrier(inputs.motionVectors);
        if (attachHudless) addBarrier(inputs.hudlessColor);
        if (attachUi) addBarrier(inputs.packedUiColorAndAlpha);
        if (barrierCount > 0) {
            cmdList->ResourceBarrier(barrierCount, preBarriers);
        }
    }

    sl::Resource depthRes{sl::ResourceType::eTex2d,
                          attachDepth ? inputs.depth : nullptr,
                          taggedResState};
    depthRes.width = inputs.renderWidth;
    depthRes.height = inputs.renderHeight;
    depthRes.nativeFormat = DXGI_FORMAT_R32_FLOAT;

    sl::Resource mvecRes{sl::ResourceType::eTex2d,
                         attachMvec ? inputs.motionVectors : nullptr,
                         taggedResState};
    mvecRes.width = inputs.renderWidth;
    mvecRes.height = inputs.renderHeight;
    mvecRes.nativeFormat = DXGI_FORMAT_R16G16_FLOAT;

    sl::Resource hudlessRes{sl::ResourceType::eTex2d,
                            attachHudless ? inputs.hudlessColor : nullptr,
                            taggedResState};
    hudlessRes.width = inputs.outputWidth;
    hudlessRes.height = inputs.outputHeight;
    hudlessRes.nativeFormat =
        inputs.hudlessColor ? inputs.hudlessColor->GetDesc().Format : impl_->presenter->format();

    sl::Resource uiRes{sl::ResourceType::eTex2d,
                       attachUi ? inputs.packedUiColorAndAlpha : nullptr,
                       taggedResState};
    uiRes.width = inputs.outputWidth;
    uiRes.height = inputs.outputHeight;
    uiRes.nativeFormat = DXGI_FORMAT_R8G8B8A8_UNORM;

    const sl::ResourceTag tags[] = {
        sl::ResourceTag{attachDepth ? &depthRes : nullptr,
                        sl::kBufferTypeDepth, tagLife,
                        attachDepth ? &renderExtent : nullptr},
        sl::ResourceTag{attachMvec ? &mvecRes : nullptr,
                        sl::kBufferTypeMotionVectors, tagLife,
                        attachMvec ? &renderExtent : nullptr},
        sl::ResourceTag{attachHudless ? &hudlessRes : nullptr,
                        sl::kBufferTypeHUDLessColor, tagLife,
                        attachHudless ? &outExtent : nullptr},
        sl::ResourceTag{attachUi ? &uiRes : nullptr,
                        sl::kBufferTypeUIColorAndAlpha, tagLife,
                        attachUi ? &outExtent : nullptr},
    };
    const sl::Result tagRc = impl_->sl.slSetTagForFrame(
        *token, impl_->viewport, tags, static_cast<uint32_t>(std::size(tags)), cmdList);
    if (barrierCount > 0) {
        cmdList->ResourceBarrier(barrierCount, postBarriers);
    }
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
        (effectiveEnable && !keepOverlayVisible && attachHudless && inputs.packedUiColorAndAlpha)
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
        optRc = impl_->sl.slDLSSGSetOptions(impl_->viewport, opts);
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
                          L"[EDPE][SL] slDLSSGSetOptions #%llu mode=%d gen=%u flags=0x%X uiRecomp=%d rc=%S",
                          static_cast<unsigned long long>(impl_->setOptionsCount),
                          static_cast<int>(opts.mode),
                          opts.numFramesToGenerate,
                          static_cast<unsigned>(opts.flags),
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

void NvidiaStreamlineFgBackend::setDiagOptions(const DlssgDiagOptions& opts) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    const bool changed = !(opts == impl_->diagOpts_);
    if (changed) {
        impl_->forceResetNext = true;
    }
    if (opts.useInfiniteCameraFar != impl_->diagOpts_.useInfiniteCameraFar ||
        opts == DlssgDiagOptions{}) {
        impl_->snapshot.cameraFarAutoReverted = false;
    }
    impl_->diagOpts_ = opts;
}

DlssgDiagOptions NvidiaStreamlineFgBackend::diagOptions() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->diagOpts_;
}

bool NvidiaStreamlineFgBackend::wasCameraFarAutoReverted() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->snapshot.cameraFarAutoReverted;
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
    if (!impl_->initialized || !impl_->snapshot.pclSupported || !impl_->sl.slPCLSetMarker) {
        return;
    }
    if (!impl_->hasPendingNextToken || !impl_->pendingNextToken) {
        return;
    }
    if (!impl_->renderSubmitStartedThisFrame.exchange(true, std::memory_order_acq_rel)) {
        impl_->sl.slPCLSetMarker(sl::PCLMarker::eSimulationEnd, *impl_->pendingNextToken);
        impl_->sl.slPCLSetMarker(sl::PCLMarker::eRenderSubmitStart, *impl_->pendingNextToken);
    }
#endif
}

StreamlineStatusSnapshot NvidiaStreamlineFgBackend::statusSnapshot() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->snapshot;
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
