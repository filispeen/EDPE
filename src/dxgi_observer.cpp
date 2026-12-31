#include "d3d11_proxy.h"
#include "d3d11_flip_model.h"
#include "config.h"
#include "dxgi_vendor_fix.h"
#include "gpu_vendor.h"
#include "crash_logger.h"
#include "log.h"
#include "max_frame_latency.h"
#include "mod_compat.h"
#include "system_dll.h"
#include "ui.h"
#include "context_census.h"
#include "cobra_camera_inject.h"
#include "cobra_render_scale_hook.h"
#include "discord_rpc.h"
#include "drs_controller.h"
#include "fg_integration.h"
#include "frame_limiter.h"
#include "latency_manager.h"
#include "ab_perf_telemetry.h"
#include "perf_overlay.h"
#include "thread_affinity.h"
#include "transient_surface_pool.h"
#include "upscaler_backend.h"
#include "vtable_hook.h"

#include <atomic>
#include <cstddef>
#include <cstring>
#include <cwchar>
#include <d3d11.h>
#include <dxgi1_6.h>
#include <mutex>
#include <new>
#include <windows.h>

namespace {
constexpr size_t kCreateSwapChain = 10;
constexpr size_t kCreateSwapChainForHwnd = 15;
constexpr size_t kPresent = 8;
constexpr size_t kSetFullscreenState = 10;
constexpr size_t kPresent1 = 22;
constexpr size_t kAddRef = 1;
constexpr size_t kRelease = 2;
constexpr size_t kResizeBuffers = 13;
constexpr size_t kResizeBuffers1 = 39;
constexpr size_t kMaxMethods = 41;

struct HookTable {
    void** original;
    void* rtti[2];
    void* methods[kMaxMethods];
    bool isSwapChain = false;
    bool flipUpgraded = false;
    bool nativeFlipModel = false;
    bool tearingEnabled = false;
    bool waitableEnabled = false;
    bool presentTearingBlocked = false;
    bool needsResizeAfterFullscreen = false;
    bool fullscreenResizeFailed = false;
    bool loggedFullscreenSuppressed = false;
    UINT flipBufferCount = 0;
    uint64_t resizeGen = 0;
    edpe::WaitableSwapChainController waitable;
};

std::atomic<unsigned long long> present_count{0};
std::atomic<bool> s_observedFlipUpgraded{false};
std::atomic<bool> s_observedNativeFlipModel{false};
std::atomic<bool> s_observedTearingEnabled{false};
std::atomic<UINT> s_observedFlipBufferCount{0};

// PLAT-01: Wine/Proton-only direct COM vtable hook on IDXGIAdapter3::QueryVideoMemoryInfo (slot 14).
// Never wraps IDXGIAdapter* (preserves EDHM/3Dmigoto compatibility) and is strictly a no-op on native Windows.
constexpr size_t kQueryVideoMemoryInfoSlot = 14;
using QueryVideoMemoryInfoFn = HRESULT(STDMETHODCALLTYPE*)(
    IDXGIAdapter3*, UINT, DXGI_MEMORY_SEGMENT_GROUP, DXGI_QUERY_VIDEO_MEMORY_INFO*);
std::atomic<QueryVideoMemoryInfoFn> s_orig_query_vram_info{nullptr};
std::atomic<bool> s_plat01_hook_attempted{false};
std::atomic<uint64_t> s_plat01_vram_query_count{0};
std::atomic<uint64_t> s_plat01_last_budget_bytes{0};
std::atomic<uint64_t> s_plat01_last_usage_bytes{0};
std::atomic<uint64_t> s_plat01_last_adjusted_budget_bytes{0};

HRESULT STDMETHODCALLTYPE observedQueryVideoMemoryInfo(
    IDXGIAdapter3* adapter, UINT nodeIndex, DXGI_MEMORY_SEGMENT_GROUP segmentGroup,
    DXGI_QUERY_VIDEO_MEMORY_INFO* pVideoMemoryInfo) {
    const auto orig = s_orig_query_vram_info.load(std::memory_order_acquire);
    const HRESULT hr = orig ? orig(adapter, nodeIndex, segmentGroup, pVideoMemoryInfo) : E_FAIL;
    if (edpe::isInsideInternalVramQuery() || FAILED(hr) || !pVideoMemoryInfo ||
        segmentGroup != DXGI_MEMORY_SEGMENT_GROUP_LOCAL) {
        return hr;
    }
    s_plat01_vram_query_count.fetch_add(1u, std::memory_order_relaxed);
    s_plat01_last_budget_bytes.store(pVideoMemoryInfo->Budget, std::memory_order_relaxed);
    s_plat01_last_usage_bytes.store(pVideoMemoryInfo->CurrentUsage, std::memory_order_relaxed);
    const uint32_t headroomMB = edpe::Config::instance().linuxVramHeadroomMB;
    if (headroomMB > 0u) {
        pVideoMemoryInfo->Budget = edpe::applyLinuxVramHeadroomBytes(pVideoMemoryInfo->Budget, headroomMB);
    }
    s_plat01_last_adjusted_budget_bytes.store(pVideoMemoryInfo->Budget, std::memory_order_relaxed);
    return hr;
}

bool hasLocalDxvkConf() {
    wchar_t exePath[MAX_PATH]{};
    const DWORD len = GetModuleFileNameW(nullptr, exePath, MAX_PATH);
    if (!len || len >= MAX_PATH) return false;
    wchar_t* slash = wcsrchr(exePath, L'\\');
    if (!slash) return false;
    const size_t prefix = static_cast<size_t>((slash + 1) - exePath);
    if (prefix + sizeof(L"dxvk.conf") / sizeof(wchar_t) > MAX_PATH) return false;
    wcscpy_s(slash + 1, MAX_PATH - prefix, L"dxvk.conf");
    return GetFileAttributesW(exePath) != INVALID_FILE_ATTRIBUTES;
}

void tryInstallWineVramObserver(ID3D11Device* device) {
    if (!edpe::isRunningUnderWine() || !device) return;
    if (s_plat01_hook_attempted.exchange(true, std::memory_order_acq_rel)) return;
    IDXGIDevice* dxgiDev = nullptr;
    if (FAILED(device->QueryInterface(__uuidof(IDXGIDevice), reinterpret_cast<void**>(&dxgiDev))) || !dxgiDev) return;
    IDXGIAdapter* adapter = nullptr;
    if (SUCCEEDED(dxgiDev->GetAdapter(&adapter)) && adapter) {
        DXGI_ADAPTER_DESC desc{};
        if (SUCCEEDED(adapter->GetDesc(&desc))) {
            const uint64_t vramMB = static_cast<uint64_t>(desc.DedicatedVideoMemory) / (1024ULL * 1024ULL);
            if (vramMB > 0u && vramMB <= 8192u && !hasLocalDxvkConf()) {
                wchar_t warnMsg[320];
                swprintf_s(warnMsg,
                    L"EDPE: [PLAT-01] Wine/Proton <= 8 GB GPU (%llu MB) without local dxvk.conf; "
                    L"set [Linux] VramHeadroomMB in edpe.ini or add dxvk.conf if experiencing VRAM oversubscription.",
                    static_cast<unsigned long long>(vramMB));
                EdpeLog(warnMsg);
            }
        }
        IDXGIAdapter3* adapter3 = nullptr;
        if (SUCCEEDED(adapter->QueryInterface(__uuidof(IDXGIAdapter3), reinterpret_cast<void**>(&adapter3))) && adapter3) {
            void** vtable = *reinterpret_cast<void***>(adapter3);
            if (vtable) {
                auto orig = reinterpret_cast<QueryVideoMemoryInfoFn>(vtable[kQueryVideoMemoryInfoSlot]);
                if (orig && orig != &observedQueryVideoMemoryInfo) {
                    s_orig_query_vram_info.store(orig, std::memory_order_release);
                    DWORD oldProt = 0;
                    if (VirtualProtect(vtable + kQueryVideoMemoryInfoSlot, sizeof(void*), PAGE_READWRITE, &oldProt)) {
                        void* prev = InterlockedCompareExchangePointer(
                            reinterpret_cast<PVOID volatile*>(vtable + kQueryVideoMemoryInfoSlot),
                            reinterpret_cast<void*>(&observedQueryVideoMemoryInfo),
                            reinterpret_cast<void*>(orig));
                        DWORD ignored = 0;
                        VirtualProtect(vtable + kQueryVideoMemoryInfoSlot, sizeof(void*), oldProt, &ignored);
                        if (prev == reinterpret_cast<void*>(orig)) {
                            wchar_t okMsg[192];
                            swprintf_s(okMsg,
                                L"EDPE: [PLAT-01] IDXGIAdapter3::QueryVideoMemoryInfo hook active (VramHeadroomMB=%u)",
                                edpe::Config::instance().linuxVramHeadroomMB);
                            EdpeLog(okMsg);
                        }
                    }
                }
            }
            adapter3->Release();
        }
        adapter->Release();
    }
    dxgiDev->Release();
}
std::atomic<bool> s_observedExclusiveFullscreen{false};
std::atomic<bool> s_resetPacingQpc{true};

struct ScopedFlipMutationGuard {
    int& depth;
    explicit ScopedFlipMutationGuard(int& d) : depth(d) { ++depth; }
    ~ScopedFlipMutationGuard() { --depth; }
};

void updateObservedSwapChainPresentInfo(bool flipUpgraded,
                                        bool tearingEnabled,
                                        UINT bufferCount,
                                        bool nativeFlipModel = false) {
    s_observedFlipUpgraded.store(flipUpgraded, std::memory_order_release);
    s_observedNativeFlipModel.store(nativeFlipModel, std::memory_order_release);
    s_observedTearingEnabled.store(tearingEnabled, std::memory_order_release);
    s_observedFlipBufferCount.store(bufferCount, std::memory_order_release);
}

HookTable* tableOf(void* object) {
    auto* methods = *reinterpret_cast<void***>(object);
    return reinterpret_cast<HookTable*>(reinterpret_cast<char*>(methods) - offsetof(HookTable, methods));
}

template <typename Interface>
bool supportsSamePointer(IUnknown* object) {
    Interface* candidate = nullptr;
    if (FAILED(object->QueryInterface(__uuidof(Interface), reinterpret_cast<void**>(&candidate)))) return false;
    const bool same = candidate == object;
    candidate->Release();
    return same;
}

size_t factoryMethods(IUnknown* factory) {
    if (supportsSamePointer<IDXGIFactory7>(factory)) return 32;
    if (supportsSamePointer<IDXGIFactory6>(factory)) return 30;
    if (supportsSamePointer<IDXGIFactory5>(factory)) return 29;
    if (supportsSamePointer<IDXGIFactory4>(factory)) return 28;
    if (supportsSamePointer<IDXGIFactory3>(factory)) return 26;
    if (supportsSamePointer<IDXGIFactory2>(factory)) return 25;
    return 14;
}

size_t swapChainMethods(IUnknown* swap_chain) {
    if (supportsSamePointer<IDXGISwapChain4>(swap_chain)) return 41;
    if (supportsSamePointer<IDXGISwapChain3>(swap_chain)) return 40;
    if (supportsSamePointer<IDXGISwapChain2>(swap_chain)) return 36;
    if (supportsSamePointer<IDXGISwapChain1>(swap_chain)) return 29;
    return 18;
}

using CreateSwapChainFn = HRESULT(STDMETHODCALLTYPE*)(IDXGIFactory*, IUnknown*, DXGI_SWAP_CHAIN_DESC*, IDXGISwapChain**);
using CreateSwapChainForHwndFn = HRESULT(STDMETHODCALLTYPE*)(IDXGIFactory2*, IUnknown*, HWND,
    const DXGI_SWAP_CHAIN_DESC1*, const DXGI_SWAP_CHAIN_FULLSCREEN_DESC*, IDXGIOutput*, IDXGISwapChain1**);
using PresentFn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT);
using SetFullscreenStateFn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, BOOL, IDXGIOutput*);
using Present1Fn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain1*, UINT, UINT, const DXGI_PRESENT_PARAMETERS*);
using ReleaseFn = ULONG(STDMETHODCALLTYPE*)(IUnknown*);
using ResizeBuffersFn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT, UINT, DXGI_FORMAT, UINT);
using ResizeBuffers1Fn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain3*, UINT, UINT, UINT, DXGI_FORMAT, UINT, const UINT*, IUnknown* const*);

