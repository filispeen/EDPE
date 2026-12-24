#pragma once

#include <dxgi1_6.h>

#include <algorithm>
#include <cstdint>
#include <utility>

namespace edpe {

inline constexpr uint32_t kMinD3d11FlipWindowsBuild = 14393u; // Windows 10 1607 (DXGI 1.5 FLIP_DISCARD + ALLOW_TEARING)

inline bool isWindowsVersionD3d11FlipSupported(uint32_t major,
                                              uint32_t minor,
                                              uint32_t build,
                                              bool isWine,
                                              bool renderDocLoaded) {
    (void)minor;
    if (isWine || renderDocLoaded) {
        return false;
    }
    return (major > 10u) || (major == 10u && build >= kMinD3d11FlipWindowsBuild);
}

inline bool queryWindowsOsVersion(uint32_t& outMajor, uint32_t& outMinor, uint32_t& outBuild) {
    outMajor = 0;
    outMinor = 0;
    outBuild = 0;
    HMODULE hNtdll = GetModuleHandleW(L"ntdll.dll");
    if (!hNtdll) {
        return false;
    }
    using PFN_RtlGetVersion = LONG(NTAPI*)(OSVERSIONINFOW*);
    auto pfnRtlGetVersion = reinterpret_cast<PFN_RtlGetVersion>(GetProcAddress(hNtdll, "RtlGetVersion"));
    if (!pfnRtlGetVersion) {
        return false;
    }
    OSVERSIONINFOW vi{};
    vi.dwOSVersionInfoSize = sizeof(vi);
    if (pfnRtlGetVersion(&vi) != 0) {
        return false;
    }
    outMajor = vi.dwMajorVersion;
    outMinor = vi.dwMinorVersion;
    outBuild = vi.dwBuildNumber;
    return true;
}

inline bool isCurrentSystemD3d11FlipSupported(bool isWine, bool renderDocLoaded) {
    if (isWine || renderDocLoaded) {
        return false;
    }
    static const bool s_osBuildSupported = []() {
        uint32_t major = 0, minor = 0, build = 0;
        if (!queryWindowsOsVersion(major, minor, build)) {
            return false;
        }
        return isWindowsVersionD3d11FlipSupported(major, minor, build, false, false);
    }();
    return s_osBuildSupported;
}

inline bool isFlipSwapEffect(DXGI_SWAP_EFFECT effect) {
    return effect == DXGI_SWAP_EFFECT_FLIP_DISCARD ||
           effect == DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
}

inline bool isD3d11FlipCompatibleFormat(DXGI_FORMAT fmt) {
    switch (fmt) {
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_B8G8R8A8_UNORM:
    case DXGI_FORMAT_R10G10B10A2_UNORM:
    case DXGI_FORMAT_R16G16B16A16_FLOAT:
        return true;
    default:
        return false;
    }
}

struct D3d11FlipEnv {
    bool flipOptIn = false;
    unsigned bufferCount = 2;
    bool isWine = false;
    bool renderDocLoaded = false;
    bool tearingSupported = false;
    bool osSupported = true;
    bool waitableOptIn = false;
};

struct D3d11FlipUpgradeResult {
    bool upgraded = false;
    bool tearingEnabled = false;
    bool waitableEnabled = false;
    UINT bufferCount = 0;
    const wchar_t* skipReason = nullptr;
};

inline D3d11FlipUpgradeResult tryBuildD3d11FlipDesc(const DXGI_SWAP_CHAIN_DESC& orig,
                                                    const D3d11FlipEnv& env,
                                                    DXGI_SWAP_CHAIN_DESC& outDesc) {
    outDesc = orig;
    D3d11FlipUpgradeResult res{};
    res.bufferCount = orig.BufferCount;

    if (!env.flipOptIn) {
        res.skipReason = L"D3D11FlipModel=0";
        return res;
    }
    if (env.isWine) {
        res.skipReason = L"bypassed under Wine/Proton";
        return res;
    }
    if (env.renderDocLoaded) {
        res.skipReason = L"bypassed under RenderDoc";
        return res;
    }
    if (!env.osSupported) {
        res.skipReason = L"unsupported Windows version (requires Windows 10 1607+)";
        return res;
    }
    if (!orig.Windowed) {
        res.skipReason = L"exclusive fullscreen (Windowed==FALSE)";
        return res;
    }
    if (orig.SampleDesc.Count != 1) {
        res.skipReason = L"MSAA backbuffer not supported in Flip Model";
        return res;
    }
    if (!isD3d11FlipCompatibleFormat(orig.BufferDesc.Format)) {
        res.skipReason = L"unsupported swapchain format for Flip Model";
        return res;
    }

    const UINT targetBuffers = (std::max)(orig.BufferCount, std::clamp(env.bufferCount, 2u, 3u));
    outDesc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    outDesc.BufferCount = targetBuffers;
    outDesc.Flags &= ~static_cast<UINT>(DXGI_SWAP_CHAIN_FLAG_GDI_COMPATIBLE);
    if (env.tearingSupported) {
        outDesc.Flags |= DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;
    } else {
        outDesc.Flags &= ~static_cast<UINT>(DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING);
    }

    if (env.waitableOptIn) {
        outDesc.Flags |= DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;
        res.waitableEnabled = true;
    } else {
        outDesc.Flags &= ~static_cast<UINT>(DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT);
        res.waitableEnabled = false;
    }

    res.upgraded = true;
    res.tearingEnabled = env.tearingSupported;
    res.bufferCount = targetBuffers;
    return res;
}

inline D3d11FlipUpgradeResult tryBuildD3d11FlipDesc1(const DXGI_SWAP_CHAIN_DESC1& orig,
                                                     const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fsDesc,
                                                     const D3d11FlipEnv& env,
                                                     DXGI_SWAP_CHAIN_DESC1& outDesc) {
    outDesc = orig;
    D3d11FlipUpgradeResult res{};
    res.bufferCount = orig.BufferCount;

    if (!env.flipOptIn) {
        res.skipReason = L"D3D11FlipModel=0";
        return res;
    }
    if (env.isWine) {
        res.skipReason = L"bypassed under Wine/Proton";
        return res;
    }
    if (env.renderDocLoaded) {
        res.skipReason = L"bypassed under RenderDoc";
        return res;
    }
    if (!env.osSupported) {
        res.skipReason = L"unsupported Windows version (requires Windows 10 1607+)";
        return res;
    }
    const bool windowed = (!fsDesc || fsDesc->Windowed != FALSE);
    if (!windowed) {
        res.skipReason = L"exclusive fullscreen (Windowed==FALSE)";
        return res;
    }
    if (orig.SampleDesc.Count != 1) {
        res.skipReason = L"MSAA backbuffer not supported in Flip Model";
        return res;
    }
    if (!isD3d11FlipCompatibleFormat(orig.Format)) {
        res.skipReason = L"unsupported swapchain format for Flip Model";
        return res;
    }

    const UINT targetBuffers = (std::max)(orig.BufferCount, std::clamp(env.bufferCount, 2u, 3u));
    outDesc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    outDesc.BufferCount = targetBuffers;
    outDesc.Flags &= ~static_cast<UINT>(DXGI_SWAP_CHAIN_FLAG_GDI_COMPATIBLE);
    if (env.tearingSupported) {
        outDesc.Flags |= DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;
    } else {
        outDesc.Flags &= ~static_cast<UINT>(DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING);
    }

    if (env.waitableOptIn) {
        outDesc.Flags |= DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;
        res.waitableEnabled = true;
    } else {
        outDesc.Flags &= ~static_cast<UINT>(DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT);
        res.waitableEnabled = false;
    }

    res.upgraded = true;
    res.tearingEnabled = env.tearingSupported;
    res.bufferCount = targetBuffers;
    return res;
}

inline void sanitizeD3d11FlipResizeFormat(bool flipUpgraded, DXGI_FORMAT& format) {
    if (!flipUpgraded) {
        return;
    }
    if (format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB) {
        format = DXGI_FORMAT_R8G8B8A8_UNORM;
    } else if (format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB) {
        format = DXGI_FORMAT_B8G8R8A8_UNORM;
    }
}

inline void sanitizeD3d11FlipResizeParams(bool flipUpgraded,
                                          bool tearingEnabled,
                                          UINT& bufferCount,
                                          UINT& flags,
                                          bool waitableEnabled = false) {
    if (!flipUpgraded) {
        return;
    }
    if (bufferCount != 0 && bufferCount < 2u) {
        bufferCount = 2u;
    }
    flags &= ~static_cast<UINT>(DXGI_SWAP_CHAIN_FLAG_GDI_COMPATIBLE);
    if (tearingEnabled) {
        flags |= DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;
    } else {
        flags &= ~static_cast<UINT>(DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING);
    }
    if (waitableEnabled) {
        flags |= DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;
    } else {
        flags &= ~static_cast<UINT>(DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT);
    }
}

inline UINT sanitizeD3d11FlipPresentFlags(bool tearingEnabled,
                                          UINT syncInterval,
                                          UINT flags,
                                          bool isExclusiveFullscreen,
                                          bool presentTearingBlocked = false) {
    if (tearingEnabled && !presentTearingBlocked &&
        syncInterval == 0 && !(flags & DXGI_PRESENT_TEST) && !isExclusiveFullscreen) {
        return flags | static_cast<UINT>(DXGI_PRESENT_ALLOW_TEARING);
    }
    if (!tearingEnabled || presentTearingBlocked || syncInterval > 0 || (flags & DXGI_PRESENT_TEST) || isExclusiveFullscreen) {
        return flags & ~static_cast<UINT>(DXGI_PRESENT_ALLOW_TEARING);
    }
    return flags;
}

enum class FlipFullscreenTransitionAction : uint8_t {
    Forward,
    RedundantNoOp,
    KeepBorderlessFlip,
};

struct FlipFullscreenTransitionInput {
    bool flipUpgraded = false;
    bool waitableEnabled = false;
    bool fullscreenResizeFailed = false;
    bool requestedFullscreen = false;
    bool hasCurrentState = false;
    bool currentlyFullscreen = false;
    bool windowAlreadyBorderlessFullMonitor = false;
};

inline FlipFullscreenTransitionAction classifyFlipFullscreenTransition(
    const FlipFullscreenTransitionInput& in) {
    if (in.hasCurrentState && in.currentlyFullscreen == in.requestedFullscreen) {
        return FlipFullscreenTransitionAction::RedundantNoOp;
    }
    if (in.flipUpgraded && in.requestedFullscreen) {
        if (in.waitableEnabled ||
            in.fullscreenResizeFailed ||
            in.windowAlreadyBorderlessFullMonitor) {
            return FlipFullscreenTransitionAction::KeepBorderlessFlip;
        }
    }
    return FlipFullscreenTransitionAction::Forward;
}

template <typename CreateFn>
inline HRESULT createSwapChainWithFlipFallback(const DXGI_SWAP_CHAIN_DESC* origDesc,
                                             const D3d11FlipEnv& env,
                                             CreateFn&& createFn,
                                             D3d11FlipUpgradeResult* outResult) {
    D3d11FlipUpgradeResult localRes{};
    if (!origDesc) {
        localRes.skipReason = L"null descriptor";
        if (outResult) *outResult = localRes;
        return createFn(const_cast<DXGI_SWAP_CHAIN_DESC*>(origDesc));
    }

    DXGI_SWAP_CHAIN_DESC mutDesc{};
    localRes = tryBuildD3d11FlipDesc(*origDesc, env, mutDesc);
    if (!localRes.upgraded) {
        if (outResult) *outResult = localRes;
        return createFn(const_cast<DXGI_SWAP_CHAIN_DESC*>(origDesc));
    }

    const HRESULT flipHr = createFn(&mutDesc);
    if (SUCCEEDED(flipHr)) {
        if (outResult) *outResult = localRes;
        return flipHr;
    }

    // If Waitable SwapChain creation failed, retry plain Flip Model before falling back to original.
    if (localRes.waitableEnabled) {
        mutDesc.Flags &= ~static_cast<UINT>(DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT);
        localRes.waitableEnabled = false;
        const HRESULT plainFlipHr = createFn(&mutDesc);
        if (SUCCEEDED(plainFlipHr)) {
            if (outResult) *outResult = localRes;
            return plainFlipHr;
        }
    }

    localRes.upgraded = false;
    localRes.tearingEnabled = false;
    localRes.waitableEnabled = false;
    localRes.bufferCount = origDesc->BufferCount;
    localRes.skipReason = L"flip creation failed; fell back to original";
    if (outResult) *outResult = localRes;
    return createFn(const_cast<DXGI_SWAP_CHAIN_DESC*>(origDesc));
}

template <typename CreateFn>
inline HRESULT createSwapChainWithFlipFallback(const DXGI_SWAP_CHAIN_DESC1* origDesc,
                                             const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fsDesc,
                                             const D3d11FlipEnv& env,
                                             CreateFn&& createFn,
                                             D3d11FlipUpgradeResult* outResult) {
    D3d11FlipUpgradeResult localRes{};
    if (!origDesc) {
        localRes.skipReason = L"null descriptor";
        if (outResult) *outResult = localRes;
        return createFn(origDesc);
    }

    DXGI_SWAP_CHAIN_DESC1 mutDesc{};
    localRes = tryBuildD3d11FlipDesc1(*origDesc, fsDesc, env, mutDesc);
    if (!localRes.upgraded) {
        if (outResult) *outResult = localRes;
        return createFn(origDesc);
    }

    const HRESULT flipHr = createFn(&mutDesc);
    if (SUCCEEDED(flipHr)) {
        if (outResult) *outResult = localRes;
        return flipHr;
    }

    // If Waitable SwapChain creation failed, retry plain Flip Model before falling back to original.
    if (localRes.waitableEnabled) {
        mutDesc.Flags &= ~static_cast<UINT>(DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT);
        localRes.waitableEnabled = false;
        const HRESULT plainFlipHr = createFn(&mutDesc);
        if (SUCCEEDED(plainFlipHr)) {
            if (outResult) *outResult = localRes;
            return plainFlipHr;
        }
    }

    localRes.upgraded = false;
    localRes.tearingEnabled = false;
    localRes.waitableEnabled = false;
    localRes.bufferCount = origDesc->BufferCount;
    localRes.skipReason = L"flip creation failed; fell back to original";
    if (outResult) *outResult = localRes;
    return createFn(origDesc);
}

inline bool queryDxgiFactoryTearingSupport(IUnknown* factory) {
    if (!factory) return false;
    IDXGIFactory5* factory5 = nullptr;
    if (FAILED(factory->QueryInterface(__uuidof(IDXGIFactory5), reinterpret_cast<void**>(&factory5))) || !factory5) {
        return false;
    }
    BOOL allowTearing = FALSE;
    const HRESULT hr = factory5->CheckFeatureSupport(
        DXGI_FEATURE_PRESENT_ALLOW_TEARING, &allowTearing, sizeof(allowTearing));
    factory5->Release();
    return SUCCEEDED(hr) && (allowTearing != FALSE);
}


// Injectable OS handle operations for unit-testing WaitableSwapChainController without Win32 handles.
struct WaitableHandleOps {
    void* ctx = nullptr;
    DWORD (*waitFn)(void* ctx, HANDLE h, DWORD timeoutMs) = nullptr;
    BOOL (*closeFn)(void* ctx, HANDLE h) = nullptr;
};

// Borderless-only Waitable SwapChain lifecycle & finite-timeout watchdog (Phase 17.4c).
// Invariant #5:
// - WaitForSingleObjectEx is ALWAYS called with finite timeout (1000 ms, never INFINITE).
// - Never waits on DXGI_PRESENT_TEST or Exclusive Fullscreen.
// - Auto-disables after 3 consecutive WAIT_TIMEOUT results.
// - Always closes the HANDLE via CloseHandle on attach/replace, close(), or destruction.
class WaitableSwapChainController {
public:
    static constexpr DWORD kWaitTimeoutMs = 1000u;
    static constexpr uint32_t kMaxConsecutiveTimeouts = 3u;

