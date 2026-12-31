#include "d3d11_proxy.h"
#include "crash_logger.h"
#include "config.h"
#include "dpi_awareness.h"
#include "discord_rpc.h"
#include "frame_limiter.h"
#include "log.h"
#include "max_frame_latency.h"
#include "mod_compat.h"
#include "renderdoc_support.h"
#include "system_dll.h"
#include "input_hook.h"
#include "station_opt.h"
#include "thread_affinity.h"
#include "update_checker.h"

#include <dxgi1_3.h>
#include <intrin.h>
#include <mutex>
#include <windows.h>

void ObserveDxgiFactory(REFIID iid, void* factory);

namespace {
thread_local int t_dxgiFactoryDepth = 0;

struct ScopedDepth {
    int& depth;
    explicit ScopedDepth(int& d) : depth(d) { ++depth; }
    ~ScopedDepth() { --depth; }
};

template <typename Fn>
Fn resolveDxgiFactoryProc(HMODULE systemDxgi, const char* name, bool bypassHooks) {
    if (bypassHooks) {
        if (void* raw = ResolvePeExportRaw(systemDxgi, name)) {
            return reinterpret_cast<Fn>(raw);
        }
    }
    return reinterpret_cast<Fn>(GetProcAddress(systemDxgi, name));
}

// Lazily resolved strictly after DllMain (inside syncConfigOnce / EdpeCreateDXGIFactory*).
// Preloads and caches system dxgi.dll before loading any chained module, then patches the
// chained module's local IAT LoadLibrary* imports to prevent recursive dxgi.dll deadlocks.
HMODULE resolveBackendDxgi() {
    static const HMODULE s_backendDxgi = []() -> HMODULE {
        // Preload real System32 dxgi.dll before loading a chained DLL. When ReShade is loaded
        // under a non-"dxgi.dll" filename (e.g. reshade.dll / ReShade64.dll), its DllMain skips
        // export-module registration and only installs MinHook hooks on System32\dxgi.dll if
        // System32\dxgi.dll is already loaded; otherwise reshade::hooks::call(CreateDXGIFactory1)
        // returns nullptr and crashes on RIP=0x0.
        HMODULE systemDxgi = LoadSystemDll(L"dxgi.dll");
        const auto& cfg = edpe::Config::instance();
        std::wstring chainPath = cfg.chainDxgiDll;
        bool autoDiscovered = false;
        if (chainPath.empty() && cfg.autoDiscoverProxy) {
            chainPath = edpe::mod_compat::discoverProxyDllInGameDir();
            autoDiscovered = !chainPath.empty();
        }
        if (!chainPath.empty()) {
            bool setReShadeEnv = false;
            if (cfg.reShadeDisableLoadingCheck) {
                SetEnvironmentVariableW(L"RESHADE_DISABLE_LOADING_CHECK", L"1");
                setReShadeEnv = true;
            }
            std::wstring resolvedPath;
            HMODULE mod = LoadChainedOrSystemDll(L"dxgi.dll", chainPath.c_str(), &resolvedPath);
            if (mod && !resolvedPath.empty()) {
                const int guardedSlots = edpe::dxgi_chain_guard::installChainLoadLibraryGuard(mod, systemDxgi);
                const bool isReShade = (GetProcAddress(mod, "ReShadeVersion") != nullptr);
                edpe::mod_compat::recordDxgiChain(true, resolvedPath, setReShadeEnv, autoDiscovered);
                std::wstring msg = L"EDPE: chained dxgi.dll -> " + resolvedPath +
                                   L" (IAT LoadLibrary guard slots=" + std::to_wstring(guardedSlots) + L")";
                if (autoDiscovered) msg += L" (auto-discovered)";
                if (setReShadeEnv) msg += L" [RESHADE_DISABLE_LOADING_CHECK=1]";
                if (isReShade && systemDxgi) msg += L" [via System32 hook]";
                EdpeLog(msg.c_str());
                // ReShade hooks System32\dxgi.dll exports in DllMain via MinHook; dispatching through
                // systemDxgi enters ReShade's hooks when active and fails open cleanly if hooks were skipped.
                return (isReShade && systemDxgi) ? systemDxgi : mod;
            }
            if (mod && systemDxgi && mod == systemDxgi) {
                FreeLibrary(mod);
                mod = nullptr;
            }
            edpe::mod_compat::recordDxgiChain(false, L"", false, false);
            std::wstring warn = L"EDPE: failed to chain dxgi.dll (" + chainPath + L"); falling back to system dxgi.dll";
            EdpeLog(warn.c_str());
            return systemDxgi ? systemDxgi : mod;
        }
        edpe::mod_compat::recordDxgiChain(false, L"", false, false);
        return systemDxgi;
    }();
    return s_backendDxgi;
}
} // namespace