struct ScopedInternalOmBypass {
    bool prev = ContextCensusSetInternalOmBypass(true);
    ~ScopedInternalOmBypass() { ContextCensusSetInternalOmBypass(prev); }
};

struct ScopedFlipOmRestore {
    ID3D11DeviceContext* ctx = nullptr;
    ID3D11RenderTargetView* rtvs[8]{};
    ID3D11DepthStencilView* dsv = nullptr;
    ID3D11UnorderedAccessView* uavs[8]{};
    bool captured = false;

    ~ScopedFlipOmRestore() { releaseAll(); }

    void capture(IDXGISwapChain* swap_chain) {
        releaseAll();
        if (!swap_chain) return;
        ID3D11Device* dev = nullptr;
        if (FAILED(swap_chain->GetDevice(__uuidof(ID3D11Device), reinterpret_cast<void**>(&dev))) || !dev) {
            return;
        }
        dev->GetImmediateContext(&ctx);
        dev->Release();
        if (!ctx) return;
        ctx->OMGetRenderTargetsAndUnorderedAccessViews(8, rtvs, &dsv, 0, 8, uavs);
        captured = true;
    }

    void restoreAndRelease() {
        if (captured && ctx) {
            UINT numRtvs = 0;
            for (UINT i = 0; i < 8; ++i) {
                if (rtvs[i]) numRtvs = i + 1;
            }
            UINT firstUav = 8;
            UINT lastUav = 0;
            for (UINT i = 0; i < 8; ++i) {
                if (uavs[i]) {
                    if (firstUav == 8) firstUav = i;
                    lastUav = i;
                }
            }
            if (firstUav < 8) {
                const UINT numUavs = lastUav - firstUav + 1;
                if (firstUav >= numRtvs && firstUav + numUavs <= 8) {
                    ScopedInternalOmBypass omBypass;
                    ctx->OMSetRenderTargetsAndUnorderedAccessViews(
                        numRtvs, rtvs, dsv, firstUav, numUavs, &uavs[firstUav], nullptr);
                }
            } else if (numRtvs > 0 || dsv != nullptr) {
                ScopedInternalOmBypass omBypass;
                ctx->OMSetRenderTargets(numRtvs, rtvs, dsv);
            }
        }
        releaseAll();
    }

    void releaseAll() {
        for (auto*& rtv : rtvs) {
            if (rtv) { rtv->Release(); rtv = nullptr; }
        }
        if (dsv) { dsv->Release(); dsv = nullptr; }
        for (auto*& uav : uavs) {
            if (uav) { uav->Release(); uav = nullptr; }
        }
        if (ctx) { ctx->Release(); ctx = nullptr; }
        captured = false;
    }
};

bool isSwapChainWindowBorderlessFullMonitor(IDXGISwapChain* swap_chain) {
    if (!swap_chain) return false;
    DXGI_SWAP_CHAIN_DESC scDesc{};
    if (FAILED(swap_chain->GetDesc(&scDesc)) || !scDesc.OutputWindow || !IsWindow(scDesc.OutputWindow)) {
        return false;
    }
    const LONG_PTR style = GetWindowLongPtrW(scDesc.OutputWindow, GWL_STYLE);
    if ((style & (WS_CAPTION | WS_THICKFRAME)) != 0) {
        return false;
    }
    HMONITOR hmon = MonitorFromWindow(scDesc.OutputWindow, MONITOR_DEFAULTTONEAREST);
    if (!hmon) return false;
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (!GetMonitorInfoW(hmon, &mi)) return false;
    const LONG monW = mi.rcMonitor.right - mi.rcMonitor.left;
    const LONG monH = mi.rcMonitor.bottom - mi.rcMonitor.top;
    if (monW <= 0 || monH <= 0) return false;
    if (scDesc.BufferDesc.Width != static_cast<UINT>(monW) ||
        scDesc.BufferDesc.Height != static_cast<UINT>(monH)) {
        return false;
    }
    if (!IsIconic(scDesc.OutputWindow)) {
        RECT wndRc{};
        if (!GetWindowRect(scDesc.OutputWindow, &wndRc) ||
            (wndRc.right - wndRc.left) != monW ||
            (wndRc.bottom - wndRc.top) != monH) {
            return false;
        }
    }
    return true;
}

bool tryRecoverFlipSwapChainAfterFullscreen(IDXGISwapChain* swap_chain, HookTable* tbl, bool& exclusiveFs) {
    if (!swap_chain || !tbl) return false;

    UiOnResize(swap_chain);
    edpe::FgRuntime::instance().onResize(swap_chain);
    edpe::UpscalerManager::instance().releaseAllResources();
    edpe::FrameLimiter::instance().invalidateDisplayRefresh();
    edpe::LatencyManager::instance().onResizeOrFgTransition();
    s_resetPacingQpc.store(true, std::memory_order_release);
    ContextCensusOnResize(swap_chain);

    ID3D11Device* dev = nullptr;
    if (SUCCEEDED(swap_chain->GetDevice(__uuidof(ID3D11Device), reinterpret_cast<void**>(&dev))) && dev) {
        ID3D11DeviceContext* ctx = nullptr;
        dev->GetImmediateContext(&ctx);
        if (ctx) {
            {
                ScopedInternalOmBypass omBypass;
                ctx->OMSetRenderTargets(0, nullptr, nullptr);
            }
            ctx->Flush();
            ctx->Release();
        }
        dev->Release();
    }

    DXGI_SWAP_CHAIN_DESC scDesc{};
    UINT rFlags = SUCCEEDED(swap_chain->GetDesc(&scDesc)) ? scDesc.Flags : 0u;
    UINT rCount = 0u;
    edpe::sanitizeD3d11FlipResizeParams(tbl->flipUpgraded, tbl->tearingEnabled, rCount, rFlags, tbl->waitableEnabled);

    const auto origResize = reinterpret_cast<ResizeBuffersFn>(tbl->original[kResizeBuffers]);
    const HRESULT rzHr = origResize(swap_chain, 0, 0, 0, DXGI_FORMAT_UNKNOWN, rFlags);
    if (SUCCEEDED(rzHr)) {
        tbl->needsResizeAfterFullscreen = false;
        ++tbl->resizeGen;
        wchar_t msg[160]{};
        swprintf_s(msg, L"EDPE: PRES-01 auto-completed ResizeBuffers after fullscreen transition (fs=%d)",
            exclusiveFs ? 1 : 0);
        EdpeLog(msg);
        return true;
    }

    if (tbl->flipUpgraded && exclusiveFs) {
        const auto origSetFs = reinterpret_cast<SetFullscreenStateFn>(tbl->original[kSetFullscreenState]);
        origSetFs(swap_chain, FALSE, nullptr);
        tbl->fullscreenResizeFailed = true;
        exclusiveFs = false;
        s_observedExclusiveFullscreen.store(false, std::memory_order_release);
        tbl->needsResizeAfterFullscreen = false;
        wchar_t msg[224]{};
        swprintf_s(msg,
            L"EDPE: PRES-01 post-SetFullscreenState ResizeBuffers failed (hr=0x%08X); reverted to Borderless to prevent freeze (set [Latency] D3D11FlipModel=0 for legacy Exclusive Fullscreen)",
            static_cast<unsigned>(rzHr));
        EdpeLog(msg);
        return true;
    }

    tbl->needsResizeAfterFullscreen = false;
    wchar_t msg[160]{};
    swprintf_s(msg, L"EDPE: PRES-01 post-SetFullscreenState ResizeBuffers failed (hr=0x%08X)",
        static_cast<unsigned>(rzHr));
    EdpeLog(msg);
    return false;
}

