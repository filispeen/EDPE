// Developer-only DRED logging. See debug_dred.h.
#include "debug_dred.h"

#include "log.h"

#include <cstdarg>
#include <cstdio>
#include <cwchar>
#include <filesystem>
#include <mutex>
#include <vector>
#include <wrl/client.h>

namespace {

struct Tracked {
    // Reported lives in a side vector (g_reportedFlags, indexed like g_tracked): Tracked must
    // stay trivially movable — vector<Tracked>::erase shift-assigns elements, and an atomic
    // member deletes the copy assignment (owner #58 round 8 point 3: reported must be readable
    // outside the lock without holding g_mutex across COM).
    ID3D12Device* device12 = nullptr;  // weak: the bridge owns it and unregisters before it releases it
    Microsoft::WRL::ComPtr<ID3D11Device> device11;
};

std::mutex g_mutex;
std::vector<Tracked> g_tracked;
std::vector<bool> g_reportedFlags;  // parallel to g_tracked, guarded by g_mutex

// [Test] Dred ini read, on EVERY call (the ini path resolves exactly once, std::call_once).
// The gated wrappers in debug_dred.h and
// EdpeDebugTick trigger it on first device creation / first tick: a bridge initialized before any
// EdpeDebugTick, and a session without edpe_debug.dll loaded at all, still arm DRED from the ini.
// Ordinary code on the render thread; never inside DllMain (loader lock). hostSetDredEnabled
// (debug_hook.cpp, the developer window's checkbox) writes the ini key and updates the cache
// directly, so a toggle applies immediately without re-reading. The definition lives at global
// scope after the namespace: debug_dred.h declares it there (owner #58 round 8 minor).

// Arming provenance: set once when applySettings succeeds on the system runtime or a device
// factory (DRED settings apply to devices created after this point). Read by the developer
// window so the DRED row can show live state instead of a static restart hint.
bool g_armed = false;

void logf(const wchar_t* fmt, ...) {
    wchar_t buf[512]{};
    va_list args;
    va_start(args, fmt);
    _vsnwprintf_s(buf, _countof(buf), _TRUNCATE, fmt, args);
    va_end(args);
    EdpeLog(buf);
}

void applySettings(ID3D12DeviceRemovedExtendedDataSettings1* settings, const wchar_t* path) {
    // DRED must be configured before the device is created; FORCED_ON is what makes it work
    // without the app opting in. Only reached when [Test] Dred is on (debug_dred.h wrappers).
    settings->SetAutoBreadcrumbsEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
    settings->SetPageFaultEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
    settings->SetBreadcrumbContextEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
    logf(L"EDPE DRED: auto breadcrumbs, page fault and breadcrumb context forced on (%ls)", path);
    std::lock_guard lock(g_mutex);
    g_armed = true;  // settings apply to devices created from here on
}

void enableFactory(ID3D12DeviceFactory* factory) {
    if (!factory) return;
    Microsoft::WRL::ComPtr<ID3D12DeviceRemovedExtendedDataSettings1> settings;
    if (SUCCEEDED(factory->GetConfigurationInterface(CLSID_D3D12DeviceRemovedExtendedData, IID_PPV_ARGS(&settings)))) {
        applySettings(settings.Get(), L"device factory");
    } else {
        EdpeLog(L"EDPE DRED: the device factory does not expose the DRED settings interface");
    }
}

void enableSystem(HMODULE d3d12) {
    using PFN_D3D12GetInterface = HRESULT(WINAPI*)(REFCLSID, REFIID, void**);
    if (!d3d12) return;
    const auto getInterface = reinterpret_cast<PFN_D3D12GetInterface>(GetProcAddress(d3d12, "D3D12GetInterface"));
    Microsoft::WRL::ComPtr<ID3D12DeviceRemovedExtendedDataSettings1> settings;
    if (getInterface && SUCCEEDED(getInterface(CLSID_D3D12DeviceRemovedExtendedData, IID_PPV_ARGS(&settings)))) {
        applySettings(settings.Get(), L"system runtime");
    } else {
        EdpeLog(L"EDPE DRED: the system runtime does not expose the DRED settings interface");
    }
}

void registerDevice(ID3D12Device* device12, ID3D11Device* device11) {
    if (!device12) return;
    Microsoft::WRL::ComPtr<ID3D11Device> stale;  // released at scope end, OUTSIDE the lock
    std::lock_guard lock(g_mutex);
    // Same address re-registered: the bridge recreates a device at an address a freed earlier
    // one occupied (initialize() calls shutdown() first, d3d12_bridge.cpp:72). Drop the stale
    // entry — its weak device12 and its device11 ref would otherwise dangle and poll freed
    // memory (owner review round 8 follow-up).
    for (size_t i = 0; i < g_tracked.size(); ++i) {
        if (g_tracked[i].device12 == device12) {
            stale = std::move(g_tracked[i].device11);
            g_tracked.erase(g_tracked.begin() + i);
            g_reportedFlags.erase(g_reportedFlags.begin() + i);
            break;
        }
    }
    Tracked t;
    t.device12 = device12;
    t.device11 = device11;
    g_tracked.push_back(std::move(t));
    g_reportedFlags.push_back(false);
    logf(L"EDPE DRED: tracking D3D12 device %p (%zu tracked)", static_cast<void*>(device12), g_tracked.size());
}

void unregisterDevice(ID3D12Device* device12) {
    if (!device12) return;
    Microsoft::WRL::ComPtr<ID3D11Device> orphan;  // released at scope end, OUTSIDE the lock
    {
        std::lock_guard lock(g_mutex);
        for (size_t i = 0; i < g_tracked.size(); ++i) {
            if (g_tracked[i].device12 == device12) {
                orphan = std::move(g_tracked[i].device11);  // keep the ref alive until after unlock
                g_tracked.erase(g_tracked.begin() + i);
                g_reportedFlags.erase(g_reportedFlags.begin() + i);  // keep the parallel vector in step
                break;
            }
        }
    }
    // A COM release can take the D3D11 internal lock — never hold g_mutex across COM
    // (owner #58 round 8 point 3).
}

const wchar_t* opName(D3D12_AUTO_BREADCRUMB_OP op) {
    switch (op) {
    case D3D12_AUTO_BREADCRUMB_OP_SETMARKER: return L"SetMarker";
    case D3D12_AUTO_BREADCRUMB_OP_BEGINEVENT: return L"BeginEvent";
    case D3D12_AUTO_BREADCRUMB_OP_ENDEVENT: return L"EndEvent";
    case D3D12_AUTO_BREADCRUMB_OP_DRAWINSTANCED: return L"DrawInstanced";
    case D3D12_AUTO_BREADCRUMB_OP_DRAWINDEXEDINSTANCED: return L"DrawIndexedInstanced";
    case D3D12_AUTO_BREADCRUMB_OP_EXECUTEINDIRECT: return L"ExecuteIndirect";
    case D3D12_AUTO_BREADCRUMB_OP_DISPATCH: return L"Dispatch";
    case D3D12_AUTO_BREADCRUMB_OP_COPYBUFFERREGION: return L"CopyBufferRegion";
    case D3D12_AUTO_BREADCRUMB_OP_COPYTEXTUREREGION: return L"CopyTextureRegion";
    case D3D12_AUTO_BREADCRUMB_OP_COPYRESOURCE: return L"CopyResource";
    case D3D12_AUTO_BREADCRUMB_OP_COPYTILES: return L"CopyTiles";
    case D3D12_AUTO_BREADCRUMB_OP_RESOLVESUBRESOURCE: return L"ResolveSubresource";
    case D3D12_AUTO_BREADCRUMB_OP_CLEARRENDERTARGETVIEW: return L"ClearRenderTargetView";
    case D3D12_AUTO_BREADCRUMB_OP_CLEARUNORDEREDACCESSVIEW: return L"ClearUnorderedAccessView";
    case D3D12_AUTO_BREADCRUMB_OP_CLEARDEPTHSTENCILVIEW: return L"ClearDepthStencilView";
    case D3D12_AUTO_BREADCRUMB_OP_RESOURCEBARRIER: return L"ResourceBarrier";
    case D3D12_AUTO_BREADCRUMB_OP_EXECUTEBUNDLE: return L"ExecuteBundle";
    case D3D12_AUTO_BREADCRUMB_OP_PRESENT: return L"Present";
    case D3D12_AUTO_BREADCRUMB_OP_RESOLVEQUERYDATA: return L"ResolveQueryData";
    case D3D12_AUTO_BREADCRUMB_OP_BEGINSUBMISSION: return L"BeginSubmission";
    case D3D12_AUTO_BREADCRUMB_OP_ENDSUBMISSION: return L"EndSubmission";
    default: return L"(other)";
    }
}

void reportBreadcrumbs(ID3D12DeviceRemovedExtendedData1* dred) {
    D3D12_DRED_AUTO_BREADCRUMBS_OUTPUT1 out{};
    if (FAILED(dred->GetAutoBreadcrumbsOutput1(&out))) {
        EdpeLog(L"EDPE DRED: no auto breadcrumbs output");
        return;
    }
    int nodes = 0;
    for (const D3D12_AUTO_BREADCRUMB_NODE1* n = out.pHeadAutoBreadcrumbNode; n; n = n->pNext) {
        ++nodes;
        const UINT done = n->pLastBreadcrumbValue ? *n->pLastBreadcrumbValue : 0;
        // Only lists that did not finish are interesting; the last completed op and the next ones are the suspects.
        if (done >= n->BreadcrumbCount) continue;
        logf(L"EDPE DRED: unfinished command list '%ls' on queue '%ls': %u of %u ops completed",
             n->pCommandListDebugNameW ? n->pCommandListDebugNameW : L"?",
             n->pCommandQueueDebugNameW ? n->pCommandQueueDebugNameW : L"?", done, n->BreadcrumbCount);
        const UINT first = done > 3 ? done - 3 : 0;
        for (UINT i = first; i < n->BreadcrumbCount && i < done + 4; ++i) {
            logf(L"EDPE DRED:   op %u %ls%ls", i, opName(n->pCommandHistory[i]), i == done ? L"   <== first op not completed" : L"");
        }
    }
    logf(L"EDPE DRED: %d breadcrumb node(s) inspected", nodes);
}

void reportPageFault(ID3D12DeviceRemovedExtendedData1* dred) {
    D3D12_DRED_PAGE_FAULT_OUTPUT1 out{};
    if (FAILED(dred->GetPageFaultAllocationOutput1(&out)) || out.PageFaultVA == 0) {
        EdpeLog(L"EDPE DRED: no GPU page fault recorded");
        return;
    }
    logf(L"EDPE DRED: GPU page fault at VA 0x%llX", static_cast<unsigned long long>(out.PageFaultVA));
    for (const D3D12_DRED_ALLOCATION_NODE1* n = out.pHeadExistingAllocationNode; n; n = n->pNext) {
        logf(L"EDPE DRED:   live allocation '%ls' type %d", n->ObjectNameW ? n->ObjectNameW : L"?", static_cast<int>(n->AllocationType));
    }
    for (const D3D12_DRED_ALLOCATION_NODE1* n = out.pHeadRecentFreedAllocationNode; n; n = n->pNext) {
        logf(L"EDPE DRED:   recently freed '%ls' type %d", n->ObjectNameW ? n->ObjectNameW : L"?", static_cast<int>(n->AllocationType));
    }
}

void report(ID3D12Device* device12, HRESULT reason12, HRESULT reason11) {
    logf(L"EDPE DRED: device removed: D3D12 %p reason 0x%08X, D3D11 reason 0x%08X", static_cast<void*>(device12),
         static_cast<unsigned>(reason12), static_cast<unsigned>(reason11));
    Microsoft::WRL::ComPtr<ID3D12DeviceRemovedExtendedData1> dred;
    if (SUCCEEDED(device12->QueryInterface(IID_PPV_ARGS(&dred)))) {
        reportBreadcrumbs(dred.Get());
        reportPageFault(dred.Get());
    } else {
        EdpeLog(L"EDPE DRED: ID3D12DeviceRemovedExtendedData1 is not available on this device");
    }
    EdpeLogFlush();  // the game aborts soon after a removal; keep what was just written
}

struct Registrar {
    Registrar() {
        g_edpeDredFns.enableFactory = enableFactory;
        g_edpeDredFns.enableSystem = enableSystem;
        g_edpeDredFns.registerDevice = registerDevice;
        g_edpeDredFns.unregisterDevice = unregisterDevice;
        g_edpeDredFns.refresh = EdpeDebugDredRefresh;  // defined at global scope below
    }
} g_registrar;

} // namespace

