#include "amd_antilag2_backend.h"
#include "config.h"
#include "latency_manager.h"
#include "nvapi_reflex_backend.h"

#include <d3d11.h>

#include <atomic>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {

int fail(int code, const char* msg) {
    std::fprintf(stderr, "latency_backend_test FAILED (%d): %s\n", code, msg);
    return code;
}

// Minimal COM stub for ID3D11Device* (only AddRef/Release used by backends).
struct StubD3D11Device {
    void** vtable = nullptr;
    std::atomic<ULONG> refCount{1};

    static HRESULT STDMETHODCALLTYPE qi(IUnknown*, REFIID, void** ppv) {
        if (ppv) *ppv = nullptr;
        return E_NOINTERFACE;
    }
    static ULONG STDMETHODCALLTYPE addRef(IUnknown* self) {
        return ++reinterpret_cast<StubD3D11Device*>(self)->refCount;
    }
    static ULONG STDMETHODCALLTYPE release(IUnknown* self) {
        return --reinterpret_cast<StubD3D11Device*>(self)->refCount;
    }

    ID3D11Device* asDevice() { return reinterpret_cast<ID3D11Device*>(this); }
};

void initStubDeviceVtable(void* (&vt)[4]) {
    vt[0] = reinterpret_cast<void*>(&StubD3D11Device::qi);
    vt[1] = reinterpret_cast<void*>(&StubD3D11Device::addRef);
    vt[2] = reinterpret_cast<void*>(&StubD3D11Device::release);
    vt[3] = nullptr;
}

struct MockNvState {
    std::mutex mu;
    int initCalls = 0;
    int unloadCalls = 0;
    int sleepCalls = 0;
    int setSleepModeCalls = 0;
    bool lastLowLatency = false;
    bool lastBoost = false;
    uint32_t lastMinIntervalUs = 0;
    int failInitStatus = 0;
    int failSleepStatus = 0;
    std::vector<std::string> events;
    std::atomic<uint64_t> activeMarkers{0};

    static int initFn(void* ctx) {
        auto* s = static_cast<MockNvState*>(ctx);
        std::lock_guard<std::mutex> lock(s->mu);
        ++s->initCalls;
        return s->failInitStatus;
    }
    static int unloadFn(void* ctx) {
        auto* s = static_cast<MockNvState*>(ctx);
        std::lock_guard<std::mutex> lock(s->mu);
        ++s->unloadCalls;
        return 0;
    }
    static int setSleepModeFn(void* ctx, ID3D11Device*, bool ll, bool boost, uint32_t minUs) {
        auto* s = static_cast<MockNvState*>(ctx);
        std::lock_guard<std::mutex> lock(s->mu);
        ++s->setSleepModeCalls;
        s->lastLowLatency = ll;
        s->lastBoost = boost;
        s->lastMinIntervalUs = minUs;
        s->events.push_back(ll ? (boost ? "SetSleepMode(Boost)" : "SetSleepMode(On)") : "SetSleepMode(Off)");
        return 0;
    }
    static int sleepFn(void* ctx, ID3D11Device*) {
        auto* s = static_cast<MockNvState*>(ctx);
        std::lock_guard<std::mutex> lock(s->mu);
        ++s->sleepCalls;
        s->events.push_back("Sleep");
        return s->failSleepStatus;
    }
    static int markerFn(void* ctx, ID3D11Device*, uint64_t frameId, uint32_t markerType) {
        auto* s = static_cast<MockNvState*>(ctx);
        s->activeMarkers.fetch_add(1, std::memory_order_relaxed);
        std::lock_guard<std::mutex> lock(s->mu);
        char buf[64]{};
        std::snprintf(buf, sizeof(buf), "Marker(%u,%llu)", markerType, static_cast<unsigned long long>(frameId));
        s->events.push_back(buf);
        return 0;
    }
    static int getLatencyFn(void*, ID3D11Device*, edpe::LatencyTelemetry* outTel) {
        if (!outTel) return -1;
        outTel->hasDriverTimingBreakdown = true;
        outTel->simulationMs = 1.2f;
        outTel->renderSubmitMs = 0.8f;
        outTel->driverQueueMs = 0.5f;
        outTel->gpuRenderMs = 4.5f;
        outTel->totalPipelineLatencyMs = 7.0f;
        return 0;
    }
};