HRESULT STDMETHODCALLTYPE observedSetFullscreenState(IDXGISwapChain* swap_chain,
    BOOL fullscreen, IDXGIOutput* target) {
    auto* tbl = tableOf(swap_chain);
    const auto origSetFs = reinterpret_cast<SetFullscreenStateFn>(tbl->original[kSetFullscreenState]);
    const uint64_t rzGenBefore = tbl->resizeGen;

    BOOL currentlyFs = FALSE;
    const bool hasCurFs = SUCCEEDED(swap_chain->GetFullscreenState(&currentlyFs, nullptr));
    edpe::FlipFullscreenTransitionInput fsInput{};
    fsInput.flipUpgraded = tbl->flipUpgraded;
    fsInput.waitableEnabled = tbl->waitableEnabled;
    fsInput.fullscreenResizeFailed = tbl->fullscreenResizeFailed;
    fsInput.requestedFullscreen = (fullscreen != FALSE);
    fsInput.hasCurrentState = hasCurFs;
    fsInput.currentlyFullscreen = (currentlyFs != FALSE);
    fsInput.windowAlreadyBorderlessFullMonitor =
        (tbl->flipUpgraded && fullscreen != FALSE && !tbl->waitableEnabled && !tbl->fullscreenResizeFailed)
            ? isSwapChainWindowBorderlessFullMonitor(swap_chain)
            : false;

    const auto action = edpe::classifyFlipFullscreenTransition(fsInput);
    if (action == edpe::FlipFullscreenTransitionAction::RedundantNoOp) {
        const HRESULT hr = origSetFs(swap_chain, fullscreen, target);
        if (SUCCEEDED(hr)) {
            s_observedExclusiveFullscreen.store(fullscreen != FALSE, std::memory_order_release);
        }
        return hr;
    }
    if (action == edpe::FlipFullscreenTransitionAction::KeepBorderlessFlip) {
        s_observedExclusiveFullscreen.store(false, std::memory_order_release);
        tbl->needsResizeAfterFullscreen = false;
        if (!tbl->loggedFullscreenSuppressed) {
            tbl->loggedFullscreenSuppressed = true;
            EdpeLog(L"EDPE: PRES-01 kept Flip Model swapchain in Borderless on SetFullscreenState(1) (set [Latency] D3D11FlipModel=0 for legacy Exclusive Fullscreen)");
        }
        return S_OK;
    }

    UiOnResize(swap_chain);
    edpe::FgRuntime::instance().onResize(swap_chain);
    edpe::UpscalerManager::instance().releaseAllResources();
    edpe::FrameLimiter::instance().invalidateDisplayRefresh();
    edpe::LatencyManager::instance().onResizeOrFgTransition();
    s_resetPacingQpc.store(true, std::memory_order_release);
    ContextCensusOnResize(swap_chain);

    const HRESULT hr = origSetFs(swap_chain, fullscreen, target);
    wchar_t msg[160]{};
    swprintf_s(msg, L"EDPE: SetFullscreenState(fullscreen=%d, flip=%d, hr=0x%08X)",
        fullscreen ? 1 : 0, (tbl->flipUpgraded || tbl->nativeFlipModel) ? 1 : 0, static_cast<unsigned>(hr));
    EdpeLog(msg);

    if (SUCCEEDED(hr)) {
        s_observedExclusiveFullscreen.store(fullscreen != FALSE, std::memory_order_release);
        if ((tbl->flipUpgraded || tbl->nativeFlipModel) && tbl->resizeGen == rzGenBefore) {
            tbl->needsResizeAfterFullscreen = true;
        }
    }
    return hr;
}

ULONG STDMETHODCALLTYPE observedRelease(IUnknown* object) {
    auto* table = tableOf(object);
    const bool isSwapChain = table->isSwapChain;
    *reinterpret_cast<void***>(object) = table->original;
    const auto original = reinterpret_cast<ReleaseFn>(table->original[kRelease]);
    const ULONG remaining = original(object);
    if (remaining) *reinterpret_cast<void***>(object) = table->methods;
    else {
        if (isSwapChain) {
            if (ContextCensusIsObservedSwapChain(static_cast<IDXGISwapChain*>(object))) {
                edpe::LatencyManager::instance().shutdown();
                edpe::MaxFrameLatencyController::instance().detachPrimaryDevice();
                updateObservedSwapChainPresentInfo(false, false, 0, false);
                s_resetPacingQpc.store(true, std::memory_order_release);
            }
            UiOnRelease(object);
            edpe::FgRuntime::instance().onSwapChainRelease(object);
            ContextCensusOnSwapChainRelease(object);
        }
        table->waitable.close();
        delete table;
    }
    return remaining;
}

HRESULT STDMETHODCALLTYPE observedResizeBuffers(IDXGISwapChain* swap_chain, UINT buffer_count,
    UINT width, UINT height, DXGI_FORMAT format, UINT flags) {
    auto* tbl = tableOf(swap_chain);
    const bool flipUpgraded = tbl->flipUpgraded;
    const bool tearingEnabled = tbl->tearingEnabled;
    const auto original = reinterpret_cast<ResizeBuffersFn>(tbl->original[kResizeBuffers]);
    edpe::sanitizeD3d11FlipResizeFormat(flipUpgraded, format);
    edpe::sanitizeD3d11FlipResizeParams(flipUpgraded, tearingEnabled, buffer_count, flags, tbl->waitableEnabled);
    UiOnResize(swap_chain);
    edpe::FgRuntime::instance().onResize(swap_chain);
    edpe::UpscalerManager::instance().releaseAllResources();
    edpe::TransientSurfacePool::instance().reset();
    edpe::FrameLimiter::instance().invalidateDisplayRefresh();
    edpe::LatencyManager::instance().onResizeOrFgTransition();
    edpe::DrsRuntime::instance().onSwapchainOrFgTransition();
    s_resetPacingQpc.store(true, std::memory_order_release);
    ContextCensusOnResize(swap_chain);
    const HRESULT hr = original(swap_chain, buffer_count, width, height, format, flags);
    if (SUCCEEDED(hr)) {
        tbl->needsResizeAfterFullscreen = false;
        ++tbl->resizeGen;
        if (buffer_count != 0 && flipUpgraded) {
            tbl->flipBufferCount = buffer_count;
            s_observedFlipBufferCount.store(buffer_count, std::memory_order_release);
        }
    } else {
        wchar_t msg[224]{};
        swprintf_s(msg,
            L"EDPE: ResizeBuffers failed (hr=0x%08X, buf=%u, %ux%u, fmt=%u, flags=0x%X, flip=%d)",
            static_cast<unsigned>(hr), buffer_count, width, height,
            static_cast<unsigned>(format), flags, flipUpgraded ? 1 : 0);
        EdpeLog(msg);
    }
    return hr;
}

HRESULT STDMETHODCALLTYPE observedResizeBuffers1(IDXGISwapChain3* swap_chain, UINT buffer_count,
    UINT width, UINT height, DXGI_FORMAT format, UINT flags,
    const UINT* creation_node_mask, IUnknown* const* present_queue) {
    auto* tbl = tableOf(swap_chain);
    const bool flipUpgraded = tbl->flipUpgraded;
    const bool tearingEnabled = tbl->tearingEnabled;
    const auto original = reinterpret_cast<ResizeBuffers1Fn>(tbl->original[kResizeBuffers1]);
    edpe::sanitizeD3d11FlipResizeFormat(flipUpgraded, format);
    edpe::sanitizeD3d11FlipResizeParams(flipUpgraded, tearingEnabled, buffer_count, flags, tbl->waitableEnabled);
    UiOnResize(swap_chain);
    edpe::FgRuntime::instance().onResize(swap_chain);
    edpe::UpscalerManager::instance().releaseAllResources();
    edpe::TransientSurfacePool::instance().reset();
    edpe::FrameLimiter::instance().invalidateDisplayRefresh();
    edpe::LatencyManager::instance().onResizeOrFgTransition();
    edpe::DrsRuntime::instance().onSwapchainOrFgTransition();
    s_resetPacingQpc.store(true, std::memory_order_release);
    ContextCensusOnResize(swap_chain);
    const HRESULT hr = original(swap_chain, buffer_count, width, height, format, flags,
        creation_node_mask, present_queue);
    if (SUCCEEDED(hr)) {
        tbl->needsResizeAfterFullscreen = false;
        ++tbl->resizeGen;
        if (buffer_count != 0 && flipUpgraded) {
            tbl->flipBufferCount = buffer_count;
            s_observedFlipBufferCount.store(buffer_count, std::memory_order_release);
        }
    } else {
        wchar_t msg[224]{};
        swprintf_s(msg,
            L"EDPE: ResizeBuffers1 failed (hr=0x%08X, buf=%u, %ux%u, fmt=%u, flags=0x%X, flip=%d)",
            static_cast<unsigned>(hr), buffer_count, width, height,
            static_cast<unsigned>(format), flags, flipUpgraded ? 1 : 0);
        EdpeLog(msg);
    }
    return hr;
}

bool hookObject(IUnknown* object, size_t count, size_t method, void* replacement) {
    auto* table = new (std::nothrow) HookTable{};
    if (!table) return false;
    table->original = *reinterpret_cast<void***>(object);
    edpe::safeReadPtr(table->original - 2, &table->rtti[0]);
    edpe::safeReadPtr(table->original - 1, &table->rtti[1]);
    std::memcpy(table->methods, table->original, count * sizeof(void*));
    table->methods[kRelease] = reinterpret_cast<void*>(&observedRelease);
    table->methods[method] = replacement;
    *reinterpret_cast<void***>(object) = table->methods;
    return true;
}

