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
    ID3D12Device* device12 = nullptr;  // weak: the bridge owns it and unregisters before it releases it
    Microsoft::WRL::ComPtr<ID3D11Device> device11;
    // r10: reported lives here, not in a parallel vector: two vectors erased by separate index
    // searches misalign silently the first time a mutation is not paired. vector::erase only needs
    // MoveAssignable, which this satisfies (the old "trivially movable" note was wrong).
    bool reported = false;  // guarded by g_mutex
};

std::mutex g_mutex;
std::vector<Tracked> g_tracked;

// [Test] Dred ini read on every call (path resolved once, call_once); every caller throttles, so
// it never runs unthrottled on the frame path. Wrappers and EdpeDebugTick trigger it;
// hostSetDredEnabled writes ini + cache directly. Render thread only, never DllMain.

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
    // Same address re-registered after shutdown(): drop the stale entry so its refs cannot poll freed memory.
    for (size_t i = 0; i < g_tracked.size(); ++i) {
        if (g_tracked[i].device12 == device12) {
            stale = std::move(g_tracked[i].device11);
            g_tracked.erase(g_tracked.begin() + i);
            break;
        }
    }
    Tracked t;
    t.device12 = device12;
    t.device11 = device11;
    g_tracked.push_back(std::move(t));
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
                break;
            }
        }
    }
    // A COM release can take the D3D11 internal lock — never hold g_mutex across COM.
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

// Global scope: debug_dred.h declares it here; the anonymous namespace would be a different symbol.
void EdpeDebugDredRefresh() {
    // ini path resolved once (call_once): the module directory never changes for a loaded DLL.
    static std::filesystem::path s_ini;
    static std::once_flag s_pathOnce;
    std::call_once(s_pathOnce, [] {
        // edpe.ini beside dxgi.dll — the same file hostSetDredEnabled writes.
        // GetModuleFileNameW(nullptr) would read beside the game .exe and diverge.
        HMODULE self = nullptr;
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCWSTR>(&EdpeDebugDredRefresh), &self);
        wchar_t path[MAX_PATH]{};
        GetModuleFileNameW(self, path, MAX_PATH);
        std::filesystem::path dir(path);
        if (!dir.empty()) dir.remove_filename();
        s_ini = dir / L"edpe.ini";
    });
    // Flag read on every call: the checkbox writes ini then stores the cache; a once-cached read could undo a second toggle.
    // Every caller throttles (EdpeDebugTick's ~1 s stamp, EdpeDredPoll's own stamp, wrappers at device
    // creation only), so this never runs unthrottled on the frame path.
    const bool on = GetPrivateProfileIntW(L"Test", L"Dred", 0, s_ini.c_str()) != 0;
    g_edpeDredEnabled.store(on, std::memory_order_relaxed);
}

void EdpeDredPoll() {
    // Gated here as well as at the bridge call sites: EdpeDebugTick calls this every frame and
    // must make no DRED calls (no GetDeviceRemovedReason on any device) when [Test] Dred is off.
    if (!EdpeDebugDredEnabled()) return;
    // Throttled re-read: at most once a second, armed or not — the check above means this only
    // runs while enabled, so "once a second while armed" holds in practice; the stamp covers both
    // paths. Relaxed atomic: EdpeDebugDredRefresh can also run from bridge init on another thread
    // (r10 :234), so the stamp is not render-thread-private as the old comment claimed.
    // GetTickCount64: monotonic, no init.
    static std::atomic<ULONGLONG> s_lastRefresh{0};
    const ULONGLONG now = GetTickCount64();
    if (now - s_lastRefresh.load(std::memory_order_relaxed) >= 1000) {
        // Stamp after the refresh: stamping first can store a stale read over the checkbox's fresh cache value; worst case one extra read-only refresh.
        EdpeDebugDredRefresh();
        s_lastRefresh.store(now, std::memory_order_relaxed);
        if (!EdpeDebugDredEnabled()) return;  // the re-read turned it off: no DRED calls this frame
    }
    // r10: snapshot COM refs under the lock; the AddRef'd device12 keeps the pointer valid even if
    // the bridge releases it mid-poll (the old raw-pointer snapshot relied on unregister-before-
    // release ordering and had a use-after-free window). All COM queries run outside the lock;
    // the refs release at scope end, never under g_mutex.
    struct Snap {
        Microsoft::WRL::ComPtr<ID3D12Device> device12;
        Microsoft::WRL::ComPtr<ID3D11Device> device11;
    };
    std::vector<Snap> snap;
    {
        std::lock_guard lock(g_mutex);
        for (size_t i = 0; i < g_tracked.size(); ++i) {
            const Tracked& t = g_tracked[i];
            if (t.reported || !t.device12) continue;
            snap.push_back({Microsoft::WRL::ComPtr<ID3D12Device>(t.device12), t.device11});
        }
    }
    for (auto& s : snap) {
        const HRESULT r12 = s.device12->GetDeviceRemovedReason();
        const HRESULT r11 = s.device11 ? s.device11->GetDeviceRemovedReason() : S_OK;
        if (!FAILED(r12) && !FAILED(r11)) continue;
        // Claim under a short lock: first setter wins, no duplicate removal logs. The device may
        // have unregistered since the snapshot; then it is no longer tracked and nothing to claim.
        bool claim = false;
        {
            std::lock_guard lock(g_mutex);
            for (size_t i = 0; i < g_tracked.size(); ++i) {
                if (g_tracked[i].device12 == s.device12.Get()) {
                    if (!g_tracked[i].reported) {
                        g_tracked[i].reported = true;
                        claim = true;
                    }
                    break;
                }
            }
        }
        if (claim) report(s.device12.Get(), r12, r11);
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
