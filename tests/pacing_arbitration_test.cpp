#include "latency_manager.h"
#include "max_frame_latency.h"
#include "nvapi_reflex_backend.h"

#include <atomic>
#include <cstdio>

namespace {

int fail(int code, const char* msg) {
    std::fprintf(stderr, "pacing_arbitration_test FAILED (%d): %s\n", code, msg);
    return code;
}

void assertSingleOwnerInvariant(const edpe::PacingDecision& d, int code) {
    if (d.runCpuFrameLimiter && d.runVendorSleep) {
        std::fprintf(stderr, "DOUBLE SLEEP INVARIANT VIOLATED at %d\n", code);
        std::exit(code);
    }
    if (d.owner == edpe::PacingOwner::StreamlineReflex && (d.runCpuFrameLimiter || d.runVendorSleep || d.runFgAntiLag2Dx12Sleep)) {
        std::fprintf(stderr, "STREAMLINE DOUBLE SLEEP VIOLATED at %d\n", code);
        std::exit(code);
    }
    if (d.runVendorSleep && d.runFgAntiLag2Dx12Sleep) {
        std::fprintf(stderr, "DX11+DX12 DOUBLE SLEEP VIOLATED at %d\n", code);
        std::exit(code);
    }
}

struct MockDxgiDev1 {
    void** vtable = nullptr;
    std::atomic<ULONG> refCount{1};
    UINT currentLatency = 3;

    static HRESULT STDMETHODCALLTYPE qi(IUnknown* self, REFIID, void** ppv) {
        *ppv = self;
        addRef(self);
        return S_OK;
    }
    static ULONG STDMETHODCALLTYPE addRef(IUnknown* self) {
        return ++reinterpret_cast<MockDxgiDev1*>(self)->refCount;
    }
    static ULONG STDMETHODCALLTYPE release(IUnknown* self) {
        return --reinterpret_cast<MockDxgiDev1*>(self)->refCount;
    }
    static HRESULT STDMETHODCALLTYPE stub(IUnknown*) { return E_NOTIMPL; }
    static HRESULT STDMETHODCALLTYPE setMaxLat(IDXGIDevice1* self, UINT lat) {
        reinterpret_cast<MockDxgiDev1*>(self)->currentLatency = lat;
        return S_OK;
    }
    static HRESULT STDMETHODCALLTYPE getMaxLat(IDXGIDevice1* self, UINT* pLat) {
        *pLat = reinterpret_cast<MockDxgiDev1*>(self)->currentLatency;
        return S_OK;
    }
};

} // namespace