void observeSwapChain(IDXGISwapChain* swap_chain,
                      bool flipUpgraded = false,
                      bool tearingEnabled = false,
                      UINT flipBufferCount = 0,
                      bool waitableEnabled = false);

edpe::D3d11FlipEnv buildFlipEnvForFactory(IUnknown* factory) {
    const auto& cfg = edpe::Config::instance();
    edpe::D3d11FlipEnv env{};
    env.flipOptIn = cfg.latencyD3d11FlipModel;
    env.waitableOptIn = cfg.latencyD3d11FlipModel && cfg.latencyWaitableSwapChain;
    env.bufferCount = cfg.latencyFlipBufferCount;
    env.isWine = edpe::isRunningUnderWine();
    env.renderDocLoaded = (GetModuleHandleW(L"renderdoc.dll") != nullptr);
    env.osSupported = edpe::isCurrentSystemD3d11FlipSupported(env.isWine, env.renderDocLoaded);
    env.tearingSupported = env.flipOptIn && env.osSupported && !env.isWine && !env.renderDocLoaded
        ? edpe::queryDxgiFactoryTearingSupport(factory)
        : false;
    return env;
}

ID3D11Device* hookDeviceIfD3D11(IUnknown* device) {
    if (!device) return nullptr;
    ID3D11Device* d3d_device = nullptr;
    if (SUCCEEDED(device->QueryInterface(__uuidof(ID3D11Device), reinterpret_cast<void**>(&d3d_device))) && d3d_device) {
        processDeviceCreated(d3d_device, nullptr, 0, static_cast<D3D_FEATURE_LEVEL>(0));
        d3d_device->Release();
    }
    return d3d_device;
}

void logFlipUpgradeResult(const wchar_t* tag,
                          const edpe::D3d11FlipEnv& env,
                          const edpe::D3d11FlipUpgradeResult& flipRes,
                          HRESULT result) {
    if (!flipRes.upgraded && env.flipOptIn && flipRes.skipReason) {
        wchar_t skipMsg[224]{};
        swprintf_s(skipMsg, L"EDPE: PRES-01 D3D11 Flip Model%ls skipped/fallback: %ls (hr=0x%08X)",
            tag, flipRes.skipReason, static_cast<unsigned>(result));
        EdpeLog(skipMsg);
    } else if (flipRes.upgraded && SUCCEEDED(result)) {
        wchar_t flipMsg[192]{};
        swprintf_s(flipMsg, L"EDPE: PRES-01 D3D11 Flip Model%ls active (buffers=%u, tearing=%u, waitable=%u)",
            tag, flipRes.bufferCount, flipRes.tearingEnabled ? 1u : 0u, flipRes.waitableEnabled ? 1u : 0u);
        EdpeLog(flipMsg);
    }
}

HRESULT STDMETHODCALLTYPE observedCreateSwapChain(IDXGIFactory* factory, IUnknown* device,
    DXGI_SWAP_CHAIN_DESC* desc, IDXGISwapChain** swap_chain) {
    syncConfigOnce();
    ID3D11Device* d3d_dev = hookDeviceIfD3D11(device);
    const auto original = reinterpret_cast<CreateSwapChainFn>(tableOf(factory)->original[kCreateSwapChain]);

    edpe::D3d11FlipUpgradeResult flipRes{};
    HRESULT result = E_FAIL;
    int& flipDepth = edpeSwapChainFlipMutationDepth();
    if (flipDepth == 0) {
        ScopedFlipMutationGuard flipGuard(flipDepth);
        const edpe::D3d11FlipEnv env = buildFlipEnvForFactory(factory);
        result = edpe::createSwapChainWithFlipFallback(
            desc,
            env,
            [&](DXGI_SWAP_CHAIN_DESC* candidate) {
                return original(factory, device, candidate, swap_chain);
            },
            &flipRes);
        logFlipUpgradeResult(L"", env, flipRes, result);
    } else {
        result = original(factory, device, desc, swap_chain);
    }

    if (SUCCEEDED(result) && swap_chain && *swap_chain) {
        wchar_t scMsg[192];
        swprintf_s(scMsg, L"EDPE: swapchain created swapchain=%p device=%p",
            static_cast<void*>(*swap_chain),
            d3d_dev ? static_cast<void*>(d3d_dev) : static_cast<void*>(device));
        EdpeLog(scMsg);
        observeSwapChain(*swap_chain, flipRes.upgraded, flipRes.tearingEnabled, flipRes.bufferCount, flipRes.waitableEnabled);
    }
    return result;
}

HRESULT STDMETHODCALLTYPE observedCreateSwapChainForHwnd(IDXGIFactory2* factory, IUnknown* device, HWND hwnd,
    const DXGI_SWAP_CHAIN_DESC1* desc, const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fullscreen_desc,
    IDXGIOutput* restrict_to_output, IDXGISwapChain1** swap_chain) {
    syncConfigOnce();
    ID3D11Device* d3d_dev = hookDeviceIfD3D11(device);
    const auto original = reinterpret_cast<CreateSwapChainForHwndFn>(tableOf(factory)->original[kCreateSwapChainForHwnd]);

    edpe::D3d11FlipUpgradeResult flipRes{};
    HRESULT result = E_FAIL;
    int& flipDepth = edpeSwapChainFlipMutationDepth();
    if (flipDepth == 0) {
        ScopedFlipMutationGuard flipGuard(flipDepth);
        const edpe::D3d11FlipEnv env = buildFlipEnvForFactory(factory);
        result = edpe::createSwapChainWithFlipFallback(
            desc,
            fullscreen_desc,
            env,
            [&](const DXGI_SWAP_CHAIN_DESC1* candidate) {
                return original(factory, device, hwnd, candidate, fullscreen_desc, restrict_to_output, swap_chain);
            },
            &flipRes);
        logFlipUpgradeResult(L" (Hwnd)", env, flipRes, result);
    } else {
        result = original(factory, device, hwnd, desc, fullscreen_desc, restrict_to_output, swap_chain);
    }

    if (SUCCEEDED(result) && swap_chain && *swap_chain) {
        wchar_t scMsg[192];
        swprintf_s(scMsg, L"EDPE: swapchain created swapchain=%p device=%p",
            static_cast<void*>(*swap_chain),
            d3d_dev ? static_cast<void*>(d3d_dev) : static_cast<void*>(device));
        EdpeLog(scMsg);
        observeSwapChain(*swap_chain, flipRes.upgraded, flipRes.tearingEnabled, flipRes.bufferCount, flipRes.waitableEnabled);
    }
    return result;
}

void logFirstPresent(IDXGISwapChain* swap_chain) {
    edpe::updateCrashGpuInfo(swap_chain);
    DXGI_SWAP_CHAIN_DESC desc{};
    if (FAILED(swap_chain->GetDesc(&desc))) return;
    ID3D11Device* device = nullptr;
    ID3D11DeviceContext* context = nullptr;
    if (SUCCEEDED(swap_chain->GetDevice(__uuidof(ID3D11Device), reinterpret_cast<void**>(&device)))) {
        hookShaderCreation(device);
        device->GetImmediateContext(&context);
    }
    wchar_t message[256];
    void** device_methods = device ? *reinterpret_cast<void***>(device) : nullptr;
    swprintf_s(message, L"EDPE: Present swapchain=%p %ux%u format=%u device=%p context=%p vtable=%p dsvMethod=%p",
        swap_chain, desc.BufferDesc.Width, desc.BufferDesc.Height,
        static_cast<unsigned>(desc.BufferDesc.Format), device, context,
        device_methods, device_methods ? device_methods[10] : nullptr);
    EdpeLog(message);
    if (context) {
        ID3D11RenderTargetView* rtv = nullptr;
        ID3D11DepthStencilView* dsv = nullptr;
        context->OMGetRenderTargets(1, &rtv, &dsv);
        D3D11_RENDER_TARGET_VIEW_DESC rtv_desc{};
        if (rtv) rtv->GetDesc(&rtv_desc);
        D3D11_DEPTH_STENCIL_VIEW_DESC dsv_desc{};
        D3D11_TEXTURE2D_DESC depth_desc{};
        if (dsv) {
            dsv->GetDesc(&dsv_desc);
            ID3D11Resource* resource = nullptr;
            dsv->GetResource(&resource);
            if (resource) {
                ID3D11Texture2D* texture = nullptr;
                if (SUCCEEDED(resource->QueryInterface(__uuidof(ID3D11Texture2D),
                        reinterpret_cast<void**>(&texture)))) {
                    texture->GetDesc(&depth_desc);
                    texture->Release();
                }
                resource->Release();
            }
        }
        swprintf_s(message,
            L"EDPE: Present bindings rtv=%p rtvFormat=%u dsv=%p viewFormat=%u textureFormat=%u depth=%ux%u bind=0x%X samples=%u",
            rtv, static_cast<unsigned>(rtv_desc.Format), dsv,
            static_cast<unsigned>(dsv_desc.Format), static_cast<unsigned>(depth_desc.Format),
            depth_desc.Width, depth_desc.Height, depth_desc.BindFlags, depth_desc.SampleDesc.Count);
        EdpeLog(message);
        if (dsv) dsv->Release();
        if (rtv) rtv->Release();
    }
    if (context) context->Release();
    if (device) device->Release();
}

void logContextDispatch(IDXGISwapChain* swap_chain, unsigned long long frame) {
    ID3D11Device* device = nullptr;
    if (FAILED(swap_chain->GetDevice(__uuidof(ID3D11Device), reinterpret_cast<void**>(&device)))) return;
    ID3D11DeviceContext* context = nullptr;
    device->GetImmediateContext(&context);
    if (context) {
        void** methods = *reinterpret_cast<void***>(context);
        wchar_t message[256];
        swprintf_s(message,
            L"EDPE: context dispatch frame=%llu context=%p vtable=%p slot12=%p slot33=%p slot53=%p",
            frame, context, methods, methods[12], methods[33], methods[53]);
        EdpeLog(message);
        context->Release();
    }
    device->Release();
}