void syncConfigOnce() {
    static std::once_flag s_once;
    std::call_once(s_once, [] {
        auto& cfg = edpe::Config::instance();
        cfg.load();
        {
            const auto dpiRes = edpe::applyEarlyPerMonitorDpiAwareness(
                cfg.displayForcePerMonitorDpi, edpe::isRunningUnderWine());
            wchar_t dpiMsg[160]{};
            if (dpiRes.outcome == edpe::DpiAwarenessOutcome::kFailed) {
                swprintf_s(dpiMsg, L"EDPE: DPI awareness (Per-Monitor) %ls (err=%lu)",
                    edpe::dpiAwarenessOutcomeWideName(dpiRes.outcome),
                    static_cast<unsigned long>(dpiRes.lastError));
            } else {
                swprintf_s(dpiMsg, L"EDPE: DPI awareness (Per-Monitor) %ls",
                    edpe::dpiAwarenessOutcomeWideName(dpiRes.outcome));
            }
            EdpeLog(dpiMsg);
        }
        edpe::FrameLimiter::instance().configure(cfg.gameFpsLimit);
        edpe::MaxFrameLatencyController::instance().setConfiguredLatency(cfg.latencyMaxFrameLatency);
        edpe::RenderDocBridge::instance().refresh();
        // Preload backend/system DLLs before patching IATs so RenderDoc's LoadLibrary hook
        // does not immediately overwrite EDPE's D3D11 IAT entries.
        LoadSystemDll(L"d3d11.dll");
        resolveBackendDxgi();
        if (edpe::isRunningInEliteProcess()) {
            edpe::DiscordRpc::instance().start();
            edpe::UpdateChecker::instance().start();
            edpe::installInputHooks();
            edpe::station_opt::initialize(cfg.optimizedStationsEnabled, cfg.optimizedStationSunShadowsEnabled);
            edpe::ThreadAffinityController::instance().initialize(
                edpe::sanitizeThreadAffinityMode(cfg.engineThreadAffinity),
                edpe::isRunningUnderWine());
        }
        edpe::installD3D11Hooks();
        edpe::mod_compat::scanRuntimeEcosystem(edpe::isRunningUnderWine());
        std::wstring syncedConfigFile;
        if (cfg.syncEliteGraphicsConfig(&syncedConfigFile)) {
            wchar_t msg[256]{};
            const wchar_t* fileLabel = syncedConfigFile.empty() ? L"Custom.fxcfg" : syncedConfigFile.c_str();
            const float targetSsaa = edpe::Config::getTargetSsaaMultiplier(cfg.upscalerBackend, cfg.upscaleMode);
            if (targetSsaa < 1.0f) {
                swprintf_s(msg,
                    L"EDPE: synced Elite graphics config [%ls] (SSAAMultiplier=%.6f, UpscalingQuality=0, AAMode=0)",
                    fileLabel, targetSsaa);
            } else {
                swprintf_s(msg,
                    L"EDPE: synced Elite graphics config [%ls] (preserved SSAAMultiplier, UpscalingQuality=0, AAMode=0)",
                    fileLabel);
            }
            EdpeLog(msg);
        }
    });
}

extern "C" HRESULT WINAPI EdpeCreateDXGIFactory(REFIID iid, void** factory) {
    const bool fromRenderDoc = (t_dxgiFactoryDepth > 0) || IsAddressInRenderDocModule(_ReturnAddress());
    if (t_dxgiFactoryDepth == 0) {
        syncConfigOnce();
        ScopedDepth probeGuard(t_dxgiFactoryDepth);
        EnsureRenderDocFactoryHooked();
    }
    const HMODULE system_dxgi = (t_dxgiFactoryDepth > 0) ? LoadSystemDll(L"dxgi.dll") : resolveBackendDxgi();
    if (!system_dxgi) return HRESULT_FROM_WIN32(GetLastError());

    const auto create_factory = resolveDxgiFactoryProc<decltype(&CreateDXGIFactory)>(
        system_dxgi, "CreateDXGIFactory", fromRenderDoc);
    if (!create_factory) return HRESULT_FROM_WIN32(ERROR_PROC_NOT_FOUND);

    ScopedDepth guard(t_dxgiFactoryDepth);
    const HRESULT result = create_factory(iid, factory);
    if (fromRenderDoc) return result;

    edpe::setLastD3D11HResult(result);
    if (SUCCEEDED(result) && factory && *factory) ObserveDxgiFactory(iid, *factory);
    EdpeLog(SUCCEEDED(result) ? L"EDPE: DXGI factory created"
                              : L"EDPE: DXGI factory creation failed");
    return result;
}

