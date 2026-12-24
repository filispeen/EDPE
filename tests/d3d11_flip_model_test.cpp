#include "d3d11_flip_model.h"

#include <cstdio>

namespace {

int fail(int code, const char* msg) {
    std::fprintf(stderr, "d3d11_flip_model_test FAILED (%d): %s\n", code, msg);
    return code;
}

DXGI_SWAP_CHAIN_DESC makeValidDesc(DXGI_FORMAT fmt = DXGI_FORMAT_R8G8B8A8_UNORM) {
    DXGI_SWAP_CHAIN_DESC d{};
    d.BufferDesc.Width = 2560;
    d.BufferDesc.Height = 1440;
    d.BufferDesc.Format = fmt;
    d.SampleDesc.Count = 1;
    d.SampleDesc.Quality = 0;
    d.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    d.BufferCount = 1;
    d.OutputWindow = reinterpret_cast<HWND>(0x1234);
    d.Windowed = TRUE;
    d.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;
    d.Flags = DXGI_SWAP_CHAIN_FLAG_GDI_COMPATIBLE;
    return d;
}

DXGI_SWAP_CHAIN_DESC1 makeValidDesc1(DXGI_FORMAT fmt = DXGI_FORMAT_R8G8B8A8_UNORM) {
    DXGI_SWAP_CHAIN_DESC1 d{};
    d.Width = 2560;
    d.Height = 1440;
    d.Format = fmt;
    d.SampleDesc.Count = 1;
    d.SampleDesc.Quality = 0;
    d.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    d.BufferCount = 2;
    d.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;
    d.Flags = DXGI_SWAP_CHAIN_FLAG_GDI_COMPATIBLE;
    return d;
}

} // namespace