HRESULT observedPresentCommon(IDXGISwapChain* swap_chain, UINT sync_interval, UINT flags,
    const DXGI_PRESENT_PARAMETERS* present_params, bool is_present1) {
    static IDXGISwapChain* s_logged_swapchains[8]{};
    static std::atomic<size_t> s_logged_swapchain_count{0};
    bool already_logged_sc = false;
    const size_t sc_count = s_logged_swapchain_count.load(std::memory_order_acquire);
    for (size_t i = 0; i < sc_count; ++i) {
        if (s_logged_swapchains[i] == swap_chain) {
            already_logged_sc = true;
            break;
        }
    }
    if (!already_logged_sc && sc_count < 8) {
        const size_t idx = s_logged_swapchain_count.fetch_add(1, std::memory_order_acq_rel);
        if (idx < 8) {
            s_logged_swapchains[idx] = swap_chain;
            ID3D11Device* presentDevice = nullptr;
            if (SUCCEEDED(swap_chain->GetDevice(__uuidof(ID3D11Device), reinterpret_cast<void**>(&presentDevice))) && presentDevice) {
                processDeviceCreated(presentDevice, nullptr, 0, static_cast<D3D_FEATURE_LEVEL>(0));
                tryInstallWineVramObserver(presentDevice);
                ContextCensusLogPresentDevice(swap_chain, presentDevice);
                presentDevice->Release();
            }
            logFirstPresent(swap_chain);
        }
    }
    auto* tbl = tableOf(swap_chain);
    const auto origPresent = reinterpret_cast<PresentFn>(tbl->original[kPresent]);
    const auto origPresent1 = is_present1 ? reinterpret_cast<Present1Fn>(tbl->original[kPresent1]) : nullptr;
    const bool tearingEnabled = tbl->tearingEnabled;
    const bool flipUpgraded = tbl->flipUpgraded;
    const bool nativeFlipModel = tbl->nativeFlipModel;
    const UINT flipBuffers = tbl->flipBufferCount;

    auto callOriginalPresent = [&](UINT presentFlags) -> HRESULT {
        if (is_present1 && origPresent1) {
            return origPresent1(static_cast<IDXGISwapChain1*>(swap_chain), sync_interval, presentFlags, present_params);
        }
        return origPresent(swap_chain, sync_interval, presentFlags);
    };

    auto resolvePresentFlags = [&](UINT inFlags, bool* outExclusiveFs) -> UINT {
        bool exclusiveFs = false;
        if ((tearingEnabled || flipUpgraded || nativeFlipModel) && !(inFlags & DXGI_PRESENT_TEST)) {
            BOOL isFs = TRUE;
            const HRESULT fsHr = swap_chain->GetFullscreenState(&isFs, nullptr);
            exclusiveFs = FAILED(fsHr) || (isFs != FALSE);
        }
        if (outExclusiveFs) *outExclusiveFs = exclusiveFs;
        return edpe::sanitizeD3d11FlipPresentFlags(
            tearingEnabled, sync_interval, inFlags, exclusiveFs, tbl->presentTearingBlocked);
    };

    if (!ContextCensusSelectSwapChain(swap_chain, flags)) {
        const HRESULT result = callOriginalPresent(resolvePresentFlags(flags, nullptr));
        edpe::setLastD3D11HResult(result);
        return result;
    }
    updateObservedSwapChainPresentInfo(flipUpgraded, tearingEnabled, flipBuffers, nativeFlipModel);
    const auto platDiagPre = edpe::MaxFrameLatencyController::instance().diagnostics();
    if (!edpe::LatencyManager::instance().isInitialized() || (!platDiagPre.attached && !platDiagPre.bypassedByEnv)) {
        ID3D11Device* latDev = nullptr;
        if (SUCCEEDED(swap_chain->GetDevice(__uuidof(ID3D11Device), reinterpret_cast<void**>(&latDev))) && latDev) {
            if (!edpe::LatencyManager::instance().isInitialized()) {
                edpe::LatencyManager::instance().initialize(latDev);
            }
            if (!platDiagPre.attached && !platDiagPre.bypassedByEnv) {
                edpe::MaxFrameLatencyController::instance().attachPrimaryDevice(
                    latDev,
                    edpe::isRunningUnderWine(),
                    GetModuleHandleW(L"renderdoc.dll") != nullptr);
            }
            latDev->Release();
        }
    }
    if ((flags & DXGI_PRESENT_TEST) && edpe::isRunningInEliteProcess()) {
        const HRESULT result = callOriginalPresent(resolvePresentFlags(flags, nullptr));
        edpe::setLastD3D11HResult(result);
        return result;
    }
    bool recoveredThisFrame = false;
    if (tbl->needsResizeAfterFullscreen && (flipUpgraded || nativeFlipModel) && !(flags & DXGI_PRESENT_TEST)) {
        recoveredThisFrame = true;
        BOOL isFs = FALSE;
        bool preExclusiveFs = SUCCEEDED(swap_chain->GetFullscreenState(&isFs, nullptr)) && (isFs != FALSE);
        tryRecoverFlipSwapChainAfterFullscreen(swap_chain, tbl, preExclusiveFs);
    }
    const auto frame = present_count.fetch_add(1, std::memory_order_relaxed) + 1;
    if (frame <= 8 || (edpe::Config::instance().isDevModeEnabled() && frame <= 32768 && frame % 1024 == 0)) {
        logContextDispatch(swap_chain, frame);
    }
    edpe::PerfTracker::instance().onPresentStart(swap_chain);
    edpe::ThreadAffinityController::instance().onPresent(swap_chain);
    ContextCensusOnPresent(swap_chain, frame, flags);
    if (!(flags & DXGI_PRESENT_TEST) && edpe::isRunningInEliteProcess()) {
        static IDXGISwapChain* s_ab_last_sc = nullptr;
        static uint32_t s_ab_frame_log_counter = 0u;
        if (swap_chain != s_ab_last_sc) {
            s_ab_last_sc = swap_chain;
            s_ab_frame_log_counter = 0u;
            edpe::PerfTracker::instance().resetAbFrameWindow();
        }
        const bool abLogActive = edpe::Config::instance().isDevModeEnabled() || edpe::Config::instance().isProfilerEnabled();
        if (abLogActive) {
            ++s_ab_frame_log_counter;
            if (s_ab_frame_log_counter >= 300u) {
                s_ab_frame_log_counter = 0u;
                auto& pt = edpe::PerfTracker::instance();
                const auto fw = pt.takeAbFrameWindowSummary();
                if (fw.valid) {
                    pt.refreshVramSnapshot(swap_chain);
                    const auto& tel = pt.getTelemetry();
                    edpe::AbVramSnapshot vram{};
                    vram.localUsedBytes = tel.vramUsedBytes;
                    vram.localBudgetBytes = tel.vramBudgetBytes;
                    vram.localBudgetAvailable = tel.vramBudgetAvailable;
                    vram.sharedUsedBytes = tel.sharedVramUsedBytes;
                    vram.sharedAvailable = tel.sharedVramAvailable;
                    const auto affStatus = edpe::ThreadAffinityController::instance().status();
                    char line[512]{};
                    edpe::formatAbFrameLogLine(
                        line, sizeof(line), frame, fw, vram,
                        edpe::threadAffinityOutcomeName(affStatus.plan.outcome));
                    wchar_t wline[512]{};
                    edpe::widenAsciiLine(line, wline, sizeof(wline) / sizeof(wline[0]));
                    EdpeLog(wline);
                }
            }
        } else if (s_ab_frame_log_counter > 0u) {
            s_ab_frame_log_counter = 0u;
            edpe::PerfTracker::instance().resetAbFrameWindow();
        }
    }
    if (frame == 1) {
        edpe::mod_compat::scanRuntimeEcosystem(edpe::isRunningUnderWine());
        const auto& cfgForCompat = edpe::Config::instance();
        edpe::mod_compat::recordHudCompatState(
            static_cast<edpe::mod_compat::EdhmCompatMode>(cfgForCompat.edhmCompatMode),
            false,
            cfgForCompat.structuralHudMatch);
        edpe::mod_compat::logModEcosystemOnce();
    }
    if (edpe::isRunningUnderWine() && edpe::Config::instance().isDevModeEnabled() && (frame % 300) == 0) {
        const uint64_t queries = s_plat01_vram_query_count.exchange(0u, std::memory_order_relaxed);
        const uint64_t rawBudgetMB = s_plat01_last_budget_bytes.load(std::memory_order_relaxed) / (1024ULL * 1024ULL);
        const uint64_t adjBudgetMB = s_plat01_last_adjusted_budget_bytes.load(std::memory_order_relaxed) / (1024ULL * 1024ULL);
        const uint64_t usageMB = s_plat01_last_usage_bytes.load(std::memory_order_relaxed) / (1024ULL * 1024ULL);
        wchar_t vramMsg[256];
        swprintf_s(vramMsg,
            L"EDPE PROFILE_SUB (300f PLAT-01 VRAM) frame=%llu | queries=%llu usage=%lluMB budget=%lluMB adjBudget=%lluMB headroom=%uMB",
            frame,
            static_cast<unsigned long long>(queries),
            static_cast<unsigned long long>(usageMB),
            static_cast<unsigned long long>(rawBudgetMB),
            static_cast<unsigned long long>(adjBudgetMB),
            edpe::Config::instance().linuxVramHeadroomMB);
        EdpeLog(vramMsg);
    }
    if (edpe::Config::instance().jumpDebugTrap) {
        static bool s_jump_trap_hotkey_down = false;
        const auto bind = edpe::Config::instance().keybinds.get(edpe::KeybindAction::JumpTrapManualDump);
        const bool comboDown = edpe::matchesAsyncKeybind(bind);
        if (comboDown && !s_jump_trap_hotkey_down) {
            ContextCensusTriggerJumpTrapManualDump();
        }
        s_jump_trap_hotkey_down = comboDown;
    }
    if (edpe::isRunningInEliteProcess() && (frame == 1 || (frame % 60) == 0)) {
        const auto& cfg = edpe::Config::instance();
        const auto& upscaler = edpe::UpscalerManager::instance();
        const auto& diag = upscaler.getDiagnostics();
        const auto fgTel = edpe::FgRuntime::instance().telemetry();
        edpe::DiscordPresenceInfo rpcInfo;
        rpcInfo.enabled = cfg.discordRpcEnabled;
        rpcInfo.showDetails = cfg.discordRpcShowDetails;
        rpcInfo.backend = upscaler.getBackend();
        rpcInfo.mode = upscaler.getMode();
        rpcInfo.fsr4Active = upscaler.isFsr4Running();
        rpcInfo.fgBackend = fgTel.active ? fgTel.activeBackend : edpe::FrameGenerationBackend::Off;
        rpcInfo.fgMultiplier = fgTel.active ? fgTel.presentedFramesThisCycle : 1u;
        rpcInfo.renderWidth = diag.renderWidth;
        rpcInfo.renderHeight = diag.renderHeight;
        rpcInfo.outputWidth = diag.outputWidth;
        rpcInfo.outputHeight = diag.outputHeight;
        if (rpcInfo.outputWidth == 0 || rpcInfo.outputHeight == 0) {
            DXGI_SWAP_CHAIN_DESC scDesc{};
            if (SUCCEEDED(swap_chain->GetDesc(&scDesc))) {
                rpcInfo.outputWidth = scDesc.BufferDesc.Width;
                rpcInfo.outputHeight = scDesc.BufferDesc.Height;
            }
        }
        edpe::DiscordRpc::instance().update(rpcInfo);
    }
    UiOnPresent(swap_chain, flags);
    ContextCensusAfterOverlay(swap_chain, flags);

    const auto& cfg = edpe::Config::instance();
    auto& limiter = edpe::FrameLimiter::instance();
    if (limiter.isRefreshDirty()) {
        limiter.refreshDisplayRefreshHz(swap_chain);
    }
    const float refreshHz = limiter.cachedRefreshHz();
    const bool isElite = edpe::isRunningInEliteProcess();
    const auto censusPacing = ContextCensusGetPacingState();
    const bool loadingPreStandDown = ((flags & DXGI_PRESENT_TEST) != 0) ||
        (cfg.frameLimiterStandDownOnLoading && isElite &&
            (!censusPacing.hasPrimarySceneDepth || censusPacing.isPauseOrModalMenu || censusPacing.isLoadingHologram)) ||
        edpe::LatencyManager::instance().isWatchdogTriggered();

    auto& fgRt = edpe::FgRuntime::instance();
    const bool fgConfigured = (fgRt.configuredBackend() != edpe::FrameGenerationBackend::Off);
    const edpe::FgRuntimeTelemetry fgTelPre = fgConfigured ? fgRt.telemetry() : edpe::FgRuntimeTelemetry{};
    const uint32_t fgMultPre = (fgTelPre.presentedFramesThisCycle >= 2u)
        ? fgTelPre.presentedFramesThisCycle
        : static_cast<uint32_t>(std::clamp(cfg.frameGenMultiplier, 2, 4));
    const bool fgWillScale = fgTelPre.active
        ? !fgTelPre.pausedForMenu
        : (fgConfigured && !loadingPreStandDown);
    const auto preCap = edpe::FrameLimiter::computeEffectiveCap(
        cfg.gameFpsLimit,
        cfg.frameLimiterVrrAutoCap,
        refreshHz,
        fgWillScale,
        fgMultPre,
        cfg.frameGenDynamicMfg);

    bool presentedViaFgProxy = false;
    HRESULT fgPresentHr = S_OK;
    if (fgConfigured) {
        fgRt.setFrameLimitFps(loadingPreStandDown ? 0.0f : preCap.effectiveGameFps);
        fgRt.setDynamicTargetFpsOverride(
            (cfg.frameGenDynamicMfg && preCap.vrrCapActive) ? preCap.dynamicMfgTargetFps : 0.0f);
    }
    fgRt.onPresent(swap_chain, sync_interval, flags, &presentedViaFgProxy, UiMenuVisible(), &fgPresentHr, loadingPreStandDown);
    HRESULT result = S_OK;
    if (presentedViaFgProxy) {
        static std::atomic<bool> s_fg_compat_checked{false};
        if (!s_fg_compat_checked.load(std::memory_order_relaxed) &&
            !s_fg_compat_checked.exchange(true, std::memory_order_acq_rel)) {
            const auto snap = edpe::mod_compat::getSnapshot();
            edpe::mod_compat::ConflictPolicyInput policyIn{};
            policyIn.fgActive = true;
            policyIn.frameLimiterActive = (edpe::FrameLimiter::instance().targetFps() > 0.0f);
            policyIn.chainedDxgiActive = snap.dxgiChained;
            const auto policy = edpe::mod_compat::evaluateConflictPolicy(snap, policyIn);
            if (policy.infoReShadePausedByFg) {
                EdpeLog(L"EDPE: Frame Generation active (D3D12ProxyPresenter); ReShade runs on the D3D12 presenter with forwarded input while FG is active, and resumes on D3D11 if FG is disabled");
            }
            if (policy.warnSpecialKWithFg) {
                EdpeLog(L"EDPE: WARNING: Special K detected alongside active Frame Generation; disable Special K when using EDPE Frame Generation to avoid resize deadlocks");
            }
            if (policy.warnExternalFpsLimiter) {
                EdpeLog(L"EDPE: WARNING: external overlay/limiter (RTSS / Special K / MangoHud) detected with active FG/pacing; ensure external FPS cap is set to 0");
            }
        }
        result = fgPresentHr;
    } else {
        bool exclusiveFs = false;
        UINT presentFlags = resolvePresentFlags(flags, &exclusiveFs);
        s_observedExclusiveFullscreen.store(exclusiveFs, std::memory_order_release);

        ScopedFlipOmRestore omRestore;
        if (flipUpgraded && !(flags & DXGI_PRESENT_TEST)) {
            omRestore.capture(swap_chain);
        }

        edpe::LatencyManager::instance().onPrePresent(false, (flags & DXGI_PRESENT_TEST) != 0);
        result = callOriginalPresent(presentFlags);
        if (result == DXGI_ERROR_INVALID_CALL &&
            presentFlags != flags &&
            (presentFlags & DXGI_PRESENT_ALLOW_TEARING) != 0 &&
            (flags & DXGI_PRESENT_ALLOW_TEARING) == 0) {
            tbl->presentTearingBlocked = true;
            EdpeLog(L"EDPE: PRES-01 DXGI_PRESENT_ALLOW_TEARING rejected (DXGI_ERROR_INVALID_CALL); disabling tearing flag and retrying Present");
            presentFlags = flags;
            result = callOriginalPresent(presentFlags);
        }
        if (result == DXGI_ERROR_INVALID_CALL &&
            (flipUpgraded || nativeFlipModel) &&
            !recoveredThisFrame &&
            !(flags & DXGI_PRESENT_TEST)) {
            omRestore.releaseAll();
            recoveredThisFrame = true;
            BOOL isFs = FALSE;
            if (SUCCEEDED(swap_chain->GetFullscreenState(&isFs, nullptr))) {
                exclusiveFs = (isFs != FALSE);
            }
            if (tryRecoverFlipSwapChainAfterFullscreen(swap_chain, tbl, exclusiveFs)) {
                presentFlags = resolvePresentFlags(flags, &exclusiveFs);
                s_observedExclusiveFullscreen.store(exclusiveFs, std::memory_order_release);
                result = callOriginalPresent(presentFlags);
            }
        }
        if (SUCCEEDED(result)) {
            omRestore.restoreAndRelease();
        } else {
            omRestore.releaseAll();
        }
    }
    edpe::setLastD3D11HResult(result);
    ContextCensusAfterPresent(swap_chain, flags);

    static bool s_lastFgPresented = false;
    if (presentedViaFgProxy != s_lastFgPresented) {
        s_lastFgPresented = presentedViaFgProxy;
        edpe::LatencyManager::instance().onResizeOrFgTransition();
        edpe::DrsRuntime::instance().onSwapchainOrFgTransition();
        s_resetPacingQpc.store(true, std::memory_order_release);
    }

    static LARGE_INTEGER s_qpcFreq = []() {
        LARGE_INTEGER f{};
        QueryPerformanceFrequency(&f);
        return f;
    }();
    static LARGE_INTEGER s_lastPacingQpc{};
    static float s_prevPacingWaitMs = 0.0f;
    LARGE_INTEGER nowQpc{};
    QueryPerformanceCounter(&nowQpc);
    float frameDeltaMs = 0.0f;
    if (s_resetPacingQpc.exchange(false, std::memory_order_acq_rel)) {
        frameDeltaMs = 0.0f;
        s_prevPacingWaitMs = 0.0f;
    } else if (s_lastPacingQpc.QuadPart > 0 && s_qpcFreq.QuadPart > 0) {
        frameDeltaMs = static_cast<float>(
            static_cast<double>(nowQpc.QuadPart - s_lastPacingQpc.QuadPart) * 1000.0 /
            static_cast<double>(s_qpcFreq.QuadPart));
    }
    s_lastPacingQpc = nowQpc;
    if (result == DXGI_STATUS_OCCLUDED) {
        s_resetPacingQpc.store(true, std::memory_order_release);
        s_prevPacingWaitMs = 0.0f;
    }
    const float prevPacingWaitMs = s_prevPacingWaitMs;

    const edpe::FgRuntimeTelemetry fgTelNow = (fgConfigured || presentedViaFgProxy)
        ? fgRt.telemetry()
        : edpe::FgRuntimeTelemetry{};
    edpe::dxgi_vendor_fix::setVramCapFgActive(
        cfg.frameGenBackend != 0 || (fgTelNow.active && !fgTelNow.pausedForMenu));
    edpe::PacingFrameContext pCtx{};
    pCtx.isPresentTest = (flags & DXGI_PRESENT_TEST) != 0;
    pCtx.isOccluded = (result == DXGI_STATUS_OCCLUDED);
    pCtx.standDownOnLoading = cfg.frameLimiterStandDownOnLoading;
    pCtx.isEliteProcess = isElite;
    pCtx.hasPrimarySceneDepth = censusPacing.hasPrimarySceneDepth;
    pCtx.isPauseOrModalMenu = censusPacing.isPauseOrModalMenu;
    pCtx.isLoadingHologram = censusPacing.isLoadingHologram;
    pCtx.presentedViaFgProxy = presentedViaFgProxy;
    pCtx.activeFgBackend = fgTelNow.activeBackend;
    pCtx.fgMultiplier = (fgTelNow.presentedFramesThisCycle > 0) ? fgTelNow.presentedFramesThisCycle : 1u;
    pCtx.dynamicMfg = cfg.frameGenDynamicMfg;
    pCtx.requestedLatencyMode = cfg.latencyMode;
    pCtx.vendorBackendAvailable = edpe::LatencyManager::instance().isBackendAvailable();
    pCtx.fgAntiLag2Dx12Available = fgTelNow.amdAntiLag2Dx12Available;
    pCtx.manualGameFpsLimit = cfg.gameFpsLimit;
    pCtx.vrrAutoCap = cfg.frameLimiterVrrAutoCap;
    const bool isExclusiveFsNow = s_observedExclusiveFullscreen.load(std::memory_order_acquire);
    pCtx.waitableSwapChainActive = (tbl->waitableEnabled && tbl->waitable.isActive() && !isExclusiveFsNow);
    pCtx.displayRefreshHz = refreshHz;
    LARGE_INTEGER pacingStartQpc{};
    QueryPerformanceCounter(&pacingStartQpc);
    const auto pDec = edpe::LatencyManager::instance().onPostPresent(pCtx, frameDeltaMs);
    const bool ranWaitableWait = (pDec.runWaitableSwapChainWait && tbl->waitableEnabled);
    if (ranWaitableWait) {
        bool justDisabled = false;
        tbl->waitable.waitIfAllowed(true, (flags & DXGI_PRESENT_TEST) != 0, isExclusiveFsNow, &justDisabled);
        if (justDisabled) {
            EdpeLog(L"EDPE: Waitable SwapChain auto-disabled (timeout watchdog or wait error; fail-open).");
        }
    }
    LARGE_INTEGER pacingEndQpc{};
    QueryPerformanceCounter(&pacingEndQpc);
    if (!pCtx.isPresentTest && !pCtx.isOccluded && s_qpcFreq.QuadPart > 0 &&
        (pDec.runCpuFrameLimiter || pDec.runVendorSleep || ranWaitableWait)) {
        const double waitMs = static_cast<double>(pacingEndQpc.QuadPart - pacingStartQpc.QuadPart) * 1000.0 /
                              static_cast<double>(s_qpcFreq.QuadPart);
        s_prevPacingWaitMs = (waitMs > 0.0) ? static_cast<float>(waitMs) : 0.0f;
    } else {
        s_prevPacingWaitMs = 0.0f;
    }

    {
        const edpe::DrsConfig drsCfg{ cfg.drsEnabled, cfg.drsTargetFps, cfg.drsMinScale, cfg.drsMaxScale };
        if (drsCfg.enabled || edpe::DrsRuntime::instance().diagnostics().active) {
            const auto scaleSnap = edpe::cobra_render_scale::LiveRenderScaleHook::instance().snapshot();
            const auto ub = edpe::UpscalerManager::instance().getBackend();
            const bool srSupported = (ub == edpe::UpscalerBackend::NvidiaDlss ||
                                      ub == edpe::UpscalerBackend::AmdFsr ||
                                      ub == edpe::UpscalerBackend::IntelXess ||
                                      ub == edpe::UpscalerBackend::DittoSr);
            edpe::DrsFrameInput drsIn{};
            drsIn.frameDeltaMs = frameDeltaMs;
            drsIn.limiterWaitMs = prevPacingWaitMs;
            drsIn.observedScale = scaleSnap.activeScale;
            drsIn.observedSource = scaleSnap.lastSource;
            drsIn.observedSwitchCount = scaleSnap.switchCount;
            drsIn.windowW = scaleSnap.windowW;
            drsIn.windowH = scaleSnap.windowH;
            drsIn.effectiveGameCapFps = preCap.effectiveGameFps;
            drsIn.displayRefreshHz = refreshHz;
            drsIn.fgActive = fgTelNow.active && !fgTelNow.pausedForMenu;
            drsIn.fgMultiplier = pCtx.fgMultiplier;
            drsIn.liveHookActive = scaleSnap.active && !scaleSnap.failed;
            drsIn.layoutValidated = scaleSnap.layoutValidated;
            drsIn.srBackendSupported = srSupported;
            drsIn.hasPrimarySceneDepth = censusPacing.hasPrimarySceneDepth;
            drsIn.isPauseOrModalMenu = censusPacing.isPauseOrModalMenu;
            drsIn.isLoadingHologram = censusPacing.isLoadingHologram;
            drsIn.isMapMode = edpe::cobra_camera::MapFocusPoller::isMapGuiFocusActive();
            drsIn.isPresentTest = pCtx.isPresentTest;
            drsIn.isOccluded = pCtx.isOccluded;
            const auto drsDec = edpe::DrsRuntime::instance().update(drsCfg, drsIn);
            if (drsDec.requestScaleChange) {
                edpe::cobra_render_scale::LiveRenderScaleHook::instance().requestScale(
                    drsDec.targetScale, edpe::RenderScaleSource::kDrs);
            }
        }
    }

    edpe::PerfTracker::instance().onPresentEnd();
    return result;
}

