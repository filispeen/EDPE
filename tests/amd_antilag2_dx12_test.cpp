#include "amd_antilag2_backend.h"
#include "amd_antilag2_dx12_backend.h"
#include "latency_manager.h"

#include <cmath>
#include <cstdio>
#include <memory>
#include <vector>

namespace {

int fail(int code, const char* msg) {
    std::fprintf(stderr, "amd_antilag2_dx12_test FAILED (%d): %s\n", code, msg);
    return code;
}

struct MockAl2Dx12State {
    HRESULT initHr = S_OK;
    HRESULT updateHr = S_OK;
    HRESULT markEndHr = S_OK;
    HRESULT regHr = S_OK;

    int initCalls = 0;
    int deinitCalls = 0;
    int updateCalls = 0;
    int markEndCalls = 0;
    int regCalls = 0;

    ID3D12Device* lastDevice = nullptr;
    bool lastEnabled = false;
    unsigned int lastMaxFps = 999u;
    bool sawNonZeroMaxFps = false;
    bool lastRegEnabled = false;
    void* lastRegCtx = nullptr;
    std::vector<int> eventLog; // 1=dx11_disable, 2=dx12_enable_update, 3=dx12_disable, 4=dx11_enable_update

    static HRESULT init(void* ctx, ID3D12Device* dev) {
        auto* s = static_cast<MockAl2Dx12State*>(ctx);
        ++s->initCalls;
        s->lastDevice = dev;
        return s->initHr;
    }
    static ULONG deinit(void* ctx) {
        auto* s = static_cast<MockAl2Dx12State*>(ctx);
        ++s->deinitCalls;
        return 0u;
    }
    static HRESULT update(void* ctx, bool enabled, unsigned int maxFps) {
        auto* s = static_cast<MockAl2Dx12State*>(ctx);
        ++s->updateCalls;
        s->lastEnabled = enabled;
        s->lastMaxFps = maxFps;
        if (maxFps != 0u) s->sawNonZeroMaxFps = true;
        s->eventLog.push_back(enabled ? 2 : 3);
        return s->updateHr;
    }
    static HRESULT markEnd(void* ctx) {
        auto* s = static_cast<MockAl2Dx12State*>(ctx);
        ++s->markEndCalls;
        return s->markEndHr;
    }
    static HRESULT regSc(void* ctx, IDXGISwapChain*, void* nativeCtx, bool enabled) {
        auto* s = static_cast<MockAl2Dx12State*>(ctx);
        ++s->regCalls;
        s->lastRegCtx = nativeCtx;
        s->lastRegEnabled = enabled;
        return s->regHr;
    }
};

struct MockAl2Dx11State {
    int initCalls = 0;
    int deinitCalls = 0;
    int updateCalls = 0;
    bool lastEnabled = false;
    unsigned int lastMaxFps = 0u;
    std::vector<int>* sharedLog = nullptr;

    static HRESULT init(void* ctx) {
        ++static_cast<MockAl2Dx11State*>(ctx)->initCalls;
        return S_OK;
    }
    static ULONG deinit(void* ctx) {
        ++static_cast<MockAl2Dx11State*>(ctx)->deinitCalls;
        return 0u;
    }
    static HRESULT update(void* ctx, bool enabled, unsigned int maxFps) {
        auto* s = static_cast<MockAl2Dx11State*>(ctx);
        ++s->updateCalls;
        s->lastEnabled = enabled;
        s->lastMaxFps = maxFps;
        if (s->sharedLog) s->sharedLog->push_back(enabled ? 4 : 1);
        return S_OK;
    }
};

} // namespace