// Global scope: debug_dred.h declares this at global scope, so it must NOT be defined in the
// anonymous namespace above — that would be a different symbol (owner #58 round 8 minor). The
// Registrar keeps the fn-ptr; anon-namespace names stay visible to the end of this TU.
void EdpeDebugDredRefresh() {
    // ini path resolved once (call_once): the module directory never changes for a loaded DLL.
    static std::filesystem::path s_ini;
    static std::once_flag s_pathOnce;
    std::call_once(s_pathOnce, [] {
        // edpe.ini beside dxgi.dll — the same file hostSetDredEnabled() writes (debug_hook.cpp).
        // GetModuleFileNameW(nullptr, ...) would read beside the game .exe and diverge whenever
        // dxgi.dll lives elsewhere (owner #58 round 8 point 3). hostDirectory() is file-static in
        // debug_hook.cpp and stays there: this resolves the identical recipe on a function in
        // THIS TU, and debug_dred.cpp links into EDPE_DXGI with debug_hook.cpp (CMakeLists.txt),
        // so both land on dxgi.dll's directory — one path, two resolvers (owner round 9 point 2).
        HMODULE self = nullptr;
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCWSTR>(&EdpeDebugDredRefresh), &self);
        wchar_t path[MAX_PATH]{};
        GetModuleFileNameW(self, path, MAX_PATH);
        std::filesystem::path dir(path);
        if (!dir.empty()) dir.remove_filename();
        s_ini = dir / L"edpe.ini";
    });
    // The flag itself is read on EVERY call, not once: hostSetDredEnabled() (the checkbox) writes
    // the ini key AND updates the cache directly, so a second toggle must not be undone by a
    // stale once-cached read racing the write (owner review round 8 follow-up). The cache stays
    // authoritative between calls — this refresh only re-reads the file the checkbox just wrote.
    const bool on = GetPrivateProfileIntW(L"Test", L"Dred", 0, s_ini.c_str()) != 0;
    g_edpeDredEnabled.store(on, std::memory_order_relaxed);
}

