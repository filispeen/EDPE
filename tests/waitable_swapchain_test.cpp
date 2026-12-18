#include "d3d11_flip_model.h"
#include "latency_manager.h"

#include <cstdio>
#include <vector>

using namespace edpe;

namespace {

int fail(int code, const char* msg) {
    std::fprintf(stderr, "waitable_swapchain_test FAIL (%d): %s\n", code, msg);
    return code;
}

struct MockHandleState {
    DWORD nextWaitResult = WAIT_OBJECT_0;
    int waitCalls = 0;
    DWORD lastTimeoutMs = 0;
    std::vector<HANDLE> closedHandles;

    static DWORD mockWait(void* ctx, HANDLE /*h*/, DWORD timeoutMs) {
        auto* s = static_cast<MockHandleState*>(ctx);
        ++s->waitCalls;
        s->lastTimeoutMs = timeoutMs;
        return s->nextWaitResult;
    }

    static BOOL mockClose(void* ctx, HANDLE h) {
        auto* s = static_cast<MockHandleState*>(ctx);
        s->closedHandles.push_back(h);
        return TRUE;
    }
};

} // namespace

int main() {
    // 1. Descriptor gating: opt-in default false; Borderless-only; rejected on Exclusive FS / Wine / RenderDoc.
    {
        DXGI_SWAP_CHAIN_DESC orig{};
        orig.BufferCount = 1;
        orig.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        orig.SampleDesc.Count = 1;
        orig.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;
        orig.Windowed = TRUE;

        D3d11FlipEnv env{};
        env.flipOptIn = true;
        env.waitableOptIn = false;
        env.osSupported = true;
        env.tearingSupported = true;

        DXGI_SWAP_CHAIN_DESC out{};
        auto res = tryBuildD3d11FlipDesc(orig, env, out);
        if (!res.upgraded || res.waitableEnabled ||
            (out.Flags & DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT) != 0) {
            return fail(1, "Waitable flag must remain off when waitableOptIn=false");
        }

        // Borderless + opt-in -> Waitable enabled.
        env.waitableOptIn = true;
        res = tryBuildD3d11FlipDesc(orig, env, out);
        if (!res.upgraded || !res.waitableEnabled ||
            (out.Flags & DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT) == 0) {
            return fail(2, "Waitable flag not set on Borderless opt-in");
        }

        // Exclusive Fullscreen -> rejected completely.
        DXGI_SWAP_CHAIN_DESC fsOrig = orig;
        fsOrig.Windowed = FALSE;
        res = tryBuildD3d11FlipDesc(fsOrig, env, out);
        if (res.upgraded || res.waitableEnabled) {
            return fail(3, "Exclusive fullscreen must reject Flip + Waitable");
        }

        // Wine / RenderDoc -> rejected.
        D3d11FlipEnv wineEnv = env;
        wineEnv.isWine = true;
        res = tryBuildD3d11FlipDesc(orig, wineEnv, out);
        if (res.upgraded || res.waitableEnabled) {
            return fail(4, "Wine/Proton must reject Flip + Waitable");
        }

        D3d11FlipEnv rdocEnv = env;
        rdocEnv.renderDocLoaded = true;
        res = tryBuildD3d11FlipDesc(orig, rdocEnv, out);
        if (res.upgraded || res.waitableEnabled) {
            return fail(5, "RenderDoc must reject Flip + Waitable");
        }
    }

    // 2. 3-step fail-open fallback: Flip+Waitable fails -> retries plain Flip -> succeeds.
    {
        DXGI_SWAP_CHAIN_DESC orig{};
        orig.BufferCount = 1;
        orig.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        orig.SampleDesc.Count = 1;
        orig.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;
        orig.Windowed = TRUE;

        D3d11FlipEnv env{};
        env.flipOptIn = true;
        env.waitableOptIn = true;
        env.osSupported = true;
        env.tearingSupported = true;

        int attempts = 0;
        D3d11FlipUpgradeResult res{};
        const HRESULT hr = createSwapChainWithFlipFallback(
            &orig, env,
            [&](DXGI_SWAP_CHAIN_DESC* candidate) -> HRESULT {
                ++attempts;
                if (candidate->Flags & DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT) {
                    return E_INVALIDARG;
                }
                return S_OK;
            },
            &res);
        if (FAILED(hr) || attempts != 2 || !res.upgraded || res.waitableEnabled) {
            return fail(6, "Fail-open retry from Flip+Waitable to plain Flip failed");
        }
    }

    // 3. ResizeBuffers flag preservation.
    {
        UINT bufCount = 2;
        UINT flags = 0;
        sanitizeD3d11FlipResizeParams(true, true, bufCount, flags, true);
        if ((flags & DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT) == 0 ||
            (flags & DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING) == 0) {
            return fail(7, "sanitizeD3d11FlipResizeParams did not preserve waitable+tearing flags");
        }
        sanitizeD3d11FlipResizeParams(true, true, bufCount, flags, false);
        if ((flags & DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT) != 0) {
            return fail(8, "sanitizeD3d11FlipResizeParams did not strip waitable flag when disabled");
        }
    }

    // 4. WaitableSwapChainController: clampMaxLatency, finite 1000ms timeout, PresentTest/FS skip, 3-timeout watchdog, CloseHandle.
    {
        if (WaitableSwapChainController::clampMaxLatency(0) != 1u ||
            WaitableSwapChainController::clampMaxLatency(1) != 1u ||
            WaitableSwapChainController::clampMaxLatency(2) != 2u ||
            WaitableSwapChainController::clampMaxLatency(3) != 2u ||
            WaitableSwapChainController::clampMaxLatency(16) != 2u) {
            return fail(9, "clampMaxLatency must clamp to 1..2");
        }

        MockHandleState st{};
        WaitableHandleOps ops{&st, &MockHandleState::mockWait, &MockHandleState::mockClose};
        HANDLE h1 = reinterpret_cast<HANDLE>(static_cast<uintptr_t>(0x1111));
        HANDLE h2 = reinterpret_cast<HANDLE>(static_cast<uintptr_t>(0x2222));

        {
            WaitableSwapChainController ctrl(ops);
            ctrl.attach(h1);
            if (!ctrl.isActive()) return fail(10, "Controller must be active after attach");

            // Skip on DXGI_PRESENT_TEST, Exclusive FS, or !allowedByArbiter.
            if (ctrl.waitIfAllowed(true, /*isPresentTest=*/true, false) || st.waitCalls != 0) {
                return fail(11, "Must never wait on DXGI_PRESENT_TEST");
            }
            if (ctrl.waitIfAllowed(true, false, /*isExclusiveFullscreen=*/true) || st.waitCalls != 0) {
                return fail(12, "Must never wait in Exclusive Fullscreen");
            }
            if (ctrl.waitIfAllowed(false, false, false) || st.waitCalls != 0) {
                return fail(13, "Must never wait when arbiter disallows");
            }

            // Happy path: finite 1000 ms timeout.
            st.nextWaitResult = WAIT_OBJECT_0;
            if (!ctrl.waitIfAllowed(true, false, false) ||
                st.waitCalls != 1 ||
                st.lastTimeoutMs != WaitableSwapChainController::kWaitTimeoutMs ||
                st.lastTimeoutMs == INFINITE) {
                return fail(14, "Happy-path wait must use finite 1000 ms timeout");
            }

            // 2 timeouts followed by WAIT_OBJECT_0 resets timeout counter.
            st.nextWaitResult = WAIT_TIMEOUT;
            bool justDisabled = false;
            ctrl.waitIfAllowed(true, false, false, &justDisabled);
            ctrl.waitIfAllowed(true, false, false, &justDisabled);
            if (justDisabled || ctrl.isDisabledByTimeout() || ctrl.consecutiveTimeouts() != 2u) {
                return fail(15, "2 timeouts should not disable watchdog yet");
            }
            st.nextWaitResult = WAIT_OBJECT_0;
            ctrl.waitIfAllowed(true, false, false, &justDisabled);
            if (ctrl.consecutiveTimeouts() != 0u) {
                return fail(16, "WAIT_OBJECT_0 must reset consecutive timeout counter");
            }

            // 3 consecutive WAIT_TIMEOUT -> auto-disable watchdog.
            st.nextWaitResult = WAIT_TIMEOUT;
            ctrl.waitIfAllowed(true, false, false, &justDisabled);
            ctrl.waitIfAllowed(true, false, false, &justDisabled);
            ctrl.waitIfAllowed(true, false, false, &justDisabled);
            if (!justDisabled || !ctrl.isDisabledByTimeout() || ctrl.isActive()) {
                return fail(17, "3 consecutive timeouts must auto-disable waitable controller");
            }
            const int callsBefore = st.waitCalls;
            ctrl.waitIfAllowed(true, false, false, &justDisabled);
            if (st.waitCalls != callsBefore) {
                return fail(18, "Disabled controller must not invoke WaitForSingleObjectEx again");
            }

            // Re-attaching h2 closes h1 first.
            ctrl.attach(h2);
            if (st.closedHandles.size() != 1 || st.closedHandles[0] != h1) {
                return fail(19, "Re-attach must CloseHandle previous handle");
            }
        } // destructor must CloseHandle h2
        if (st.closedHandles.size() != 2 || st.closedHandles[1] != h2) {
            return fail(20, "Destructor must CloseHandle active handle");
        }
    }

    // 5. LatencyManager::arbitrate() stand-down rules for Waitable SwapChain.
    {
        PacingFrameContext base{};
        base.waitableSwapChainActive = true;
        base.presentedViaFgProxy = false;
        base.requestedLatencyMode = 0;

        // Borderless No-FG, no vendor backend -> waitable allowed, PLAT-03 suppressed.
        auto dec = LatencyManager::arbitrate(base);
        if (!dec.runWaitableSwapChainWait || !dec.suppressPlat03) {
            return fail(21, "Arbiter must enable waitable wait and suppress PLAT-03 in No-FG fallback");
        }

        // Vendor Reflex/Anti-Lag 2 active -> waitable stands down.
        auto vendorCtx = base;
        vendorCtx.requestedLatencyMode = 1;
        vendorCtx.vendorBackendAvailable = true;
        dec = LatencyManager::arbitrate(vendorCtx);
        if (dec.runWaitableSwapChainWait) {
            return fail(22, "Waitable SwapChain must stand down when Reflex/Anti-Lag 2 owns sleep");
        }

        // FG active (DLSS-G / FSR FG) -> waitable stands down.
        auto fgCtx = base;
        fgCtx.presentedViaFgProxy = true;
        fgCtx.activeFgBackend = FrameGenerationBackend::NvidiaDlssG;
        dec = LatencyManager::arbitrate(fgCtx);
        if (dec.runWaitableSwapChainWait) {
            return fail(23, "Waitable SwapChain must stand down under DLSS-G");
        }
        fgCtx.activeFgBackend = FrameGenerationBackend::AmdFsrFg;
        dec = LatencyManager::arbitrate(fgCtx);
        if (dec.runWaitableSwapChainWait) {
            return fail(24, "Waitable SwapChain must stand down under FSR FG");
        }

        // Loading stand-down / PresentTest / Occluded -> waitable stands down.
        auto loadCtx = base;
        loadCtx.isLoadingHologram = true;
        dec = LatencyManager::arbitrate(loadCtx);
        if (dec.runWaitableSwapChainWait) {
            return fail(25, "Waitable SwapChain must stand down during loading/menu");
        }
        auto ptCtx = base;
        ptCtx.isPresentTest = true;
        dec = LatencyManager::arbitrate(ptCtx);
        if (dec.runWaitableSwapChainWait) {
            return fail(26, "Waitable SwapChain must stand down on DXGI_PRESENT_TEST");
        }
        auto occCtx = base;
        occCtx.isOccluded = true;
        dec = LatencyManager::arbitrate(occCtx);
        if (dec.runWaitableSwapChainWait) {
            return fail(27, "Waitable SwapChain must stand down when occluded");
        }
        // Invariant #1 (Zero Double-Sleep): CpuFrameLimiter active -> waitable stands down.
        auto capCtx = base;
        capCtx.manualGameFpsLimit = 120.0f;
        dec = LatencyManager::arbitrate(capCtx);
        if (!dec.runCpuFrameLimiter || dec.runWaitableSwapChainWait) {
            return fail(28, "Waitable SwapChain must stand down when CpuFrameLimiter sleeps (Zero Double-Sleep)");
        }
    }

    // 6. Desc1 (CreateSwapChainForHwnd), osSupported=false, flipOptIn=false, and WAIT_FAILED fail-open.
    {
        DXGI_SWAP_CHAIN_DESC1 d1{};
        d1.BufferCount = 2;
        d1.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        d1.SampleDesc.Count = 1;
        DXGI_SWAP_CHAIN_FULLSCREEN_DESC fs{};
        fs.Windowed = TRUE;

        D3d11FlipEnv env{};
        env.flipOptIn = true;
        env.waitableOptIn = true;
        env.osSupported = true;
        DXGI_SWAP_CHAIN_DESC1 out1{};
        auto r1 = tryBuildD3d11FlipDesc1(d1, &fs, env, out1);
        if (!r1.upgraded || !r1.waitableEnabled) {
            return fail(29, "Desc1 Borderless waitable opt-in failed");
        }
        env.osSupported = false;
        r1 = tryBuildD3d11FlipDesc1(d1, &fs, env, out1);
        if (r1.upgraded || r1.waitableEnabled) {
            return fail(30, "osSupported=false must reject Flip + Waitable");
        }
        env.osSupported = true;
        env.flipOptIn = false;
        r1 = tryBuildD3d11FlipDesc1(d1, &fs, env, out1);
        if (r1.upgraded || r1.waitableEnabled) {
            return fail(31, "flipOptIn=false must reject Waitable even if waitableOptIn=true");
        }

        MockHandleState st{};
        st.nextWaitResult = WAIT_FAILED;
        WaitableHandleOps ops{&st, &MockHandleState::mockWait, &MockHandleState::mockClose};
        WaitableSwapChainController ctrl(ops);
        ctrl.attach(reinterpret_cast<HANDLE>(static_cast<uintptr_t>(0x3333)));
        bool justDisabled = false;
        if (ctrl.waitIfAllowed(true, false, false, &justDisabled) || !justDisabled || ctrl.isActive()) {
            return fail(32, "WAIT_FAILED must fail open and disable controller immediately");
        }
    }

    std::printf("waitable_swapchain_test: ALL PASSED\n");
    return 0;
}