    WaitableSwapChainController() = default;
    explicit WaitableSwapChainController(const WaitableHandleOps& ops)
        : useCustomOps_(true), customOps_(ops) {}

    ~WaitableSwapChainController() { close(); }

    WaitableSwapChainController(const WaitableSwapChainController&) = delete;
    WaitableSwapChainController& operator=(const WaitableSwapChainController&) = delete;

    static UINT clampMaxLatency(unsigned configuredMaxLatency) {
        if (configuredMaxLatency == 0u) return 1u;
        return static_cast<UINT>(std::clamp(configuredMaxLatency, 1u, 2u));
    }

    void attach(HANDLE waitHandle) {
        if (waitHandle == reinterpret_cast<HANDLE>(static_cast<intptr_t>(-1))) {
            waitHandle = nullptr;
        }
        if (waitHandle == handle_) {
            consecutiveTimeouts_ = 0u;
            disabledByTimeout_ = false;
            return;
        }
        close();
        handle_ = waitHandle;
        consecutiveTimeouts_ = 0u;
        disabledByTimeout_ = false;
    }

    void close() {
        if (handle_) {
            if (useCustomOps_) {
                if (customOps_.closeFn) {
                    customOps_.closeFn(customOps_.ctx, handle_);
                }
            } else {
                CloseHandle(handle_);
            }
            handle_ = nullptr;
        }
        consecutiveTimeouts_ = 0u;
    }