HRESULT STDMETHODCALLTYPE observedPresent(IDXGISwapChain* swap_chain, UINT sync_interval, UINT flags) {
    return observedPresentCommon(swap_chain, sync_interval, flags, nullptr, false);
}

HRESULT STDMETHODCALLTYPE observedPresent1(IDXGISwapChain1* swap_chain, UINT sync_interval, UINT flags,
    const DXGI_PRESENT_PARAMETERS* present_params) {
    return observedPresentCommon(swap_chain, sync_interval, flags, present_params, true);
}

void attachWaitableSwapChainHandle(IDXGISwapChain* swap_chain, HookTable* tbl, bool waitableEnabled) {
    if (!swap_chain || !tbl) return;
    tbl->waitable.close();
    // Preserve creation-time waitable flag unconditionally so ResizeBuffers/ResizeBuffers1
    // never strip DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT even if QI/handle fails.
    tbl->waitableEnabled = waitableEnabled;
    if (!waitableEnabled) return;
    IDXGISwapChain2* sc2 = nullptr;
    if (SUCCEEDED(swap_chain->QueryInterface(__uuidof(IDXGISwapChain2), reinterpret_cast<void**>(&sc2))) && sc2) {
        const UINT maxLat = edpe::WaitableSwapChainController::clampMaxLatency(
            edpe::Config::instance().latencyMaxFrameLatency);
        (void)sc2->SetMaximumFrameLatency(maxLat);
        HANDLE hWait = sc2->GetFrameLatencyWaitableObject();
        sc2->Release();
        if (hWait) {
            tbl->waitable.attach(hWait);
            wchar_t wMsg[160]{};
            swprintf_s(wMsg, L"EDPE: Waitable SwapChain attached (maxLatency=%u, timeout=%lums)",
                maxLat, static_cast<unsigned long>(edpe::WaitableSwapChainController::kWaitTimeoutMs));
            EdpeLog(wMsg);
        }
    }
}

