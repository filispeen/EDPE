#pragma once

#include <dxgi1_6.h>

#include <algorithm>
#include <cstdint>
#include <utility>

namespace edpe {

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
};

struct D3d11FlipUpgradeResult {
    bool upgraded = false;
    bool tearingEnabled = false;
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

    res.upgraded = true;
    res.tearingEnabled = env.tearingSupported;
    res.bufferCount = targetBuffers;
    return res;
}

inline void sanitizeD3d11FlipResizeParams(bool flipUpgraded,
                                          bool tearingEnabled,
                                          UINT& bufferCount,
                                          UINT& flags) {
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
}

inline UINT sanitizeD3d11FlipPresentFlags(bool tearingEnabled,
                                          UINT syncInterval,
                                          UINT flags,
                                          bool isExclusiveFullscreen) {
    if (tearingEnabled && syncInterval == 0 && !(flags & DXGI_PRESENT_TEST) && !isExclusiveFullscreen) {
        return flags | static_cast<UINT>(DXGI_PRESENT_ALLOW_TEARING);
    }
    if (!tearingEnabled || syncInterval > 0 || (flags & DXGI_PRESENT_TEST) || isExclusiveFullscreen) {
        return flags & ~static_cast<UINT>(DXGI_PRESENT_ALLOW_TEARING);
    }
    return flags;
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

    localRes.upgraded = false;
    localRes.tearingEnabled = false;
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

    localRes.upgraded = false;
    localRes.tearingEnabled = false;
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

} // namespace edpe