int main() {
    using namespace edpe;
    auto* fakeDev11 = reinterpret_cast<ID3D11Device*>(static_cast<uintptr_t>(0x11110000));
    auto* fakeDev12 = reinterpret_cast<ID3D12Device*>(static_cast<uintptr_t>(0x12120000));
    auto* fakeSwapChain = reinterpret_cast<IDXGISwapChain*>(static_cast<uintptr_t>(0x5C5C0000));

    // 1. Fail-open when d3d12Dev == nullptr.
    {
        MockAl2Dx12State st{};
        AntiLag2Dx12Ops ops{&st, &MockAl2Dx12State::init, &MockAl2Dx12State::deinit,
                            &MockAl2Dx12State::update, &MockAl2Dx12State::markEnd,
                            &MockAl2Dx12State::regSc};
        AmdAntiLag2D3D12Backend b(ops);
        if (b.initialize(fakeDev11, nullptr)) return fail(1, "Null D3D12 device must fail initialize");
        if (b.isAvailable() || st.initCalls != 0) return fail(2, "Null D3D12 device must not invoke driver init");
        if (!b.unavailableReason() || b.unavailableReason()[0] == L'\0') {
            return fail(3, "Null D3D12 device must set unavailableReason");
        }
    }

    // 2. Fail-open when driver reports unsupported (E_HANDLE / E_NOINTERFACE).
    {
        MockAl2Dx12State st{};
        st.initHr = E_HANDLE;
        AntiLag2Dx12Ops ops{&st, &MockAl2Dx12State::init, &MockAl2Dx12State::deinit,
                            &MockAl2Dx12State::update, &MockAl2Dx12State::markEnd,
                            &MockAl2Dx12State::regSc};
        AmdAntiLag2D3D12Backend b(ops);
        if (b.initialize(fakeDev11, fakeDev12)) return fail(4, "Unsupported driver must fail open");
        if (b.isAvailable()) return fail(5, "Backend must not be available after init failure");
        b.configure(LatencyMode::On, 120.0f, true);
        b.markEndOfFrameRendering();
        b.sleep(1);
        if (st.updateCalls != 0 || st.markEndCalls != 0) return fail(6, "Failed backend must not call update/markEnd");
    }

    // 3. Happy path + AntiLag2-SDK#3 invariant (maxFPS == 0 even when GameFpsLimit > 0).
    {
        MockAl2Dx12State st{};
        AntiLag2Dx12Ops ops{&st, &MockAl2Dx12State::init, &MockAl2Dx12State::deinit,
                            &MockAl2Dx12State::update, &MockAl2Dx12State::markEnd,
                            &MockAl2Dx12State::regSc};
        AmdAntiLag2D3D12Backend b(ops);
        if (!b.initialize(fakeDev11, fakeDev12)) return fail(10, "Happy path initialize failed");
        if (b.kind() != LatencyBackendKind::AmdAntiLag2D3D12) return fail(11, "Unexpected backend kind");
        if (st.lastDevice != fakeDev12) return fail(12, "D3D12 device pointer mismatch");

        // Configure OnBoost with 90 FPS cap -> must map to On, maxFPS = 0, ownsFrameCap = false.
        b.configure(LatencyMode::OnBoost, 90.0f, /*fgActive=*/true);
        if (FAILED(b.registerWithFsrSwapChain(fakeSwapChain, true))) return fail(13, "registerWithFsrSwapChain failed");
        if (st.regCalls != 1 || !st.lastRegEnabled || st.lastRegCtx == nullptr) {
            return fail(14, "Swapchain private data registration mismatch");
        }
        b.markEndOfFrameRendering();
        b.sleep(1);

        if (st.markEndCalls != 1) return fail(15, "MarkEndOfFrameRendering not called");
        if (st.updateCalls != 1 || !st.lastEnabled || st.lastMaxFps != 0u || st.sawNonZeroMaxFps) {
            return fail(16, "AntiLag2-SDK#3 maxFPS == 0 invariant violated");
        }

        const LatencyTelemetry tel = b.queryTelemetry();
        if (!tel.available || !tel.active || tel.ownsFrameCap ||
            tel.activeBackend != LatencyBackendKind::AmdAntiLag2D3D12 ||
            tel.activeMode != LatencyMode::On) {
            return fail(17, "Telemetry mismatch for active AmdAntiLag2D3D12Backend");
        }

        // Arbitrate with GameFpsLimit = 90 under FSR FG -> CPU FrameLimiter keeps cap ownership.
        PacingFrameContext ctx{};
        ctx.presentedViaFgProxy = true;
        ctx.activeFgBackend = FrameGenerationBackend::AmdFsrFg;
        ctx.fgMultiplier = 2;
        ctx.requestedLatencyMode = 2;
        ctx.fgAntiLag2Dx12Available = true;
        ctx.manualGameFpsLimit = 90.0f;
        const PacingDecision dec = LatencyManager::arbitrate(ctx);
        if (!dec.runCpuFrameLimiter || !dec.runFgAntiLag2Dx12Sleep || dec.runVendorSleep ||
            !dec.suppressStandaloneVendor || !dec.suppressPlat03 ||
            std::fabs(dec.effectiveGameFpsCap - 90.0f) > 0.01f) {
            return fail(18, "FSR-FG arbitration failed to pair AntiLag2DX12 sleep with FrameLimiter cap");
        }

        // Stand-down when fgActive becomes false -> Update(false, 0) called immediately.
        b.configure(LatencyMode::On, 90.0f, /*fgActive=*/false);
        if (st.updateCalls != 2 || st.lastEnabled || st.lastMaxFps != 0u) {
            return fail(19, "Stand-down did not emit Update(false, 0)");
        }
        b.registerWithFsrSwapChain(fakeSwapChain, false);
        if (st.lastRegEnabled || st.lastRegCtx != nullptr) {
            return fail(20, "Swapchain private data unregister failed");
        }

        b.shutdown();
        if (st.deinitCalls != 1) return fail(21, "Shutdown did not call DeInitialize");
    }

    // 4. Transition ordering: No-FG (AntiLag2DX11) <-> FSR-FG (AntiLag2DX12).
    {
        MockAl2Dx12State dx12St{};
        MockAl2Dx11State dx11St{};
        dx11St.sharedLog = &dx12St.eventLog;

        AntiLag2Dx11Ops dx11Ops{&dx11St, &MockAl2Dx11State::init, &MockAl2Dx11State::deinit,
                                &MockAl2Dx11State::update};
        AntiLag2Dx12Ops dx12Ops{&dx12St, &MockAl2Dx12State::init, &MockAl2Dx12State::deinit,
                                &MockAl2Dx12State::update, &MockAl2Dx12State::markEnd,
                                &MockAl2Dx12State::regSc};

        auto dx11 = std::make_unique<AmdAntiLag2D3D11Backend>(dx11Ops);
        AmdAntiLag2D3D12Backend dx12(dx12Ops);
        if (!dx12.initialize(fakeDev11, fakeDev12)) return fail(30, "DX12 init failed in transition test");

        LatencyManager mgr;
        if (!mgr.initializeWithBackendForTest(std::move(dx11), fakeDev11)) {
            return fail(31, "DX11 LatencyManager init failed");
        }

        // Frame 1: No-FG active -> DX11 runs Update(true, 100).
        PacingFrameContext noFg{};
        noFg.presentedViaFgProxy = false;
        noFg.requestedLatencyMode = 1;
        noFg.vendorBackendAvailable = true;
        noFg.manualGameFpsLimit = 100.0f;
        mgr.onPostPresent(noFg, 16.0f);

        // Transition No-FG -> FSR-FG: stand down DX11 first, then activate DX12.
        mgr.standDownStandaloneForFg();
        dx12.configure(LatencyMode::On, 100.0f, /*fgActive=*/true);
        dx12.sleep(2);

        // Transition FSR-FG -> No-FG: stand down DX12 first, then activate DX11.
        dx12.configure(LatencyMode::Off, 0.0f, /*fgActive=*/false);
        mgr.onPostPresent(noFg, 16.0f);

        // Expected strict order: 4 (dx11 on) -> 1 (dx11 off) -> 2 (dx12 on) -> 3 (dx12 off) -> 4 (dx11 on)
        const std::vector<int> expected = {4, 1, 2, 3, 4};
        if (dx12St.eventLog != expected) {
            return fail(32, "No-FG <-> FSR-FG transition did not stand down previous backend before enabling next");
        }
        mgr.shutdown();
        dx12.shutdown();
    }

    // 5. Safe abandonForProcessExit(): must NOT invoke driver DeInitialize or Update.
    {
        MockAl2Dx12State st{};
        AntiLag2Dx12Ops ops{&st, &MockAl2Dx12State::init, &MockAl2Dx12State::deinit,
                            &MockAl2Dx12State::update, &MockAl2Dx12State::markEnd,
                            &MockAl2Dx12State::regSc};
        {
            AmdAntiLag2D3D12Backend b(ops);
            if (!b.initialize(fakeDev11, fakeDev12)) return fail(40, "Init failed before process exit test");
            b.configure(LatencyMode::On, 0.0f, true);
            b.abandonForProcessExit();
            if (b.isAvailable() || b.isActive()) return fail(41, "abandonForProcessExit must mark backend inactive");
            const int regBefore = st.regCalls;
            if (FAILED(b.registerWithFsrSwapChain(fakeSwapChain, false)) || st.regCalls != regBefore) {
                return fail(43, "registerWithFsrSwapChain must be a no-op after abandonForProcessExit");
            }
        } // destructor runs here
        if (st.deinitCalls != 0 || st.updateCalls != 0) {
            return fail(42, "abandonForProcessExit must prevent DeInitialize/Update on process exit");
        }
    }

    std::printf("amd_antilag2_dx12_test: ALL PASSED\n");
    return 0;
}