void observeSwapChain(IDXGISwapChain* swap_chain,
                      bool flipUpgraded,
                      bool tearingEnabled,
                      UINT flipBufferCount,
                      bool waitableEnabled) {
    if (!swap_chain) return;
    bool nativeFlip = false;
    UINT resolvedBuffers = flipBufferCount;
    if (!flipUpgraded) {
        DXGI_SWAP_CHAIN_DESC scDesc{};
        if (SUCCEEDED(swap_chain->GetDesc(&scDesc))) {
            nativeFlip = edpe::isFlipSwapEffect(scDesc.SwapEffect);
            if (resolvedBuffers == 0) {
                resolvedBuffers = scDesc.BufferCount;
            }
        }
    }
    void** current_vtable = *reinterpret_cast<void***>(swap_chain);
    if (current_vtable && current_vtable[kPresent] == reinterpret_cast<void*>(&observedPresent)) {
        if (flipUpgraded) {
            auto* tbl = tableOf(swap_chain);
            tbl->flipUpgraded = flipUpgraded;
            tbl->nativeFlipModel = false;
            tbl->tearingEnabled = tearingEnabled;
            tbl->presentTearingBlocked = false;
            tbl->flipBufferCount = resolvedBuffers;
            attachWaitableSwapChainHandle(swap_chain, tbl, waitableEnabled);
            updateObservedSwapChainPresentInfo(flipUpgraded, tearingEnabled, resolvedBuffers, false);
        }
        return;
    }
    const size_t methodCount = swapChainMethods(swap_chain);
    if (!hookObject(swap_chain, methodCount, kPresent,
            reinterpret_cast<void*>(&observedPresent))) {
        OutputDebugStringW(L"EDPE: swapchain observation disabled (allocation failed)\n");
    } else {
        auto* tbl = tableOf(swap_chain);
        tbl->isSwapChain = true;
        tbl->flipUpgraded = flipUpgraded;
        tbl->nativeFlipModel = nativeFlip;
        tbl->tearingEnabled = tearingEnabled;
        tbl->presentTearingBlocked = false;
        tbl->flipBufferCount = resolvedBuffers;
        attachWaitableSwapChainHandle(swap_chain, tbl, waitableEnabled);
        tbl->methods[kSetFullscreenState] = reinterpret_cast<void*>(&observedSetFullscreenState);
        tbl->methods[kResizeBuffers] = reinterpret_cast<void*>(&observedResizeBuffers);
        if (methodCount > kPresent1) {
            tbl->methods[kPresent1] = reinterpret_cast<void*>(&observedPresent1);
        }
        if (methodCount > kResizeBuffers1) {
            tbl->methods[kResizeBuffers1] = reinterpret_cast<void*>(&observedResizeBuffers1);
        }
        updateObservedSwapChainPresentInfo(flipUpgraded, tearingEnabled, resolvedBuffers, nativeFlip);
    }
}
} // namespace