int main() {
    using namespace edpe;

    // 1. Stand-Down overrides everything (PRESENT_TEST, occluded, loading/menu, watchdog).
    {
        PacingFrameContext base{};
        base.manualGameFpsLimit = 90.0f;
        base.requestedLatencyMode = 2;
        base.vendorBackendAvailable = true;

        auto t1 = base;
        t1.isPresentTest = true;
        auto d1 = LatencyManager::arbitrate(t1);
        assertSingleOwnerInvariant(d1, 1);
        if (d1.owner != PacingOwner::StandDown || !d1.standDown || d1.runCpuFrameLimiter || d1.runVendorSleep || !d1.suppressStandaloneVendor) {
            return fail(1, "DXGI_PRESENT_TEST stand-down failed");
        }

        auto t2 = base;
        t2.isOccluded = true;
        auto d2 = LatencyManager::arbitrate(t2);
        assertSingleOwnerInvariant(d2, 2);
        if (d2.owner != PacingOwner::StandDown || !d2.standDown) {
            return fail(2, "Occluded stand-down failed");
        }

        auto t3 = base;
        t3.hasPrimarySceneDepth = false;
        auto d3 = LatencyManager::arbitrate(t3);
        assertSingleOwnerInvariant(d3, 3);
        if (d3.owner != PacingOwner::StandDown || !d3.standDown) {
            return fail(3, "Missing 3D depth loading stand-down failed");
        }

        auto t4 = base;
        t4.isPauseOrModalMenu = true;
        auto d4 = LatencyManager::arbitrate(t4);
        assertSingleOwnerInvariant(d4, 4);
        if (d4.owner != PacingOwner::StandDown || !d4.standDown) {
            return fail(4, "Pause/modal menu stand-down failed");
        }

        auto t5 = base;
        t5.lowFpsWatchdogTriggered = true;
        auto d5 = LatencyManager::arbitrate(t5);
        assertSingleOwnerInvariant(d5, 5);
        if (d5.owner != PacingOwner::StandDown || !d5.standDown) {
            return fail(5, "Low-FPS watchdog stand-down failed");
        }

        // Non-Elite host with no Cobra 3D depth must NOT stand down.
        auto t6 = base;
        t6.isEliteProcess = false;
        t6.hasPrimarySceneDepth = false;
        auto d6 = LatencyManager::arbitrate(t6);
        assertSingleOwnerInvariant(d6, 6);
        if (d6.owner == PacingOwner::StandDown) {
            return fail(6, "Non-Elite host must not stand down due to absent Cobra depth");
        }
    }

    // 2. DLSS-G Active branch: Streamline Reflex owns sleep & cap; standalone & PLAT-03 suppressed.
    {
        PacingFrameContext ctx{};
        ctx.presentedViaFgProxy = true;
        ctx.activeFgBackend = FrameGenerationBackend::NvidiaDlssG;
        ctx.fgMultiplier = 2;
        ctx.requestedLatencyMode = 2;
        ctx.vendorBackendAvailable = true;
        ctx.vrrAutoCap = true;
        ctx.displayRefreshHz = 144.0f;

        const auto d = LatencyManager::arbitrate(ctx);
        assertSingleOwnerInvariant(d, 10);
        if (d.owner != PacingOwner::StreamlineReflex ||
            d.runCpuFrameLimiter || d.runVendorSleep ||
            !d.suppressStandaloneVendor || !d.suppressPlat03 ||
            std::fabs(d.effectiveGameFpsCap - 69.0f) > 0.01f) {
            return fail(10, "DLSS-G branch failed");
        }
    }

    // 3. FSR-FG Active branch: Anti-Lag 2 DX12 owns sleep (maxFPS=0), CPU FrameLimiter owns cap; standalone & PLAT-03 suppressed.
    {
        PacingFrameContext ctx{};
        ctx.presentedViaFgProxy = true;
        ctx.activeFgBackend = FrameGenerationBackend::AmdFsrFg;
        ctx.fgMultiplier = 2;
        ctx.requestedLatencyMode = 1;
        ctx.vendorBackendAvailable = true;
        ctx.fgAntiLag2Dx12Available = true;
        ctx.manualGameFpsLimit = 60.0f;

        const auto d = LatencyManager::arbitrate(ctx);
        assertSingleOwnerInvariant(d, 20);
        if (d.owner != PacingOwner::FsrFgFrameLimiter ||
            !d.runCpuFrameLimiter || d.runVendorSleep || !d.runFgAntiLag2Dx12Sleep ||
            !d.suppressStandaloneVendor || !d.suppressPlat03 ||
            std::fabs(d.effectiveGameFpsCap - 60.0f) > 0.01f) {
            return fail(20, "FSR-FG branch with Anti-Lag 2 DX12 failed");
        }

        // Stand-down must suppress Anti-Lag 2 DX12 sleep too.
        auto ctxTest = ctx;
        ctxTest.isPresentTest = true;
        const auto dTest = LatencyManager::arbitrate(ctxTest);
        if (dTest.runFgAntiLag2Dx12Sleep || dTest.runCpuFrameLimiter || !dTest.standDown) {
            return fail(21, "DXGI_PRESENT_TEST must suppress Anti-Lag 2 DX12 sleep");
        }
    }

    // 4. No-FG branches: 4a Vendor D3D11 vs 4b Fallback PLAT-03 + CPU FrameLimiter.
    {
        PacingFrameContext ctx{};
        ctx.presentedViaFgProxy = false;
        ctx.requestedLatencyMode = 1;
        ctx.vendorBackendAvailable = true;
        ctx.manualGameFpsLimit = 100.0f;

        const auto d4a = LatencyManager::arbitrate(ctx);
        assertSingleOwnerInvariant(d4a, 30);
        if (d4a.owner != PacingOwner::VendorD3D11Backend ||
            !d4a.runVendorSleep || d4a.runCpuFrameLimiter ||
            d4a.suppressStandaloneVendor || !d4a.suppressPlat03) {
            return fail(30, "No-FG vendor backend branch 4a failed");
        }

        // Vendor Off -> 4b CPU FrameLimiter + PLAT-03 unsuppressed.
        ctx.requestedLatencyMode = 0;
        const auto d4b = LatencyManager::arbitrate(ctx);
        assertSingleOwnerInvariant(d4b, 31);
        if (d4b.owner != PacingOwner::CpuFrameLimiter ||
            !d4b.runCpuFrameLimiter || d4b.runVendorSleep ||
            !d4b.suppressStandaloneVendor || d4b.suppressPlat03) {
            return fail(31, "No-FG fallback branch 4b failed");
        }

        // Exhaustive check across all flag combinations: zero double-sleep.
        for (int mask = 0; mask < 128; ++mask) {
            PacingFrameContext c{};
            c.isPresentTest = (mask & 1) != 0;
            c.isOccluded = (mask & 2) != 0;
            c.isPauseOrModalMenu = (mask & 4) != 0;
            c.presentedViaFgProxy = (mask & 8) != 0;
            c.activeFgBackend = (mask & 16) ? FrameGenerationBackend::NvidiaDlssG : FrameGenerationBackend::AmdFsrFg;
            c.requestedLatencyMode = (mask & 32) ? 1 : 0;
            c.vendorBackendAvailable = (mask & 64) != 0;
            c.manualGameFpsLimit = 72.0f;
            const auto dec = LatencyManager::arbitrate(c);
            assertSingleOwnerInvariant(dec, 1000 + mask);
        }
    }

    // 5. Watchdog hysteresis: <15 FPS (>66.67 ms) for >1000 ms triggers, fast frame recovers.
    {
        LatencyWatchdog wd;
        for (int i = 0; i < 10; ++i) {
            if (wd.updateLowFps(80.0f)) return fail(40, "watchdog triggered before 1000 ms");
        }
        // 10 * 80 = 800 ms, next 3 * 80 = 1040 ms -> triggers!
        wd.updateLowFps(80.0f);
        wd.updateLowFps(80.0f);
        if (!wd.updateLowFps(80.0f) || !wd.isTriggered()) {
            return fail(41, "watchdog did not trigger after >1000 ms below 15 FPS");
        }
        if (wd.updateLowFps(16.67f) || wd.isTriggered()) {
            return fail(42, "watchdog did not recover on normal frame");
        }

        // Single 1500 ms hitch must NOT trigger watchdog (< 3 consecutive slow frames).
        wd.reset();
        if (wd.updateLowFps(1500.0f) || wd.isTriggered()) {
            return fail(43, "single 1500 ms hitch must not trigger watchdog");
        }

        // Intentional user cap of 12 FPS (83.3 ms deltas) must NOT trigger watchdog.
        wd.reset();
        for (int i = 0; i < 20; ++i) {
            if (wd.updateLowFps(83.3f, 12.0f)) {
                return fail(44, "intentional 12 FPS user cap triggered watchdog");
            }
        }
    }

    // 6. Live transitions No-FG <-> FSR-FG <-> DLSS-G coordinate PLAT-03 suppression/restoration.
    {
        void* vt[16]{};
        for (auto& s : vt) s = reinterpret_cast<void*>(&MockDxgiDev1::stub);
        vt[0] = reinterpret_cast<void*>(&MockDxgiDev1::qi);
        vt[1] = reinterpret_cast<void*>(&MockDxgiDev1::addRef);
        vt[2] = reinterpret_cast<void*>(&MockDxgiDev1::release);
        vt[12] = reinterpret_cast<void*>(&MockDxgiDev1::setMaxLat);
        vt[13] = reinterpret_cast<void*>(&MockDxgiDev1::getMaxLat);

        MockDxgiDev1 dev{};
        dev.vtable = vt;
        dev.currentLatency = 3;

        auto& plat = MaxFrameLatencyController::instance();
        plat.setConfiguredLatency(1);
        if (!plat.attachDxgiDevice1ForTest(reinterpret_cast<IDXGIDevice1*>(&dev), false, false)) {
            return fail(50, "failed to attach mock device to MaxFrameLatencyController");
        }
        if (dev.currentLatency != 1) return fail(51, "PLAT-03 did not apply latency 1");

        auto& lm = LatencyManager::instance();
        PacingFrameContext ctx{};
        ctx.isEliteProcess = true;
        ctx.hasPrimarySceneDepth = true;

        // No-FG uncapped -> PLAT-03 active (1).
        lm.onPostPresent(ctx, 16.6f);
        if (dev.currentLatency != 1) return fail(52, "No-FG should keep PLAT-03=1");

        // Switch to FSR-FG -> PLAT-03 suppressed (restores 3).
        ctx.presentedViaFgProxy = true;
        ctx.activeFgBackend = FrameGenerationBackend::AmdFsrFg;
        lm.onPostPresent(ctx, 16.6f);
        if (dev.currentLatency != 3) return fail(53, "FSR-FG must suppress PLAT-03 and restore 3");

        // Switch to DLSS-G -> PLAT-03 remains suppressed (3).
        ctx.activeFgBackend = FrameGenerationBackend::NvidiaDlssG;
        lm.onPostPresent(ctx, 16.6f);
        if (dev.currentLatency != 3) return fail(54, "DLSS-G must keep PLAT-03 suppressed");

        // Back to No-FG -> PLAT-03 restored to 1.
        ctx.presentedViaFgProxy = false;
        ctx.activeFgBackend = FrameGenerationBackend::Off;
        lm.onPostPresent(ctx, 16.6f);
        if (dev.currentLatency != 1) return fail(55, "Returning to No-FG must reapply PLAT-03=1");

        plat.setConfiguredLatency(0);
        plat.unhookForTest();
    }

    // 7. FrameLimiter::isEnabled() clears when StreamlineReflex or VendorD3D11Backend owns pacing.
    {
        auto& lm = LatencyManager::instance();
        PacingFrameContext cpuCtx{};
        cpuCtx.isEliteProcess = true;
        cpuCtx.hasPrimarySceneDepth = true;
        cpuCtx.manualGameFpsLimit = 100.0f;
        lm.onPostPresent(cpuCtx, 10.0f);
        if (!FrameLimiter::instance().isEnabled()) {
            return fail(60, "CpuFrameLimiter branch should enable FrameLimiter");
        }

        // Switching to StreamlineReflex must clear FrameLimiter::isEnabled().
        PacingFrameContext slCtx = cpuCtx;
        slCtx.presentedViaFgProxy = true;
        slCtx.activeFgBackend = FrameGenerationBackend::NvidiaDlssG;
        lm.onPostPresent(slCtx, 10.0f);
        if (FrameLimiter::instance().isEnabled()) {
            return fail(61, "StreamlineReflex must disable CPU FrameLimiter::isEnabled()");
        }

        // Switching back to CpuFrameLimiter enables it again.
        lm.onPostPresent(cpuCtx, 10.0f);
        if (!FrameLimiter::instance().isEnabled()) {
            return fail(62, "CpuFrameLimiter did not re-enable FrameLimiter");
        }

        // Switching to VendorD3D11Backend must clear FrameLimiter::isEnabled().
        struct StubDev {
            void** vt;
            static HRESULT STDMETHODCALLTYPE qi(IUnknown*, REFIID, void** p) { if (p) *p = nullptr; return E_NOINTERFACE; }
            static ULONG STDMETHODCALLTYPE addRef(IUnknown*) { return 2; }
            static ULONG STDMETHODCALLTYPE rel(IUnknown*) { return 1; }
        };
        void* stubVt[4]{
            reinterpret_cast<void*>(&StubDev::qi),
            reinterpret_cast<void*>(&StubDev::addRef),
            reinterpret_cast<void*>(&StubDev::rel),
            nullptr
        };
        StubDev sDev{stubVt};
        NvapiReflexOps ops{};
        ops.initialize = [](void*) -> int { return 0; };
        ops.unload = [](void*) -> int { return 0; };
        ops.setSleepMode = [](void*, ID3D11Device*, bool, bool, uint32_t) -> int { return 0; };
        ops.sleep = [](void*, ID3D11Device*) -> int { return 0; };
        ops.setLatencyMarker = [](void*, ID3D11Device*, uint64_t, uint32_t) -> int { return 0; };

        if (!lm.initializeWithBackendForTest(
                std::make_unique<NvidiaReflexD3D11Backend>(ops),
                reinterpret_cast<ID3D11Device*>(&sDev))) {
            return fail(63, "mock vendor backend init failed");
        }
        PacingFrameContext vCtx = cpuCtx;
        vCtx.requestedLatencyMode = 1;
        vCtx.vendorBackendAvailable = true;
        lm.onPostPresent(vCtx, 10.0f);
        if (FrameLimiter::instance().isEnabled()) {
            return fail(64, "VendorD3D11Backend must disable CPU FrameLimiter::isEnabled()");
        }
        lm.shutdown();
        FrameLimiter::instance().configure(0.0f);
    }

    std::printf("pacing_arbitration_test PASSED\n");
    return 0;
}