edpe::NvapiReflexOps makeNvOps(MockNvState* st) {
    edpe::NvapiReflexOps ops{};
    ops.ctx = st;
    ops.initialize = &MockNvState::initFn;
    ops.unload = &MockNvState::unloadFn;
    ops.setSleepMode = &MockNvState::setSleepModeFn;
    ops.sleep = &MockNvState::sleepFn;
    ops.setLatencyMarker = &MockNvState::markerFn;
    ops.getLatency = &MockNvState::getLatencyFn;
    return ops;
}

struct MockAmdState {
    int initCalls = 0;
    int deinitCalls = 0;
    int updateCalls = 0;
    bool lastEnabled = false;
    unsigned int lastMaxFps = 0;
    HRESULT failInitHr = S_OK;
    std::vector<std::pair<bool, unsigned int>> updates;

    static HRESULT initFn(void* ctx) {
        auto* s = static_cast<MockAmdState*>(ctx);
        ++s->initCalls;
        return s->failInitHr;
    }
    static ULONG deinitFn(void* ctx) {
        auto* s = static_cast<MockAmdState*>(ctx);
        ++s->deinitCalls;
        return 0;
    }
    static HRESULT updateFn(void* ctx, bool enabled, unsigned int maxFPS) {
        auto* s = static_cast<MockAmdState*>(ctx);
        ++s->updateCalls;
        s->lastEnabled = enabled;
        s->lastMaxFps = maxFPS;
        s->updates.emplace_back(enabled, maxFPS);
        return S_OK;
    }
};

edpe::AntiLag2Dx11Ops makeAmdOps(MockAmdState* st) {
    edpe::AntiLag2Dx11Ops ops{};
    ops.ctx = st;
    ops.initialize = &MockAmdState::initFn;
    ops.deinitialize = &MockAmdState::deinitFn;
    ops.update = &MockAmdState::updateFn;
    return ops;
}

} // namespace

