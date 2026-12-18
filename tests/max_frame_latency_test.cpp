#include "max_frame_latency.h"

#include <atomic>
#include <cstdio>
#include <cstring>
#include <vector>

namespace {

int fail(int code, const char* msg) {
    std::fprintf(stderr, "max_frame_latency_test FAILED (%d): %s\n", code, msg);
    return code;
}

struct MockDxgiDevice1 {
    void** vtable = nullptr;
    std::atomic<ULONG> refCount{1};
    UINT initialLatency = 3;
    UINT currentLatency = 3;
    std::vector<UINT> setCalls;
    bool failGetLatency = false;

    static HRESULT STDMETHODCALLTYPE qi(IUnknown* self, REFIID, void** ppv) {
        if (!ppv) return E_POINTER;
        *ppv = self;
        addRef(self);
        return S_OK;
    }
    static ULONG STDMETHODCALLTYPE addRef(IUnknown* self) {
        auto* m = reinterpret_cast<MockDxgiDevice1*>(self);
        return ++m->refCount;
    }
    static ULONG STDMETHODCALLTYPE release(IUnknown* self) {
        auto* m = reinterpret_cast<MockDxgiDevice1*>(self);
        return --m->refCount;
    }
    static HRESULT STDMETHODCALLTYPE stub(IUnknown*) { return E_NOTIMPL; }
    static HRESULT STDMETHODCALLTYPE setMaxLatency(IDXGIDevice1* self, UINT maxLatency) {
        auto* m = reinterpret_cast<MockDxgiDevice1*>(self);
        m->setCalls.push_back(maxLatency);
        m->currentLatency = maxLatency;
        return S_OK;
    }
    static HRESULT STDMETHODCALLTYPE getMaxLatency(IDXGIDevice1* self, UINT* pMaxLatency) {
        auto* m = reinterpret_cast<MockDxgiDevice1*>(self);
        if (m->failGetLatency) return E_FAIL;
        if (!pMaxLatency) return E_POINTER;
        *pMaxLatency = m->currentLatency;
        return S_OK;
    }

    IDXGIDevice1* asDxgi1() { return reinterpret_cast<IDXGIDevice1*>(this); }
};

void initSharedVtable(void* (&vt)[16]) {
    for (auto& slot : vt) slot = reinterpret_cast<void*>(&MockDxgiDevice1::stub);
    vt[0] = reinterpret_cast<void*>(&MockDxgiDevice1::qi);
    vt[1] = reinterpret_cast<void*>(&MockDxgiDevice1::addRef);
    vt[2] = reinterpret_cast<void*>(&MockDxgiDevice1::release);
    vt[12] = reinterpret_cast<void*>(&MockDxgiDevice1::setMaxLatency);
    vt[13] = reinterpret_cast<void*>(&MockDxgiDevice1::getMaxLatency);
}

} // namespace