void EdpeDredPoll() {
    // Gated here as well as at the bridge call sites: EdpeDebugTick calls this every frame and
    // must make no DRED calls (no GetDeviceRemovedReason on any device) when [Test] Dred is off.
    if (!EdpeDebugDredEnabled()) return;
    // Re-read [Test] Dred at most once a second while armed (owner #58 round 9 point 3): the
    // only throttled refresh on the DEV=0 / no-edpe_debug.dll path — EdpeDebugTick's own
    // refresh() at its top covers every frame there too. EdpeDebugTick calls refresh() before
    // this, so the first armed frame is never skipped. GetTickCount64: no init, monotonic.
    static ULONGLONG s_lastRefresh = 0;  // render-thread only (EdpeDredPoll runs on the render thread): plain static, no atomics
    const ULONGLONG now = GetTickCount64();
    if (now - s_lastRefresh >= 1000) {
        // Stamp AFTER the refresh (owner #58 round 9): stamping first lets a refresh whose file
        // read started before hostSetDredEnabled's ini write (debug_hook.cpp) store the stale
        // value after the checkbox's cache store, so the poll reads off and re-arm waits a full
        // second. Stamping last costs at most one extra read-only refresh per window.
        EdpeDebugDredRefresh();
        s_lastRefresh = now;
        if (!EdpeDebugDredEnabled()) return;  // the re-read turned it off: no DRED calls this frame
    }
    // Snapshot raw pointers + reported flags under the lock, then run every COM query and the
    // report OUTSIDE it: GetDeviceRemovedReason, QueryInterface and EdpeLogFlush must not run
    // under g_mutex (owner #58 round 8 point 3). Raw pointers are safe only while the bridge
    // unregisters before it releases — the Tracked::device12 contract, unchanged.
    struct Snap {
        ID3D12Device* device12;
        ID3D11Device* device11;
    };
    std::vector<Snap> snap;
    {
        std::lock_guard lock(g_mutex);
        for (size_t i = 0; i < g_tracked.size(); ++i) {
            const Tracked& t = g_tracked[i];
            if (g_reportedFlags[i] || !t.device12) continue;
            snap.push_back({t.device12, t.device11.Get()});
        }
    }
    for (auto& s : snap) {
        const HRESULT r12 = s.device12->GetDeviceRemovedReason();
        const HRESULT r11 = s.device11 ? s.device11->GetDeviceRemovedReason() : S_OK;
        if (!FAILED(r12) && !FAILED(r11)) continue;
        // Claim the report under a short second lock so two concurrent polls cannot log the
        // same removal twice; first setter wins (owner round 8 point 3).
        bool claim = false;
        {
            std::lock_guard lock(g_mutex);
            for (size_t i = 0; i < g_tracked.size(); ++i) {
                if (g_tracked[i].device12 == s.device12) {
                    if (!g_reportedFlags[i]) {
                        g_reportedFlags[i] = true;
                        claim = true;
                    }
                    break;
                }
            }
        }
        if (claim) report(s.device12, r12, r11);
    }
}

bool EdpeDredArmed() {
    std::lock_guard lock(g_mutex);
    return g_armed;
}

size_t EdpeDredTrackedCount() {
    std::lock_guard lock(g_mutex);
    return g_tracked.size();
}