void ObserveDxgiSwapChain(IDXGISwapChain* swap_chain) {
    observeSwapChain(swap_chain, false, false, 0);
}

ObservedSwapChainPresentInfo GetObservedSwapChainPresentInfo() {
    ObservedSwapChainPresentInfo info{};
    info.flipUpgraded = s_observedFlipUpgraded.load(std::memory_order_acquire);
    info.nativeFlipModel = s_observedNativeFlipModel.load(std::memory_order_acquire);
    info.tearingEnabled = s_observedTearingEnabled.load(std::memory_order_acquire);
    info.bufferCount = s_observedFlipBufferCount.load(std::memory_order_acquire);
    info.exclusiveFullscreen = s_observedExclusiveFullscreen.load(std::memory_order_acquire);
    return info;
}

int& edpeSwapChainFlipMutationDepth() {
    static thread_local int t_depth = 0;
    return t_depth;
}

namespace {
std::atomic<CreateSwapChainFn> s_origWrappedCreateSwapChain{nullptr};
std::atomic<CreateSwapChainForHwndFn> s_origWrappedCreateSwapChainForHwnd{nullptr};
thread_local bool t_inRenderDocFactoryProbe = false;

HRESULT STDMETHODCALLTYPE observedWrappedCreateSwapChain(IDXGIFactory* factory, IUnknown* device,
    DXGI_SWAP_CHAIN_DESC* desc, IDXGISwapChain** swap_chain) {
    hookDeviceIfD3D11(device);
    const auto original = s_origWrappedCreateSwapChain.load(std::memory_order_acquire);
    const HRESULT result = original ? original(factory, device, desc, swap_chain) : E_FAIL;
    if (SUCCEEDED(result) && swap_chain && *swap_chain) {
        wchar_t scMsg[192];
        swprintf_s(scMsg, L"EDPE: RenderDoc wrapped swapchain created swapchain=%p device=%p",
            static_cast<void*>(*swap_chain), static_cast<void*>(device));
        EdpeLog(scMsg);
        observeSwapChain(*swap_chain);
    }
    return result;
}

HRESULT STDMETHODCALLTYPE observedWrappedCreateSwapChainForHwnd(IDXGIFactory2* factory, IUnknown* device, HWND hwnd,
    const DXGI_SWAP_CHAIN_DESC1* desc, const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fullscreen_desc,
    IDXGIOutput* restrict_to_output, IDXGISwapChain1** swap_chain) {
    hookDeviceIfD3D11(device);
    const auto original = s_origWrappedCreateSwapChainForHwnd.load(std::memory_order_acquire);
    const HRESULT result = original
        ? original(factory, device, hwnd, desc, fullscreen_desc, restrict_to_output, swap_chain)
        : E_FAIL;
    if (SUCCEEDED(result) && swap_chain && *swap_chain) {
        wchar_t scMsg[192];
        swprintf_s(scMsg, L"EDPE: RenderDoc wrapped swapchain created swapchain=%p device=%p",
            static_cast<void*>(*swap_chain), static_cast<void*>(device));
        EdpeLog(scMsg);
        observeSwapChain(*swap_chain);
    }
    return result;
}

bool patchWrappedFactorySlot(void** table, size_t slot, void* replacement, void** outOriginal) {
    if (!table || !replacement || !outOriginal) return false;
    void* current = table[slot];
    if (!current || current == replacement) return true;
    *outOriginal = current;
    DWORD oldProt = 0;
    if (!VirtualProtect(table + slot, sizeof(void*), PAGE_READWRITE, &oldProt)) return false;
    void* prev = InterlockedCompareExchangePointer(
        reinterpret_cast<PVOID volatile*>(table + slot), replacement, current);
    DWORD ignored = 0;
    VirtualProtect(table + slot, sizeof(void*), oldProt, &ignored);
    return prev == current;
}
} // namespace

void EnsureRenderDocFactoryHooked() {
    if (t_inRenderDocFactoryProbe || !GetModuleHandleW(L"renderdoc.dll")) return;
    static std::once_flag s_once;
    std::call_once(s_once, [] {
        struct ProbeGuard {
            bool& flag;
            explicit ProbeGuard(bool& f) : flag(f) { flag = true; }
            ~ProbeGuard() { flag = false; }
        } guard(t_inRenderDocFactoryProbe);
        HMODULE system_dxgi = nullptr;
        wchar_t sysDxgiPath[MAX_PATH]{};
        const UINT sysLen = GetSystemDirectoryW(sysDxgiPath, MAX_PATH);
        if (sysLen > 0 && sysLen + 10 < MAX_PATH) {
            wcscpy_s(sysDxgiPath + sysLen, MAX_PATH - sysLen, L"\\dxgi.dll");
            GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, sysDxgiPath, &system_dxgi);
        }
        if (!system_dxgi) {
            system_dxgi = LoadSystemDll(L"dxgi.dll");
        }
        if (!system_dxgi) return;
        const auto create_factory = reinterpret_cast<decltype(&CreateDXGIFactory1)>(
            GetProcAddress(system_dxgi, "CreateDXGIFactory1"));
        if (!create_factory) return;

        IDXGIFactory1* probeFactory = nullptr;
        if (FAILED(create_factory(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(&probeFactory))) ||
            !probeFactory) {
            return;
        }
        void** vt = *reinterpret_cast<void***>(probeFactory);
        if (vt && IsAddressInRenderDocModule(vt[kCreateSwapChain])) {
            HMODULE self = nullptr;
            if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                    reinterpret_cast<LPCWSTR>(&observedWrappedCreateSwapChain), &self)) {
                void* origCs = nullptr;
                const bool okCs = patchWrappedFactorySlot(
                    vt, kCreateSwapChain, reinterpret_cast<void*>(&observedWrappedCreateSwapChain), &origCs);
                if (okCs && origCs) {
                    s_origWrappedCreateSwapChain.store(
                        reinterpret_cast<CreateSwapChainFn>(origCs), std::memory_order_release);
                }
                if (supportsSamePointer<IDXGIFactory2>(probeFactory)) {
                    void* origCsHwnd = nullptr;
                    const bool okHwnd = patchWrappedFactorySlot(
                        vt, kCreateSwapChainForHwnd,
                        reinterpret_cast<void*>(&observedWrappedCreateSwapChainForHwnd), &origCsHwnd);
                    if (okHwnd && origCsHwnd) {
                        s_origWrappedCreateSwapChainForHwnd.store(
                            reinterpret_cast<CreateSwapChainForHwndFn>(origCsHwnd), std::memory_order_release);
                    }
                }
                EdpeLog(okCs ? L"EDPE: RenderDoc WrappedIDXGIFactory CreateSwapChain hook armed"
                             : L"EDPE: RenderDoc WrappedIDXGIFactory hook failed");
            }
        }
        probeFactory->Release();
    });
}

void ObserveDxgiFactory(REFIID iid, void* factory) {
    if (!factory) return;
    if (iid != __uuidof(IDXGIFactory) && iid != __uuidof(IDXGIFactory1) &&
        iid != __uuidof(IDXGIFactory2) && iid != __uuidof(IDXGIFactory3) &&
        iid != __uuidof(IDXGIFactory4) && iid != __uuidof(IDXGIFactory5) &&
        iid != __uuidof(IDXGIFactory6) && iid != __uuidof(IDXGIFactory7)) return;
    const auto& cfg = edpe::Config::instance();
    edpe::dxgi_vendor_fix::applyAdapterHooksToFactory(
        static_cast<IUnknown*>(factory),
        cfg.amdVendorFix,
        edpe::isRunningUnderWine(),
        cfg.gameVramCap,
        cfg.vramReserveMB,
        cfg.frameGenBackend != 0,
        edpe::isRunningInEliteProcess(),
        &EdpeLog);
    auto* object = static_cast<IDXGIFactory1*>(factory);
    void** current_vtable = *reinterpret_cast<void***>(object);
    if (current_vtable && current_vtable[kCreateSwapChain] == reinterpret_cast<void*>(&observedCreateSwapChain)) {
        return;
    }
    const size_t method_count = factoryMethods(object);
    if (!hookObject(object, method_count, kCreateSwapChain,
            reinterpret_cast<void*>(&observedCreateSwapChain))) {
        OutputDebugStringW(L"EDPE: factory observation disabled (allocation failed)\n");
    } else if (method_count >= 25) {
        tableOf(object)->methods[kCreateSwapChainForHwnd] =
            reinterpret_cast<void*>(&observedCreateSwapChainForHwnd);
    }
}

extern "C" unsigned long long WINAPI EdpeObservedPresentCount() {
    return present_count.load(std::memory_order_relaxed);
}

extern "C" BOOL WINAPI EdpeMenuVisible() { return UiMenuVisible(); }