int main() {
    using namespace edpe;

    // 1. Valid formats & descriptor sanitization (DESC).
    {
        const DXGI_FORMAT validFormats[] = {
            DXGI_FORMAT_R8G8B8A8_UNORM,
            DXGI_FORMAT_B8G8R8A8_UNORM,
            DXGI_FORMAT_R10G10B10A2_UNORM,
            DXGI_FORMAT_R16G16B16A16_FLOAT,
        };
        for (DXGI_FORMAT fmt : validFormats) {
            D3d11FlipEnv env{true, 2, false, false, true};
            DXGI_SWAP_CHAIN_DESC orig = makeValidDesc(fmt);
            DXGI_SWAP_CHAIN_DESC out{};
            const auto res = tryBuildD3d11FlipDesc(orig, env, out);
            if (!res.upgraded || !res.tearingEnabled || res.bufferCount != 2) {
                return fail(1, "expected valid format to upgrade to Flip Discard with tearing");
            }
            if (out.SwapEffect != DXGI_SWAP_EFFECT_FLIP_DISCARD ||
                out.BufferCount != 2 ||
                (out.Flags & DXGI_SWAP_CHAIN_FLAG_GDI_COMPATIBLE) != 0 ||
                (out.Flags & DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING) == 0) {
                return fail(2, "mutated DESC fields mismatch");
            }
        }

        // BufferCount=3 honored, tearingSupported=false clears ALLOW_TEARING.
        D3d11FlipEnv env3{true, 3, false, false, false};
        DXGI_SWAP_CHAIN_DESC orig = makeValidDesc();
        orig.Flags |= DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;
        DXGI_SWAP_CHAIN_DESC out{};
        const auto res3 = tryBuildD3d11FlipDesc(orig, env3, out);
        if (!res3.upgraded || res3.tearingEnabled || out.BufferCount != 3 ||
            (out.Flags & DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING) != 0) {
            return fail(3, "bufferCount=3 or tearingSupported=false failed");
        }
    }

    // 2. Reject invalid formats, MSAA, Exclusive FS, opt-out, Wine, RenderDoc.
    {
        D3d11FlipEnv env{true, 2, false, false, true};
        DXGI_SWAP_CHAIN_DESC out{};

        auto badFmt = makeValidDesc(DXGI_FORMAT_R8G8B8A8_UNORM_SRGB);
        if (tryBuildD3d11FlipDesc(badFmt, env, out).upgraded) {
            return fail(10, "sRGB format must not be upgraded");
        }

        auto msaa = makeValidDesc();
        msaa.SampleDesc.Count = 4;
        if (tryBuildD3d11FlipDesc(msaa, env, out).upgraded) {
            return fail(11, "MSAA swapchain must not be upgraded");
        }

        auto exclFs = makeValidDesc();
        exclFs.Windowed = FALSE;
        if (tryBuildD3d11FlipDesc(exclFs, env, out).upgraded) {
            return fail(12, "Exclusive FS DESC must not be upgraded");
        }

        auto good = makeValidDesc();
        D3d11FlipEnv optOut{false, 2, false, false, true};
        if (tryBuildD3d11FlipDesc(good, optOut, out).upgraded) {
            return fail(13, "Opt-out must not upgrade");
        }

        D3d11FlipEnv wine{true, 2, true, false, true};
        if (tryBuildD3d11FlipDesc(good, wine, out).upgraded) {
            return fail(14, "Wine must bypass D3D11 Flip Model");
        }

        D3d11FlipEnv rdoc{true, 2, false, true, true};
        if (tryBuildD3d11FlipDesc(good, rdoc, out).upgraded) {
            return fail(15, "RenderDoc must bypass D3D11 Flip Model");
        }

        D3d11FlipEnv oldWin{true, 2, false, false, true, false};
        if (tryBuildD3d11FlipDesc(good, oldWin, out).upgraded) {
            return fail(16, "Unsupported OS must bypass D3D11 Flip Model");
        }
        DXGI_SWAP_CHAIN_DESC1 orig1 = makeValidDesc1();
        DXGI_SWAP_CHAIN_DESC1 out1{};
        if (tryBuildD3d11FlipDesc1(orig1, nullptr, oldWin, out1).upgraded) {
            return fail(17, "Unsupported OS must bypass D3D11 Flip Model (DESC1)");
        }
    }

    // 2b. Windows version support rules (requires native Windows >= 10.0.14393).
    {
        if (isWindowsVersionD3d11FlipSupported(6, 1, 7601, false, false) ||
            isWindowsVersionD3d11FlipSupported(6, 3, 9600, false, false) ||
            isWindowsVersionD3d11FlipSupported(10, 0, 10240, false, false) ||
            isWindowsVersionD3d11FlipSupported(10, 0, 10586, false, false) ||
            isWindowsVersionD3d11FlipSupported(10, 0, 26100, true, false) ||
            isWindowsVersionD3d11FlipSupported(10, 0, 26100, false, true)) {
            return fail(18, "Pre-1607 Windows, Wine, or RenderDoc must not advertise Flip Model support");
        }
        if (!isWindowsVersionD3d11FlipSupported(10, 0, 14393, false, false) ||
            !isWindowsVersionD3d11FlipSupported(10, 0, 19045, false, false) ||
            !isWindowsVersionD3d11FlipSupported(10, 0, 22000, false, false) ||
            !isWindowsVersionD3d11FlipSupported(10, 0, 26100, false, false) ||
            !isWindowsVersionD3d11FlipSupported(11, 0, 1000, false, false)) {
            return fail(19, "Supported Windows 10 1607+/11 must advertise Flip Model support");
        }
    }

    // 3. DESC1 + FULLSCREEN_DESC checks.
    {
        D3d11FlipEnv env{true, 2, false, false, true};
        DXGI_SWAP_CHAIN_DESC1 orig1 = makeValidDesc1();
        DXGI_SWAP_CHAIN_DESC1 out1{};

        DXGI_SWAP_CHAIN_FULLSCREEN_DESC fsExcl{};
        fsExcl.Windowed = FALSE;
        if (tryBuildD3d11FlipDesc1(orig1, &fsExcl, env, out1).upgraded) {
            return fail(20, "Exclusive FS DESC1 must not be upgraded");
        }

        DXGI_SWAP_CHAIN_FULLSCREEN_DESC fsWin{};
        fsWin.Windowed = TRUE;
        const auto res1 = tryBuildD3d11FlipDesc1(orig1, &fsWin, env, out1);
        if (!res1.upgraded || !res1.tearingEnabled ||
            out1.SwapEffect != DXGI_SWAP_EFFECT_FLIP_DISCARD) {
            return fail(21, "Windowed DESC1 should upgrade");
        }
    }

    // 4. ResizeBuffers flag & BufferCount sanitization.
    {
        UINT bufCount = 1;
        UINT flags = DXGI_SWAP_CHAIN_FLAG_GDI_COMPATIBLE;
        sanitizeD3d11FlipResizeParams(true, true, bufCount, flags);
        if (bufCount != 2 ||
            (flags & DXGI_SWAP_CHAIN_FLAG_GDI_COMPATIBLE) != 0 ||
            (flags & DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING) == 0) {
            return fail(30, "ResizeBuffers sanitization failed");
        }

        // Preserve bufferCount==0 (DXGI keep existing count semantics).
        UINT zeroBuf = 0;
        UINT flags2 = 0;
        sanitizeD3d11FlipResizeParams(true, true, zeroBuf, flags2);
        if (zeroBuf != 0 || (flags2 & DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING) == 0) {
            return fail(31, "ResizeBuffers must preserve BufferCount==0");
        }

        // Non-upgraded swapchain must stay untouched.
        UINT origBuf = 1;
        UINT origFlags = DXGI_SWAP_CHAIN_FLAG_GDI_COMPATIBLE;
        sanitizeD3d11FlipResizeParams(false, false, origBuf, origFlags);
        if (origBuf != 1 || origFlags != DXGI_SWAP_CHAIN_FLAG_GDI_COMPATIBLE) {
            return fail(32, "Non-upgraded ResizeBuffers must stay untouched");
        }
    }

    // 5. Present tearing flag rules.
    {
        // Borderless, syncInterval==0, non-test, tearing enabled -> ALLOW_TEARING added.
        const UINT f1 = sanitizeD3d11FlipPresentFlags(true, 0, 0, false);
        if ((f1 & DXGI_PRESENT_ALLOW_TEARING) == 0) {
            return fail(40, "Expected DXGI_PRESENT_ALLOW_TEARING when syncInterval==0 and windowed");
        }

        // syncInterval > 0 -> ALLOW_TEARING must NOT be set (even if caller passed it).
        const UINT f2 = sanitizeD3d11FlipPresentFlags(true, 1, DXGI_PRESENT_ALLOW_TEARING, false);
        if ((f2 & DXGI_PRESENT_ALLOW_TEARING) != 0) {
            return fail(41, "Must strip DXGI_PRESENT_ALLOW_TEARING when syncInterval > 0");
        }

        // DXGI_PRESENT_TEST -> ALLOW_TEARING must NOT be set.
        const UINT f3 = sanitizeD3d11FlipPresentFlags(true, 0, DXGI_PRESENT_TEST | DXGI_PRESENT_ALLOW_TEARING, false);
        if ((f3 & DXGI_PRESENT_ALLOW_TEARING) != 0 || (f3 & DXGI_PRESENT_TEST) == 0) {
            return fail(42, "Must strip DXGI_PRESENT_ALLOW_TEARING on DXGI_PRESENT_TEST");
        }

        // Exclusive Fullscreen -> ALLOW_TEARING must NOT be set.
        const UINT f4 = sanitizeD3d11FlipPresentFlags(true, 0, DXGI_PRESENT_ALLOW_TEARING, true);
        if ((f4 & DXGI_PRESENT_ALLOW_TEARING) != 0) {
            return fail(43, "Must strip DXGI_PRESENT_ALLOW_TEARING in Exclusive Fullscreen");
        }

        // presentTearingBlocked=true -> strips DXGI_PRESENT_ALLOW_TEARING on Present while ResizeBuffers still preserves it.
        const UINT f5 = sanitizeD3d11FlipPresentFlags(true, 0, DXGI_PRESENT_ALLOW_TEARING, false, true);
        if ((f5 & DXGI_PRESENT_ALLOW_TEARING) != 0) {
            return fail(44, "Must strip DXGI_PRESENT_ALLOW_TEARING when presentTearingBlocked=true");
        }
        UINT resBuf = 2;
        UINT resFlags = 0;
        sanitizeD3d11FlipResizeParams(true, true, resBuf, resFlags);
        if ((resFlags & DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING) == 0) {
            return fail(45, "ResizeBuffers must preserve DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING");
        }
        if (!isFlipSwapEffect(DXGI_SWAP_EFFECT_FLIP_DISCARD) ||
            !isFlipSwapEffect(DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL) ||
            isFlipSwapEffect(DXGI_SWAP_EFFECT_DISCARD)) {
            return fail(46, "isFlipSwapEffect mismatch");
        }

        DXGI_FORMAT fmt1 = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
        sanitizeD3d11FlipResizeFormat(true, fmt1);
        DXGI_FORMAT fmt2 = DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
        sanitizeD3d11FlipResizeFormat(true, fmt2);
        DXGI_FORMAT fmt3 = DXGI_FORMAT_UNKNOWN;
        sanitizeD3d11FlipResizeFormat(true, fmt3);
        DXGI_FORMAT fmt4 = DXGI_FORMAT_R10G10B10A2_UNORM;
        sanitizeD3d11FlipResizeFormat(true, fmt4);
        DXGI_FORMAT fmt5 = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
        sanitizeD3d11FlipResizeFormat(false, fmt5);
        if (fmt1 != DXGI_FORMAT_R8G8B8A8_UNORM ||
            fmt2 != DXGI_FORMAT_B8G8R8A8_UNORM ||
            fmt3 != DXGI_FORMAT_UNKNOWN ||
            fmt4 != DXGI_FORMAT_R10G10B10A2_UNORM ||
            fmt5 != DXGI_FORMAT_R8G8B8A8_UNORM_SRGB) {
            return fail(47, "sanitizeD3d11FlipResizeFormat mismatch");
        }
    }

    // 6. Fail-open retry when Flip swapchain creation fails.
    {
        D3d11FlipEnv env{true, 2, false, false, true};
        DXGI_SWAP_CHAIN_DESC orig = makeValidDesc();
        int calls = 0;
        DXGI_SWAP_EFFECT seenEffects[2]{};
        D3d11FlipUpgradeResult res{};
        const HRESULT hr = createSwapChainWithFlipFallback(
            &orig,
            env,
            [&](DXGI_SWAP_CHAIN_DESC* candidate) -> HRESULT {
                seenEffects[calls] = candidate->SwapEffect;
                ++calls;
                if (candidate->SwapEffect == DXGI_SWAP_EFFECT_FLIP_DISCARD) {
                    return DXGI_ERROR_INVALID_CALL;
                }
                return S_OK;
            },
            &res);
        if (FAILED(hr) || calls != 2 ||
            seenEffects[0] != DXGI_SWAP_EFFECT_FLIP_DISCARD ||
            seenEffects[1] != DXGI_SWAP_EFFECT_DISCARD ||
            res.upgraded || res.tearingEnabled) {
            return fail(50, "Fail-open retry on Flip creation failure did not fall back to original desc");
        }
    }

    // 7. Fullscreen transition classification (Issue #62).
    {
        FlipFullscreenTransitionInput redundantFalse{};
        redundantFalse.flipUpgraded = true;
        redundantFalse.requestedFullscreen = false;
        redundantFalse.hasCurrentState = true;
        redundantFalse.currentlyFullscreen = false;
        if (classifyFlipFullscreenTransition(redundantFalse) != FlipFullscreenTransitionAction::RedundantNoOp) {
            return fail(60, "Redundant FALSE->FALSE on upgraded swapchain must be RedundantNoOp");
        }

        FlipFullscreenTransitionInput redundantTrue{};
        redundantTrue.flipUpgraded = false;
        redundantTrue.requestedFullscreen = true;
        redundantTrue.hasCurrentState = true;
        redundantTrue.currentlyFullscreen = true;
        if (classifyFlipFullscreenTransition(redundantTrue) != FlipFullscreenTransitionAction::RedundantNoOp) {
            return fail(61, "Redundant TRUE->TRUE on non-upgraded swapchain must be RedundantNoOp");
        }

        FlipFullscreenTransitionInput borderlessFullMon{};
        borderlessFullMon.flipUpgraded = true;
        borderlessFullMon.requestedFullscreen = true;
        borderlessFullMon.hasCurrentState = true;
        borderlessFullMon.currentlyFullscreen = false;
        borderlessFullMon.windowAlreadyBorderlessFullMonitor = true;
        if (classifyFlipFullscreenTransition(borderlessFullMon) != FlipFullscreenTransitionAction::KeepBorderlessFlip) {
            return fail(62, "Upgraded borderless full-monitor window requesting fullscreen must KeepBorderlessFlip");
        }

        FlipFullscreenTransitionInput waitableFs{};
        waitableFs.flipUpgraded = true;
        waitableFs.waitableEnabled = true;
        waitableFs.requestedFullscreen = true;
        waitableFs.hasCurrentState = true;
        waitableFs.currentlyFullscreen = false;
        if (classifyFlipFullscreenTransition(waitableFs) != FlipFullscreenTransitionAction::KeepBorderlessFlip) {
            return fail(63, "Waitable swapchain requesting fullscreen must KeepBorderlessFlip");
        }

        FlipFullscreenTransitionInput prevResizeFailed{};
        prevResizeFailed.flipUpgraded = true;
        prevResizeFailed.fullscreenResizeFailed = true;
        prevResizeFailed.requestedFullscreen = true;
        prevResizeFailed.hasCurrentState = true;
        prevResizeFailed.currentlyFullscreen = false;
        if (classifyFlipFullscreenTransition(prevResizeFailed) != FlipFullscreenTransitionAction::KeepBorderlessFlip) {
            return fail(64, "Swapchain with prior fullscreen ResizeBuffers failure must KeepBorderlessFlip");
        }

        FlipFullscreenTransitionInput borderedWin{};
        borderedWin.flipUpgraded = true;
        borderedWin.requestedFullscreen = true;
        borderedWin.hasCurrentState = true;
        borderedWin.currentlyFullscreen = false;
        borderedWin.windowAlreadyBorderlessFullMonitor = false;
        if (classifyFlipFullscreenTransition(borderedWin) != FlipFullscreenTransitionAction::Forward) {
            return fail(65, "Upgraded bordered/non-native window requesting fullscreen must Forward");
        }

        FlipFullscreenTransitionInput exitFs{};
        exitFs.flipUpgraded = true;
        exitFs.requestedFullscreen = false;
        exitFs.hasCurrentState = true;
        exitFs.currentlyFullscreen = true;
        if (classifyFlipFullscreenTransition(exitFs) != FlipFullscreenTransitionAction::Forward) {
            return fail(66, "Exiting fullscreen on upgraded swapchain must Forward");
        }

        FlipFullscreenTransitionInput nonUpgradedFs{};
        nonUpgradedFs.flipUpgraded = false;
        nonUpgradedFs.requestedFullscreen = true;
        nonUpgradedFs.hasCurrentState = true;
        nonUpgradedFs.currentlyFullscreen = false;
        nonUpgradedFs.windowAlreadyBorderlessFullMonitor = true;
        if (classifyFlipFullscreenTransition(nonUpgradedFs) != FlipFullscreenTransitionAction::Forward) {
            return fail(67, "Non-upgraded swapchain requesting fullscreen must Forward");
        }

        FlipFullscreenTransitionInput unknownState{};
        unknownState.flipUpgraded = true;
        unknownState.requestedFullscreen = false;
        unknownState.hasCurrentState = false;
        unknownState.currentlyFullscreen = false;
        if (classifyFlipFullscreenTransition(unknownState) != FlipFullscreenTransitionAction::Forward) {
            return fail(68, "Unknown current state requesting windowed must Forward");
        }
    }

    return 0;
}