int main() {
    using namespace edpe;

    void* stubVt[4]{};
    initStubDeviceVtable(stubVt);
    StubD3D11Device stubDev{};
    stubDev.vtable = stubVt;

    // 1. Mock NVAPI Reflex: strict marker order, InputSample deduplication, PRESENT_TEST skip,
    //    FG stand-down, GetLatency telemetry, and mid-session fail-open.
    {
        MockNvState st{};
        LatencyManager mgr;
        auto backend = std::make_unique<NvidiaReflexD3D11Backend>(makeNvOps(&st));
        if (!mgr.initializeWithBackendForTest(std::move(backend), stubDev.asDevice())) {
            return fail(1, "mock NVAPI initialize failed");
        }
        if (stubDev.refCount.load() != 2) return fail(2, "NVAPI backend should hold 1 device ref");

        PacingFrameContext ctx{};
        ctx.isEliteProcess = true;
        ctx.hasPrimarySceneDepth = true;
        ctx.requestedLatencyMode = 2; // On + Boost
        ctx.vendorBackendAvailable = true;
        ctx.manualGameFpsLimit = 100.0f;

        // Frame 1 tail: Sleep -> SimulationStart -> frameId=1 published.
        const auto d1 = mgr.onPostPresent(ctx, 16.0f);
        if (d1.owner != PacingOwner::VendorD3D11Backend || !d1.runVendorSleep || d1.runCpuFrameLimiter) {
            return fail(3, "NVAPI should own pacing on frame 1");
        }

        // Deduplicated InputSample: 5 calls -> only 1 marker emitted for frame 1!
        for (int i = 0; i < 5; ++i) mgr.notifyInputSample();

        // RenderSubmitStart -> SimulationEnd + RenderSubmitStart
        mgr.onRenderSubmitStart();
        mgr.onRenderSubmitStart(); // duplicate on same frame must be ignored

        // PrePresent -> RenderSubmitEnd + PresentStart
        mgr.onPrePresent(false, false);

        // DXGI_PRESENT_TEST must be skipped without disturbing active markers or sleeping!
        auto testCtx = ctx;
        testCtx.isPresentTest = true;
        mgr.onPrePresent(false, true);
        const auto dTest = mgr.onPostPresent(testCtx, 1.0f);
        if (dTest.owner != PacingOwner::StandDown || dTest.runVendorSleep) {
            return fail(4, "DXGI_PRESENT_TEST did not stand down");
        }

        // Frame 2 tail: PresentEnd(1) -> Sleep -> SimulationStart(2)
        mgr.onPostPresent(ctx, 10.0f);

        // Verify strict marker sequence:
        // SetSleepMode(Off probe), SetSleepMode(Boost), Sleep, Marker(0=SimStart,1),
        // Marker(6=InputSample,1), Marker(1=SimEnd,1), Marker(2=RSStart,1),
        // Marker(3=RSEnd,1), Marker(4=PresStart,1), Marker(5=PresEnd,1), Sleep, Marker(0,2)
        const std::vector<std::string> expected = {
            "SetSleepMode(Off)",
            "SetSleepMode(Boost)",
            "Sleep",
            "Marker(0,1)",
            "Marker(6,1)",
            "Marker(1,1)",
            "Marker(2,1)",
            "Marker(3,1)",
            "Marker(4,1)",
            "Marker(5,1)",
            "Sleep",
            "Marker(0,2)"
        };
        if (st.events != expected) {
            std::fprintf(stderr, "Expected %zu events, got %zu:\n", expected.size(), st.events.size());
            for (const auto& e : st.events) std::fprintf(stderr, "  %s\n", e.c_str());
            return fail(5, "NVAPI marker ordering mismatch");
        }
        if (st.lastMinIntervalUs != 10000u) {
            return fail(6, "100 FPS minimumIntervalUs should be 10000 us");
        }

        // Query telemetry.
        const auto tel = mgr.queryTelemetry();
        if (!tel.active || !tel.hasDriverTimingBreakdown ||
            std::fabs(tel.driverQueueMs - 0.5f) > 0.01f ||
            std::fabs(tel.totalPipelineLatencyMs - 7.0f) > 0.01f) {
            return fail(7, "NVAPI GetLatency telemetry mismatch");
        }

        // FG activation stands down standalone NVAPI Reflex (SetSleepMode(Off)).
        auto fgCtx = ctx;
        fgCtx.presentedViaFgProxy = true;
        fgCtx.activeFgBackend = FrameGenerationBackend::NvidiaDlssG;
        const auto dFg = mgr.onPostPresent(fgCtx, 8.0f);
        if (dFg.owner != PacingOwner::StreamlineReflex || st.lastLowLatency) {
            return fail(8, "FG activation did not stand down standalone Reflex");
        }

        // Re-enable Reflex, then inject Sleep failure -> must fail open cleanly!
        mgr.onPostPresent(ctx, 10.0f);
        st.failSleepStatus = -5;
        const auto dFail = mgr.onPostPresent(ctx, 10.0f);
        if (dFail.owner != PacingOwner::CpuFrameLimiter || mgr.isBackendAvailable() || st.lastLowLatency) {
            return fail(9, "NVAPI Sleep failure did not fail open to fallback FrameLimiter");
        }

        mgr.shutdown();
        if (st.initCalls != 1 || st.unloadCalls != 1 || stubDev.refCount.load() != 1) {
            return fail(10, "NVAPI 1:1 Initialize/Unload or device refcount mismatch");
        }
    }

    // 2. Multithreaded InputSample + repeated shutdown() stress test (zero UAF / deadlock).
    {
        LatencyManager stressMgr;
        std::atomic<bool> stopWorker{false};
        std::thread inputWorker([&]() {
            while (!stopWorker.load(std::memory_order_acquire)) {
                stressMgr.notifyInputSample();
            }
        });

        for (int iter = 0; iter < 25; ++iter) {
            MockNvState st{};
            auto b = std::make_unique<NvidiaReflexD3D11Backend>(makeNvOps(&st));
            if (!stressMgr.initializeWithBackendForTest(std::move(b), stubDev.asDevice())) {
                stopWorker.store(true, std::memory_order_release);
                inputWorker.join();
                return fail(20, "stress initialize failed");
            }
            PacingFrameContext ctx{};
            ctx.isEliteProcess = true;
            ctx.hasPrimarySceneDepth = true;
            ctx.requestedLatencyMode = 1;
            ctx.vendorBackendAvailable = true;
            stressMgr.onPostPresent(ctx, 16.0f);
            std::this_thread::yield();
            stressMgr.shutdown();
            // After shutdown returns, no further marker callbacks may touch `st` on stack!
            const uint64_t afterCount = st.activeMarkers.load(std::memory_order_acquire);
            std::this_thread::yield();
            if (st.activeMarkers.load(std::memory_order_acquire) != afterCount) {
                stopWorker.store(true, std::memory_order_release);
                inputWorker.join();
                return fail(21, "InputSample callback ran after shutdown() returned!");
            }
        }

        stopWorker.store(true, std::memory_order_release);
        inputWorker.join();
    }

    // 3. Mock AMD Anti-Lag 2 DX11: single Update per frame, OnBoost->On, setMarker no-op,
    //    FG stand-down Update(false, 0), and fail-open on missing amdxx64.dll.
    {
        MockAmdState amdSt{};
        LatencyManager amdMgr;
        auto amdBackend = std::make_unique<AmdAntiLag2D3D11Backend>(makeAmdOps(&amdSt));
        if (!amdMgr.initializeWithBackendForTest(std::move(amdBackend), stubDev.asDevice())) {
            return fail(30, "mock AMD Anti-Lag 2 initialize failed");
        }

        PacingFrameContext ctx{};
        ctx.isEliteProcess = true;
        ctx.hasPrimarySceneDepth = true;
        ctx.requestedLatencyMode = 2; // OnBoost maps to On on AMD
        ctx.vendorBackendAvailable = true;
        ctx.manualGameFpsLimit = 120.0f;

        const auto d1 = amdMgr.onPostPresent(ctx, 8.3f);
        if (d1.owner != PacingOwner::VendorD3D11Backend || amdSt.updateCalls != 1 ||
            !amdSt.lastEnabled || amdSt.lastMaxFps != 120u) {
            return fail(31, "AMD Anti-Lag 2 transition must call Update(true, 120) exactly once (no double-sleep)");
        }
        const auto tel = amdMgr.queryTelemetry();
        if (tel.activeMode != LatencyMode::On || !tel.active) {
            return fail(32, "AMD Anti-Lag 2 OnBoost should map to LatencyMode::On");
        }

        // setMarker is explicit no-op; must not crash or touch updateCalls.
        amdMgr.notifyInputSample();
        amdMgr.onRenderSubmitStart();
        amdMgr.onPrePresent(false, false);

        // FG activation stands down Anti-Lag 2 DX11 via Update(false, 0).
        ctx.presentedViaFgProxy = true;
        ctx.activeFgBackend = FrameGenerationBackend::AmdFsrFg;
        amdMgr.onPostPresent(ctx, 8.3f);
        if (amdSt.lastEnabled || amdSt.lastMaxFps != 0u) {
            return fail(33, "FG activation did not stand down Anti-Lag 2 DX11");
        }

        amdMgr.shutdown();
        if (amdSt.deinitCalls != 1) {
            return fail(34, "AMD Anti-Lag 2 DeInitialize not called on shutdown");
        }

        // Real AmdAntiLag2D3D11Backend without amdxx64.dll loaded in test host must fail open cleanly.
        AmdAntiLag2D3D11Backend realAmd;
        if (realAmd.initialize(stubDev.asDevice(), nullptr) || realAmd.isAvailable() ||
            realAmd.unavailableReason()[0] == L'\0') {
            return fail(35, "real AmdAntiLag2D3D11Backend should fail open cleanly when amdxx64.dll is absent");
        }
    }

    // 4. [Latency] config round-trip, clamping, and ReflexBoost backward-compat migration.
    {
        const std::filesystem::path tmpIni =
            std::filesystem::temp_directory_path() / L"edpe_phase17_config_test.ini";
        std::error_code ec;
        std::filesystem::remove(tmpIni, ec);

        // 4a. Legacy config: [Latency] absent, [FrameGeneration] ReflexBoost=1 -> preserved!
        {
            std::ofstream out(tmpIni, std::ios::binary | std::ios::trunc);
            out << "[FrameGeneration]\r\nReflexBoost=1\r\n";
        }
        Config cfgLegacy{};
        cfgLegacy.loadFrom(tmpIni.wstring());
        if (cfgLegacy.latencyMode != 0 || !cfgLegacy.frameGenReflexBoost ||
            cfgLegacy.latencyD3d11FlipModel != Config::defaultD3d11FlipModelEnabled() ||
            cfgLegacy.latencyFlipBufferCount != 2 ||
            cfgLegacy.latencyMaxFrameLatency != 0 || cfgLegacy.latencyFlashIndicator ||
            cfgLegacy.frameLimiterVrrAutoCap || !cfgLegacy.frameLimiterStandDownOnLoading) {
            return fail(40, "legacy config defaults or ReflexBoost preservation failed");
        }

        // 4a-optout. Explicit D3D11FlipModel=0 must disable Flip Model even on supported Windows 10/11.
        {
            std::ofstream out(tmpIni, std::ios::binary | std::ios::trunc);
            out << "[Latency]\r\nD3D11FlipModel=0\r\n";
        }
        Config cfgOptOut{};
        cfgOptOut.loadFrom(tmpIni.wstring());
        if (cfgOptOut.latencyD3d11FlipModel) {
            return fail(43, "explicit D3D11FlipModel=0 opt-out failed");
        }

        // 4b. Mode=2 synchronizes ReflexBoost=1, and out-of-range values clamp cleanly.
        {
            std::ofstream out(tmpIni, std::ios::binary | std::ios::trunc);
            out << "[FrameGeneration]\r\nReflexBoost=0\r\n"
                << "[FrameLimiter]\r\nVrrAutoCap=1\r\nStandDownOnLoading=0\r\n"
                << "[Latency]\r\nMode=2\r\nD3D11FlipModel=1\r\nFlipBufferCount=9\r\nMaxFrameLatency=9\r\nFlashIndicator=1\r\n";
        }
        Config cfgSync{};
        cfgSync.loadFrom(tmpIni.wstring());
        if (cfgSync.latencyMode != 2 || !cfgSync.frameGenReflexBoost ||
            !cfgSync.latencyD3d11FlipModel || cfgSync.latencyFlipBufferCount != 3 ||
            cfgSync.latencyMaxFrameLatency != 3 || !cfgSync.latencyFlashIndicator ||
            !cfgSync.frameLimiterVrrAutoCap || cfgSync.frameLimiterStandDownOnLoading) {
            return fail(41, "Mode=2 ReflexBoost sync or clamping failed");
        }

        // 4c. saveTo + reload round-trip.
        cfgSync.saveTo(tmpIni.wstring());
        Config cfgReload{};
        cfgReload.loadFrom(tmpIni.wstring());
        if (cfgReload.latencyMode != 2 || cfgReload.latencyFlipBufferCount != 3 ||
            cfgReload.latencyMaxFrameLatency != 3 || !cfgReload.latencyFlashIndicator ||
            !cfgReload.frameLimiterVrrAutoCap || cfgReload.frameLimiterStandDownOnLoading) {
            return fail(42, "config saveTo/loadFrom round-trip failed");
        }

        std::filesystem::remove(tmpIni, ec);
    }

    // 5. Paired RenderSubmit markers when onPrePresent() runs without onRenderSubmitStart(),
    //    no redundant SetSleepMode(Off) on Mode=0 / DLSS-G Frame 1, and onProcessExit() safety.
    {
        MockNvState st{};
        {
            LatencyManager mgr;
            auto backend = std::make_unique<NvidiaReflexD3D11Backend>(makeNvOps(&st));
            if (!mgr.initializeWithBackendForTest(std::move(backend), stubDev.asDevice())) {
                return fail(50, "Step 5 mock NVAPI initialize failed");
            }

            // Mode=0 on Frame 1 must not emit a redundant SetSleepMode(Off) beyond the initial probe.
            PacingFrameContext offCtx{};
            offCtx.isEliteProcess = true;
            offCtx.hasPrimarySceneDepth = true;
            offCtx.requestedLatencyMode = 0;
            offCtx.vendorBackendAvailable = true;
            mgr.onPostPresent(offCtx, 16.0f);
            if (st.setSleepModeCalls != 1) {
                return fail(51, "Mode=0 after initialize emitted redundant SetSleepMode(Off)");
            }

            // Enable On mode, skip onRenderSubmitStart(), and call onPrePresent().
            PacingFrameContext onCtx = offCtx;
            onCtx.requestedLatencyMode = 1;
            mgr.onPostPresent(onCtx, 16.0f);
            mgr.onPrePresent(false, false);
            mgr.onPostPresent(onCtx, 16.0f);

            const std::vector<std::string> expectedPaired = {
                "SetSleepMode(Off)",
                "SetSleepMode(On)",
                "Sleep",
                "Marker(0,2)",
                "Marker(1,2)",
                "Marker(2,2)",
                "Marker(3,2)",
                "Marker(4,2)",
                "Marker(5,2)",
                "Sleep",
                "Marker(0,3)"
            };
            if (st.events != expectedPaired) {
                return fail(52, "onPrePresent() without onRenderSubmitStart() did not emit paired markers");
            }

            // Simulate DLL_PROCESS_DETACH with lpvReserved != nullptr: destructor must skip unload/setSleepMode.
            mgr.onProcessExit();
        }
        if (st.unloadCalls != 0 || st.setSleepModeCalls != 2) {
            return fail(53, "onProcessExit() did not suppress unload/SetSleepMode on destruction");
        }
    }

    std::printf("latency_backend_test PASSED\n");
    return 0;
}
