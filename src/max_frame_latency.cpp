#include "max_frame_latency.h"
#include "log.h"
#include "vtable_hook.h"

#include <algorithm>
#include <cstdio>
#include <cwchar>

namespace edpe {

namespace {

std::atomic<MaxFrameLatencyController*> s_hookController{nullptr};
thread_local int t_internalSetLatencyDepth = 0;

struct ScopedInternalCall {
    int& depth;
    explicit ScopedInternalCall(int& d) : depth(d) { ++depth; }
    ~ScopedInternalCall() { --depth; }
};

bool patchVtableSlotInPlace(void** vtable, size_t slot, void* replacement, void** outOriginal) {
    if (!vtable || !replacement || !outOriginal) return false;
    void* current = safeReadPtrFast(vtable + slot);
    if (!current) return false;
    if (current == replacement) {
        return *outOriginal != nullptr;
    }

    DWORD oldProtect = 0;
    if (!VirtualProtect(vtable + slot, sizeof(void*), PAGE_READWRITE, &oldProtect)) {
        return false;
    }
    void* prev = InterlockedCompareExchangePointer(
        reinterpret_cast<PVOID volatile*>(vtable + slot), replacement, current);
    DWORD ignored = 0;
    VirtualProtect(vtable + slot, sizeof(void*), oldProtect, &ignored);
    if (prev != current) {
        return false;
    }
    *outOriginal = current;
    return true;
}

void restoreVtableSlotInPlace(void** vtable, size_t slot, void* expectedReplacement, void* original) {
    if (!vtable || !expectedReplacement || !original) return;
    void* current = safeReadPtrFast(vtable + slot);
    if (current != expectedReplacement) return;
    DWORD oldProtect = 0;
    if (!VirtualProtect(vtable + slot, sizeof(void*), PAGE_READWRITE, &oldProtect)) {
        return;
    }
    InterlockedCompareExchangePointer(
        reinterpret_cast<PVOID volatile*>(vtable + slot), original, expectedReplacement);
    DWORD ignored = 0;
    VirtualProtect(vtable + slot, sizeof(void*), oldProtect, &ignored);
}

} // namespace

MaxFrameLatencyController& MaxFrameLatencyController::instance() {
    static MaxFrameLatencyController s_controller;
    return s_controller;
}

MaxFrameLatencyController::~MaxFrameLatencyController() {
    MaxFrameLatencyController* expected = this;
    s_hookController.compare_exchange_strong(expected, nullptr, std::memory_order_acq_rel);
}

HRESULT STDMETHODCALLTYPE MaxFrameLatencyController::hookedSetMaximumFrameLatency(
    IDXGIDevice1* self, UINT maxLatency) {
    MaxFrameLatencyController* ctrl = s_hookController.load(std::memory_order_acquire);
    if (ctrl) {
        return ctrl->onHookedSetMaximumFrameLatency(self, maxLatency);
    }
    return E_FAIL;
}

HRESULT MaxFrameLatencyController::onHookedSetMaximumFrameLatency(IDXGIDevice1* self, UINT maxLatency) {
    IDXGIDevice1* latched = nullptr;
    SetMaximumFrameLatencyFn orig = nullptr;
    {
        std::lock_guard<std::mutex> lock(stateMutex_);
        latched = primaryDxgiDev1_;
        orig = origSetMaximumFrameLatency_;
    }
    if (!orig) return E_FAIL;

    if (!self || self != latched || t_internalSetLatencyDepth > 0) {
        return orig(self, maxLatency);
    }

    const unsigned sanitizedCobra = (maxLatency > 0u) ? maxLatency : 3u;
    cobraLatency_.store(sanitizedCobra, std::memory_order_release);

    const unsigned eff = effectiveOverride_.load(std::memory_order_acquire);
    const UINT target = (eff > 0u) ? eff : maxLatency;

    ScopedInternalCall guard(t_internalSetLatencyDepth);
    const HRESULT hr = orig(self, target);
    if (SUCCEEDED(hr)) {
        appliedLatency_.store((target > 0u) ? target : sanitizedCobra, std::memory_order_release);
    }
    return hr;
}

bool MaxFrameLatencyController::attachPrimaryDevice(ID3D11Device* d3d11Device,
                                                    bool isWine,
                                                    bool renderDocLoaded) {
    if (isWine || renderDocLoaded) {
        bypassedByEnv_.store(true, std::memory_order_release);
        return false;
    }
    if (!d3d11Device) return false;

    if (attached_.load(std::memory_order_acquire)) {
        return false;
    }

    IDXGIDevice1* dxgiDev1 = nullptr;
    if (FAILED(d3d11Device->QueryInterface(__uuidof(IDXGIDevice1), reinterpret_cast<void**>(&dxgiDev1))) ||
        !dxgiDev1) {
        return false;
    }

    const bool ok = attachInternal(dxgiDev1, isWine, renderDocLoaded, /*pinModule=*/true);
    dxgiDev1->Release(); // attachInternal took its own ref if latched
    return ok;
}

bool MaxFrameLatencyController::attachDxgiDevice1ForTest(IDXGIDevice1* dxgiDev1,
                                                         bool isWine,
                                                         bool renderDocLoaded) {
    return attachInternal(dxgiDev1, isWine, renderDocLoaded, /*pinModule=*/false);
}

bool MaxFrameLatencyController::attachInternal(IDXGIDevice1* dxgiDev1,
                                               bool isWine,
                                               bool renderDocLoaded,
                                               bool pinModule) {
    if (isWine || renderDocLoaded) {
        bypassedByEnv_.store(true, std::memory_order_release);
        return false;
    }
    if (!dxgiDev1) return false;

    void** vt = nullptr;
    if (!safeReadPtr(dxgiDev1, reinterpret_cast<void**>(&vt)) || !vt) {
        return false;
    }

    if (pinModule) {
        HMODULE selfMod = nullptr;
        if (!GetModuleHandleExW(
                GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                reinterpret_cast<LPCWSTR>(&MaxFrameLatencyController::hookedSetMaximumFrameLatency),
                &selfMod)) {
            EdpeLog(L"EDPE: PLAT-03 unavailable (proxy module cannot be pinned)");
            return false;
        }
    }

    UINT queriedLatency = 3u;
    const HRESULT getHr = dxgiDev1->GetMaximumFrameLatency(&queriedLatency);
    const unsigned initialCobra = (SUCCEEDED(getHr) && queriedLatency > 0u) ? queriedLatency : 3u;

    {
        std::lock_guard<std::mutex> lock(stateMutex_);
        if (primaryDxgiDev1_ != nullptr) {
            return false; // Already latched on primary device; ignore secondary/ReShade devices.
        }

        // Check if another controller already owns the static hook slot.
        MaxFrameLatencyController* expected = nullptr;
        if (!s_hookController.compare_exchange_strong(expected, this, std::memory_order_acq_rel)) {
            if (expected != this) {
                return false;
            }
        }

        void* origPtr = reinterpret_cast<void*>(origSetMaximumFrameLatency_);
        if (!patchVtableSlotInPlace(
                vt,
                kSetMaxFrameLatencySlot,
                reinterpret_cast<void*>(&MaxFrameLatencyController::hookedSetMaximumFrameLatency),
                &origPtr)) {
            MaxFrameLatencyController* selfPtr = this;
            s_hookController.compare_exchange_strong(selfPtr, nullptr, std::memory_order_acq_rel);
            return false;
        }

        dxgiDev1->AddRef();
        primaryDxgiDev1_ = dxgiDev1;
        patchedVtable_ = vt;
        origSetMaximumFrameLatency_ = reinterpret_cast<SetMaximumFrameLatencyFn>(origPtr);
        cobraLatency_.store(initialCobra, std::memory_order_release);
        appliedLatency_.store(initialCobra, std::memory_order_release);
        bypassedByEnv_.store(false, std::memory_order_release);
        attached_.store(true, std::memory_order_release);
    }

    applyEffectiveLatency();

    if (pinModule) {
        wchar_t msg[192]{};
        swprintf_s(msg,
            L"EDPE: PLAT-03 attached to primary IDXGIDevice1=%p (cobraLatency=%u, configured=%u)",
            static_cast<void*>(dxgiDev1), initialCobra, configuredLatency_.load(std::memory_order_relaxed));
        EdpeLog(msg);
    }
    return true;
}

void MaxFrameLatencyController::setConfiguredLatency(unsigned latency) {
    const unsigned clamped = (latency <= 3u) ? latency : 3u;
    const unsigned prev = configuredLatency_.exchange(clamped, std::memory_order_acq_rel);
    if (prev != clamped) {
        applyEffectiveLatency();
    }
}

void MaxFrameLatencyController::setSuppressed(bool suppressed) {
    const bool prev = suppressed_.exchange(suppressed, std::memory_order_acq_rel);
    if (prev != suppressed) {
        applyEffectiveLatency();
    }
}

void MaxFrameLatencyController::applyEffectiveLatency() {
    const bool bypassed = bypassedByEnv_.load(std::memory_order_acquire);
    const bool supp = suppressed_.load(std::memory_order_acquire);
    const unsigned cfgLat = configuredLatency_.load(std::memory_order_acquire);
    const unsigned eff = (!bypassed && !supp && cfgLat > 0u) ? cfgLat : 0u;
    effectiveOverride_.store(eff, std::memory_order_release);

    IDXGIDevice1* dev = nullptr;
    SetMaximumFrameLatencyFn orig = nullptr;
    {
        std::lock_guard<std::mutex> lock(stateMutex_);
        dev = primaryDxgiDev1_;
        orig = origSetMaximumFrameLatency_;
        if (dev && orig) {
            dev->AddRef();
        } else {
            dev = nullptr;
        }
    }
    if (!dev) return;

    const unsigned cobraLat = cobraLatency_.load(std::memory_order_acquire);
    const unsigned target = (eff > 0u) ? eff : ((cobraLat > 0u) ? cobraLat : 3u);

    HRESULT hr = S_OK;
    {
        ScopedInternalCall guard(t_internalSetLatencyDepth);
        hr = orig(dev, target);
    }
    if (SUCCEEDED(hr)) {
        appliedLatency_.store(target, std::memory_order_release);
    }
    dev->Release();
}

void MaxFrameLatencyController::detachPrimaryDevice() {
    IDXGIDevice1* dev = nullptr;
    SetMaximumFrameLatencyFn orig = nullptr;
    const unsigned cobraLat = cobraLatency_.load(std::memory_order_acquire);
    {
        std::lock_guard<std::mutex> lock(stateMutex_);
        dev = primaryDxgiDev1_;
        orig = origSetMaximumFrameLatency_;
        primaryDxgiDev1_ = nullptr;
        attached_.store(false, std::memory_order_release);
        effectiveOverride_.store(0u, std::memory_order_release);
    }

    if (dev) {
        if (orig) {
            const unsigned restoreLat = (cobraLat > 0u) ? cobraLat : 3u;
            ScopedInternalCall guard(t_internalSetLatencyDepth);
            orig(dev, restoreLat);
            appliedLatency_.store(restoreLat, std::memory_order_release);
        }
        dev->Release();
    }
}

void MaxFrameLatencyController::unhookForTest() {
    detachPrimaryDevice();
    void** vt = nullptr;
    SetMaximumFrameLatencyFn orig = nullptr;
    {
        std::lock_guard<std::mutex> lock(stateMutex_);
        vt = patchedVtable_;
        orig = origSetMaximumFrameLatency_;
        patchedVtable_ = nullptr;
        origSetMaximumFrameLatency_ = nullptr;
    }
    if (vt && orig) {
        restoreVtableSlotInPlace(
            vt,
            kSetMaxFrameLatencySlot,
            reinterpret_cast<void*>(&MaxFrameLatencyController::hookedSetMaximumFrameLatency),
            reinterpret_cast<void*>(orig));
    }
    MaxFrameLatencyController* expected = this;
    s_hookController.compare_exchange_strong(expected, nullptr, std::memory_order_acq_rel);
}

MaxFrameLatencyDiagnostics MaxFrameLatencyController::diagnostics() const {
    MaxFrameLatencyDiagnostics d{};
    d.attached = attached_.load(std::memory_order_acquire);
    d.bypassedByEnv = bypassedByEnv_.load(std::memory_order_acquire);
    d.suppressed = suppressed_.load(std::memory_order_acquire);
    d.configuredLatency = configuredLatency_.load(std::memory_order_acquire);
    d.cobraLatency = cobraLatency_.load(std::memory_order_acquire);
    d.appliedLatency = appliedLatency_.load(std::memory_order_acquire);
    d.active = d.attached && !d.bypassedByEnv && !d.suppressed && d.configuredLatency > 0u;
    return d;
}

} // namespace edpe
