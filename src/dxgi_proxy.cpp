#include "d3d11_proxy.h"
#include "crash_logger.h"
#include "config.h"
#include "discord_rpc.h"
#include "frame_limiter.h"
#include "log.h"
#include "max_frame_latency.h"
#include "renderdoc_support.h"
#include "system_dll.h"
#include "input_hook.h"
#include "station_opt.h"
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
        HMODULE sysDxgi = LoadSystemDll(L"dxgi.dll");
        const auto& chainPath = edpe::Config::instance().chainDxgiDll;
        if (!chainPath.empty()) {
            std::wstring resolvedPath;
            HMODULE mod = LoadChainedOrSystemDll(L"dxgi.dll", chainPath.c_str(), &resolvedPath);
            if (mod && !resolvedPath.empty()) {
                const int guardedSlots = edpe::dxgi_chain_guard::installChainLoadLibraryGuard(mod, sysDxgi);
                std::wstring msg = L"EDPE: chained dxgi.dll -> " + resolvedPath +
                                   L" (IAT LoadLibrary guard slots=" + std::to_wstring(guardedSlots) + L")";
                EdpeLog(msg.c_str());
                return mod;
            }
            if (mod && sysDxgi && mod == sysDxgi) {
                FreeLibrary(mod);
                mod = nullptr;
            }
            std::wstring warn = L"EDPE: failed to chain dxgi.dll (" + chainPath + L"); falling back to system dxgi.dll";
            EdpeLog(warn.c_str());
            return sysDxgi ? sysDxgi : mod;
        }
        return sysDxgi;
    }();
    return s_backendDxgi;
}
} // namespace

void syncConfigOnce() {
    static std::once_flag s_once;
    std::call_once(s_once, [] {
        auto& cfg = edpe::Config::instance();
        cfg.load();
        edpe::FrameLimiter::instance().configure(cfg.gameFpsLimit);
        edpe::MaxFrameLatencyController::instance().setConfiguredLatency(cfg.latencyMaxFrameLatency);
        edpe::RenderDocBridge::instance().refresh();
        // Preload backend/system DLLs before patching IATs so RenderDoc's LoadLibrary hook
        // does not immediately overwrite EDPE's D3D11 IAT entries.
        resolveBackendDxgi();
        LoadSystemDll(L"d3d11.dll");
        if (edpe::isRunningInEliteProcess()) {
            edpe::DiscordRpc::instance().start();
            edpe::UpdateChecker::instance().start();
            edpe::installInputHooks();
            edpe::station_opt::initialize(cfg.optimizedStationsEnabled, cfg.optimizedStationSunShadowsEnabled);
        }
        edpe::installD3D11Hooks();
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
    const HMODULE system_dxgi = resolveBackendDxgi();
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
    const HMODULE system_dxgi = resolveBackendDxgi();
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
    const HMODULE system_dxgi = resolveBackendDxgi();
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