    bool hasHandle() const { return handle_ != nullptr; }
    bool isActive() const { return handle_ != nullptr && !disabledByTimeout_; }
    bool isDisabledByTimeout() const { return disabledByTimeout_; }
    uint32_t consecutiveTimeouts() const { return consecutiveTimeouts_; }

    // Performs finite-timeout wait when allowed by LatencyManager::arbitrate().
    // Returns true if WAIT_OBJECT_0 was observed; sets *outJustDisabledByTimeout on the 3rd timeout.
    bool waitIfAllowed(bool allowedByArbiter,
                       bool isPresentTest,
                       bool isExclusiveFullscreen,
                       bool* outJustDisabledByTimeout = nullptr) {
        if (outJustDisabledByTimeout) *outJustDisabledByTimeout = false;
        if (!handle_ || disabledByTimeout_ || !allowedByArbiter || isPresentTest || isExclusiveFullscreen) {
            return false;
        }
        const DWORD waitRes = useCustomOps_
            ? (customOps_.waitFn ? customOps_.waitFn(customOps_.ctx, handle_, kWaitTimeoutMs) : WAIT_FAILED)
            : WaitForSingleObjectEx(handle_, kWaitTimeoutMs, FALSE);
        if (waitRes == WAIT_OBJECT_0) {
            consecutiveTimeouts_ = 0u;
            return true;
        }
        if (waitRes == WAIT_TIMEOUT) {
            ++consecutiveTimeouts_;
            if (consecutiveTimeouts_ >= kMaxConsecutiveTimeouts) {
                disabledByTimeout_ = true;
                if (outJustDisabledByTimeout) *outJustDisabledByTimeout = true;
            }
            return false;
        }
        // WAIT_FAILED or unexpected wait result: fail open permanently for this swapchain.
        disabledByTimeout_ = true;
        if (outJustDisabledByTimeout) *outJustDisabledByTimeout = true;
        return false;
    }

private:
    bool useCustomOps_ = false;
    WaitableHandleOps customOps_{};
    HANDLE handle_ = nullptr;
    uint32_t consecutiveTimeouts_ = 0u;
    bool disabledByTimeout_ = false;
};

} // namespace edpe