extern "C" HRESULT WINAPI EdpeCreateDXGIFactory1(REFIID iid, void** factory) {
    const bool fromRenderDoc = (t_dxgiFactoryDepth > 0) || IsAddressInRenderDocModule(_ReturnAddress());
    if (t_dxgiFactoryDepth == 0) {
        syncConfigOnce();
        ScopedDepth probeGuard(t_dxgiFactoryDepth);
        EnsureRenderDocFactoryHooked();
    }
    const HMODULE system_dxgi = (t_dxgiFactoryDepth > 0) ? LoadSystemDll(L"dxgi.dll") : resolveBackendDxgi();
    if (!system_dxgi) return HRESULT_FROM_WIN32(GetLastError());

    const auto create_factory = resolveDxgiFactoryProc<decltype(&CreateDXGIFactory1)>(
        system_dxgi, "CreateDXGIFactory1", fromRenderDoc);
    if (!create_factory) return HRESULT_FROM_WIN32(ERROR_PROC_NOT_FOUND);

    ScopedDepth guard(t_dxgiFactoryDepth);
    const HRESULT result = create_factory(iid, factory);
    if (fromRenderDoc) return result;

    edpe::setLastD3D11HResult(result);
    if (SUCCEEDED(result) && factory && *factory) ObserveDxgiFactory(iid, *factory);
    EdpeLog(SUCCEEDED(result) ? L"EDPE: DXGI factory created"
                              : L"EDPE: DXGI factory creation failed");
    return result;
}

extern "C" HRESULT WINAPI EdpeCreateDXGIFactory2(UINT flags, REFIID iid, void** factory) {
    const bool fromRenderDoc = (t_dxgiFactoryDepth > 0) || IsAddressInRenderDocModule(_ReturnAddress());
    if (t_dxgiFactoryDepth == 0) {
        syncConfigOnce();
        ScopedDepth probeGuard(t_dxgiFactoryDepth);
        EnsureRenderDocFactoryHooked();
    }
    const HMODULE system_dxgi = (t_dxgiFactoryDepth > 0) ? LoadSystemDll(L"dxgi.dll") : resolveBackendDxgi();
    if (!system_dxgi) return HRESULT_FROM_WIN32(GetLastError());

    const auto create_factory = resolveDxgiFactoryProc<decltype(&CreateDXGIFactory2)>(
        system_dxgi, "CreateDXGIFactory2", fromRenderDoc);
    if (!create_factory) return HRESULT_FROM_WIN32(ERROR_PROC_NOT_FOUND);

    ScopedDepth guard(t_dxgiFactoryDepth);
    const HRESULT result = create_factory(flags, iid, factory);
    if (fromRenderDoc) return result;

    edpe::setLastD3D11HResult(result);
    if (SUCCEEDED(result) && factory && *factory) ObserveDxgiFactory(iid, *factory);
    EdpeLog(SUCCEEDED(result) ? L"EDPE: DXGI factory created"
                              : L"EDPE: DXGI factory creation failed");
    return result;
}

extern "C" HRESULT WINAPI EdpeDXGIDeclareAdapterRemovalSupport() {
    const HMODULE system_dxgi = LoadSystemDll(L"dxgi.dll");
    if (!system_dxgi) return DXGI_ERROR_UNSUPPORTED;
    using Fn = HRESULT(WINAPI*)();
    const auto fn = reinterpret_cast<Fn>(GetProcAddress(system_dxgi, "DXGIDeclareAdapterRemovalSupport"));
    if (!fn) return DXGI_ERROR_UNSUPPORTED;
    return fn();
}

extern "C" HRESULT WINAPI EdpeDXGIGetDebugInterface1(UINT flags, REFIID riid, void** pDebug) {
    if (pDebug) *pDebug = nullptr;
    const HMODULE system_dxgi = LoadSystemDll(L"dxgi.dll");
    if (!system_dxgi) return E_NOINTERFACE;
    using Fn = HRESULT(WINAPI*)(UINT, REFIID, void**);
    const auto fn = reinterpret_cast<Fn>(GetProcAddress(system_dxgi, "DXGIGetDebugInterface1"));
    if (!fn) return E_NOINTERFACE;
    return fn(flags, riid, pDebug);
}