int main() {
    using namespace edpe;

    // 1. Primary capture, Cobra override interception, secondary device passthrough, and restore.
    {
        void* sharedVt[16]{};
        initSharedVtable(sharedVt);

        MockDxgiDevice1 primary{};
        primary.vtable = sharedVt;
        primary.currentLatency = 2; // Cobra initial latency

        MockDxgiDevice1 secondary{};
        secondary.vtable = sharedVt;
        secondary.currentLatency = 3;

        MaxFrameLatencyController ctrl;
        ctrl.setConfiguredLatency(1);

        if (!ctrl.attachDxgiDevice1ForTest(primary.asDxgi1(), false, false)) {
            return fail(1, "attachDxgiDevice1ForTest failed");
        }
        if (primary.refCount.load() != 2) {
            return fail(2, "controller should hold 1 COM ref while attached");
        }
        auto diag = ctrl.diagnostics();
        if (!diag.attached || !diag.active || diag.cobraLatency != 2 || diag.appliedLatency != 1) {
            return fail(3, "initial capture or override mismatch");
        }
        if (primary.currentLatency != 1) {
            return fail(4, "primary device did not receive configured latency 1");
        }

        // Secondary device using the exact same shared vtable must not be latched or overridden!
        if (ctrl.attachDxgiDevice1ForTest(secondary.asDxgi1(), false, false)) {
            return fail(5, "secondary device must be ignored once primary is latched");
        }
        secondary.asDxgi1()->SetMaximumFrameLatency(3);
        if (secondary.currentLatency != 3 || ctrl.diagnostics().cobraLatency != 2) {
            return fail(6, "secondary device call leaked into primary cobraLatency or was overridden");
        }

        // Cobra calls SetMaximumFrameLatency(3) on primary -> updates cobraLatency_ to 3, enforces 1.
        primary.asDxgi1()->SetMaximumFrameLatency(3);
        diag = ctrl.diagnostics();
        if (diag.cobraLatency != 3 || primary.currentLatency != 1) {
            return fail(7, "Cobra SetMaximumFrameLatency(3) was not recorded/overridden");
        }

        // Suppressing (e.g., FG or Reflex active) must restore cobraLatency_ (3).
        ctrl.setSuppressed(true);
        diag = ctrl.diagnostics();
        if (!diag.suppressed || diag.active || primary.currentLatency != 3 || diag.appliedLatency != 3) {
            return fail(8, "setSuppressed(true) did not restore cobraLatency_");
        }

        // Unsuppressing must reapply configuredLatency (1).
        ctrl.setSuppressed(false);
        diag = ctrl.diagnostics();
        if (diag.suppressed || !diag.active || primary.currentLatency != 1) {
            return fail(9, "setSuppressed(false) did not reapply configuredLatency");
        }

        // Setting configuredLatency=0 must restore cobraLatency_ (3).
        ctrl.setConfiguredLatency(0);
        diag = ctrl.diagnostics();
        if (diag.active || primary.currentLatency != 3) {
            return fail(10, "setConfiguredLatency(0) did not restore cobraLatency_");
        }

        // Re-enable 2 and verify detach/unhook restores cobraLatency_ and releases COM ref cleanly.
        ctrl.setConfiguredLatency(2);
        if (primary.currentLatency != 2) {
            return fail(11, "setConfiguredLatency(2) failed");
        }
        ctrl.unhookForTest();
        if (primary.currentLatency != 3) {
            return fail(12, "unhookForTest did not restore cobraLatency_");
        }
        if (primary.refCount.load() != 1) {
            return fail(13, "unhookForTest leaked COM reference");
        }
        if (sharedVt[12] != reinterpret_cast<void*>(&MockDxgiDevice1::setMaxLatency)) {
            return fail(14, "unhookForTest did not restore original vtable slot 12");
        }
    }

    // 2. Fallback cobraLatency_=3 when GetMaximumFrameLatency fails.
    {
        void* vt[16]{};
        initSharedVtable(vt);
        MockDxgiDevice1 dev{};
        dev.vtable = vt;
        dev.failGetLatency = true;

        MaxFrameLatencyController ctrl;
        if (!ctrl.attachDxgiDevice1ForTest(dev.asDxgi1(), false, false)) {
            return fail(20, "attach with failing GetMaximumFrameLatency failed");
        }
        if (ctrl.diagnostics().cobraLatency != 3) {
            return fail(21, "fallback cobraLatency should be 3");
        }
        ctrl.unhookForTest();
    }

    // 3. Wine and RenderDoc bypasses.
    {
        void* vt[16]{};
        initSharedVtable(vt);
        MockDxgiDevice1 dev{};
        dev.vtable = vt;

        MaxFrameLatencyController wineCtrl;
        if (wineCtrl.attachDxgiDevice1ForTest(dev.asDxgi1(), /*isWine=*/true, false) ||
            !wineCtrl.diagnostics().bypassedByEnv || dev.refCount.load() != 1) {
            return fail(30, "Wine bypass failed");
        }

        MaxFrameLatencyController rdocCtrl;
        if (rdocCtrl.attachDxgiDevice1ForTest(dev.asDxgi1(), false, /*renderDocLoaded=*/true) ||
            !rdocCtrl.diagnostics().bypassedByEnv || dev.refCount.load() != 1) {
            return fail(31, "RenderDoc bypass failed");
        }
    }

    return 0;
}
