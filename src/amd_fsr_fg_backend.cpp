#include "amd_fsr_fg_backend.h"

#include "amd_antilag2_dx12_backend.h"
#include "amd_fsr_fg_logic.h"
#include "guarded_call.h"
#include "log.h"

#include <atomic>
#include <cfloat>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#if defined(EDPE_ENABLE_FFX_FG) && EDPE_ENABLE_FFX_FG
#include <ffx_api.h>
#include <ffx_api_loader.h>
#include <dx12/ffx_api_dx12.h>
#include <ffx_framegeneration.h>
#include <dx12/ffx_api_framegeneration_dx12.h>
#endif

namespace edpe {

namespace {

HMODULE loadSiblingDll(const wchar_t* dllName) {
    if (HMODULE already = GetModuleHandleW(dllName)) return already;

    wchar_t selfPath[MAX_PATH]{};
    HMODULE selfMod = nullptr;
    if (GetModuleHandleExW(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCWSTR>(&loadSiblingDll),
            &selfMod) &&
        selfMod &&
        GetModuleFileNameW(selfMod, selfPath, MAX_PATH) > 0) {
        std::filesystem::path candidate = std::filesystem::path(selfPath).parent_path() / dllName;
        if (HMODULE loaded = LoadLibraryExW(candidate.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH)) {
            return loaded;
        }
    }
    return LoadLibraryW(dllName);
}

void logFfxError(const wchar_t* stage, uint32_t rc) {
    wchar_t buf[256]{};
    std::swprintf(buf, 256, L"EDPE AmdFsrFg: %ls failed (rc=%u)", stage, rc);
    EdpeLog(buf);
}

#if defined(EDPE_ENABLE_FFX_FG) && EDPE_ENABLE_FFX_FG
// A provider call that throws is turned into an error code the caller handles (see guarded_call.h).
template <typename Call>
ffxReturnCode_t callFfxGuarded(const wchar_t* stage, std::atomic<bool>* threw, Call&& call) {
    return callGuarded<ffxReturnCode_t>(FFX_API_RETURN_ERROR, threw, std::forward<Call>(call), [&](const char* what) {
        wchar_t buf[384]{};
        if (what && what[0]) {
            std::swprintf(buf, 384, L"EDPE AmdFsrFg: %ls threw an exception: %.200hs", stage, what);
        } else {
            std::swprintf(buf, 384, L"EDPE AmdFsrFg: %ls threw an exception", stage);
        }
        EdpeLog(buf);
    });
}
#endif

} // namespace

struct AmdFsrFgBackend::Impl {
    std::mutex mutex;
    D3D12ProxyPresenter* presenter = nullptr;
    bool initialized = false;
    bool forceResetNext = false;
    bool debugTearLines = false;
    bool debugPacingLines = false;
    bool debugView = false;
    AmdAntiLag2D3D12Backend* antiLag2 = nullptr;
    bool antiLag2Enabled = false;
    std::atomic<bool> antiLag2Abandoned{false};

    uint32_t activeWidth = 0;
    uint32_t activeHeight = 0;
    uint32_t fgMaxRenderW = 0;
    uint32_t fgMaxRenderH = 0;
    uint32_t lastRenderW = 0;
    uint32_t lastRenderH = 0;
    DXGI_FORMAT activeBackbufferFmt = DXGI_FORMAT_UNKNOWN;
    DXGI_FORMAT activeHudlessFmt = DXGI_FORMAT_UNKNOWN;
    bool activeIsHdr = false;
    bool activeLowResMv = false;
    bool asyncWorkloadsSupported = false;
    bool hasRegisteredUiState = false;
    ID3D12Resource* lastRegisteredUiRes = nullptr;
    char providerVersion[64] = "unavailable";
    std::vector<uint64_t> offeredVersionIds;
    std::vector<std::string> offeredVersionNames;
    bool queriedOfferedVersions = false;
    wchar_t unavailableMsg[256] = L"";
    wchar_t lastErrorMsg[256] = L"";

#if defined(EDPE_ENABLE_FFX_FG) && EDPE_ENABLE_FFX_FG
    HMODULE loaderDll = nullptr;
    HMODULE providerDll = nullptr;
    ffxFunctions ffx{};
    ffxContext swapChainCtx = nullptr;
    ffxContext fgCtx = nullptr;
    bool swapChainWrapped = false;
    // Set when a provider call threw: the contexts are in an unknown state, so they are never called again
    // (and never destroyed, which would throw again). Frame generation stays off until the backend is
    // initialized again. Atomic because fgDispatchCallback can run on the swap chain's present thread.
    std::atomic<bool> faulted{false};

    bool ensureLoaderLoaded() {
        if (ffx.CreateContext && ffx.DestroyContext && ffx.Configure && ffx.Query && ffx.Dispatch) {
            return true;
        }
        // Load provider DLL explicitly alongside loader so relative/altered search finds it reliably.
        if (!providerDll) {
            providerDll = loadSiblingDll(L"amd_fidelityfx_framegeneration_dx12.dll");
        }
        if (!loaderDll) {
            loaderDll = loadSiblingDll(L"amd_fidelityfx_loader_dx12.dll");
        }
        if (!loaderDll) {
            std::swprintf(unavailableMsg, 256,
                          L"Missing amd_fidelityfx_loader_dx12.dll beside dxgi.dll / executable");
            return false;
        }
        ffxLoadFunctions(&ffx, loaderDll);
        if (!ffx.CreateContext || !ffx.DestroyContext || !ffx.Configure ||
            !ffx.Query || !ffx.Dispatch) {
            std::swprintf(unavailableMsg, 256,
                          L"amd_fidelityfx_loader_dx12.dll missing ffx_api entry points");
            return false;
        }
        if (!providerDll) {
            std::swprintf(unavailableMsg, 256,
                          L"Missing amd_fidelityfx_framegeneration_dx12.dll beside loader");
            return false;
        }
        unavailableMsg[0] = L'\0';
        return true;
    }

    static ffxReturnCode_t fgDispatchCallback(ffxDispatchDescFrameGeneration* params, void* pUserCtx) {
        auto* self = static_cast<Impl*>(pUserCtx);
        // faulted first: destroyFgContextOnly() clears fgCtx from another thread once a fault is set, so a faulted
        // backend must not read it.
        if (!self || !params || !self->ffx.Dispatch || self->faulted || !self->fgCtx) {
            return FFX_API_RETURN_ERROR_PARAMETER;
        }
        return callFfxGuarded(L"ffxDispatch(FrameGeneration callback)", &self->faulted,
                              [&] { return self->ffx.Dispatch(&self->fgCtx, &params->header); });
    }

    void destroyFgContextOnly() {
        if (!fgCtx) return;
        if (faulted) {
            fgCtx = nullptr;
            activeWidth = 0;
            activeHeight = 0;
            fgMaxRenderW = 0;
            fgMaxRenderH = 0;
            lastRenderW = 0;
            lastRenderH = 0;
            activeHudlessFmt = DXGI_FORMAT_UNKNOWN;
            asyncWorkloadsSupported = false;
            hasRegisteredUiState = false;
            lastRegisteredUiRes = nullptr;
            return;
        }
        // Disable FG first so FrameInterpolationSwapChain flushes any in-flight GPU work
        // before destroying resources (avoids D3D12 OBJECT_DELETED_WHILE_STILL_IN_USE).
        ffxConfigureDescFrameGeneration cfg{};
        cfg.header.type = FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATION;
        cfg.swapChain = presenter ? presenter->swapChain() : nullptr;
        cfg.frameGenerationEnabled = false;
        cfg.presentCallback = nullptr;
        cfg.frameGenerationCallback = nullptr;
        cfg.HUDLessColor = FfxApiResource{};
        callFfxGuarded(L"ffxConfigure(FrameGeneration disable)", &faulted,
                       [&] { return ffx.Configure(&fgCtx, &cfg.header); });

        if (!antiLag2Abandoned.load(std::memory_order_acquire) &&
            antiLag2 && presenter && presenter->swapChain()) {
            antiLag2->registerWithFsrSwapChain(presenter->swapChain(), false);
        }

        if (swapChainCtx && !faulted) {
            ffxConfigureDescFrameGenerationSwapChainRegisterUiResourceDX12 uiCfg{};
            uiCfg.header.type = FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_REGISTERUIRESOURCE_DX12;
            uiCfg.uiResource = FfxApiResource{};
            uiCfg.flags = 0;
            callFfxGuarded(L"ffxConfigure(RegisterUiResourceDX12 clear)", &faulted,
                           [&] { return ffx.Configure(&swapChainCtx, &uiCfg.header); });
        }

        if (!faulted) {
            callFfxGuarded(L"ffxDestroyContext(FrameGeneration)", &faulted,
                           [&] { return ffx.DestroyContext(&fgCtx, nullptr); });
        }
        fgCtx = nullptr;
        activeWidth = 0;
        activeHeight = 0;
        fgMaxRenderW = 0;
        fgMaxRenderH = 0;
        lastRenderW = 0;
        lastRenderH = 0;
        activeHudlessFmt = DXGI_FORMAT_UNKNOWN;
        asyncWorkloadsSupported = false;
        hasRegisteredUiState = false;
        lastRegisteredUiRes = nullptr;
    }

    void queryOfferedVersions(ID3D12Device* dev) {
        if (queriedOfferedVersions || !dev || !ffx.Query || faulted) return;
        queriedOfferedVersions = true;
        offeredVersionIds.clear();
        offeredVersionNames.clear();

        uint64_t count = 0;
        ffxQueryDescGetVersions query{};
        query.header.type = FFX_API_QUERY_DESC_TYPE_GET_VERSIONS;
        query.createDescType = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION;
        query.device = dev;
        query.outputCount = &count;

        ffxReturnCode_t rc = callFfxGuarded(L"ffxQuery(FG versions count)", &faulted,
                                            [&] { return ffx.Query(nullptr, &query.header); });
        if (rc != FFX_API_RETURN_OK || faulted) {
            wchar_t msg[192]{};
            std::swprintf(msg, 192, L"EDPE AmdFsrFg: AMD's runtime reported no FG versions (rc=%u)", rc);
            EdpeLog(msg);
            return;
        }
        if (count > 0) {
            std::vector<uint64_t> ids(static_cast<size_t>(count), 0);
            std::vector<const char*> names(static_cast<size_t>(count), nullptr);
            query.outputCount = &count;
            query.versionIds = ids.data();
            query.versionNames = names.data();
            rc = callFfxGuarded(L"ffxQuery(FG versions list)", &faulted,
                                [&] { return ffx.Query(nullptr, &query.header); });
            if (rc != FFX_API_RETURN_OK || faulted) {
                wchar_t msg[192]{};
                std::swprintf(msg, 192, L"EDPE AmdFsrFg: reading FG version list failed (rc=%u)", rc);
                EdpeLog(msg);
                return;
            }
            const size_t n = (std::min)(static_cast<size_t>(count), names.size());
            offeredVersionIds.assign(ids.begin(), ids.begin() + static_cast<ptrdiff_t>(n));
            offeredVersionNames.reserve(n);
            for (size_t i = 0; i < n; ++i) {
                // Copy names immediately; FFX docs warn versionNames may reuse static buffers.
                offeredVersionNames.emplace_back(names[i] ? names[i] : "");
            }
        }
        const std::string list = fg_logic::formatFgProviderList(offeredVersionNames);
        wchar_t msg[320]{};
        if (!list.empty()) {
            std::swprintf(msg, 320, L"EDPE AmdFsrFg: AMD's runtime offers FG %hs", list.c_str());
        } else {
            std::swprintf(msg, 320, L"EDPE AmdFsrFg: AMD's runtime offers no FG providers for this GPU");
        }
        EdpeLog(msg);
    }

    static bool isVersionNegotiationRetryable(ffxReturnCode_t rc) {
        return rc == FFX_API_RETURN_ERROR_PARAMETER ||
               rc == FFX_API_RETURN_NO_PROVIDER ||
               rc == FFX_API_RETURN_ERROR_UNKNOWN_DESCTYPE ||
               rc == FFX_API_RETURN_PROVIDER_NO_SUPPORT_NEW_DESCTYPE;
    }

    bool ensureFgContext(const FrameGenerationInputs& inputs) {
        const DXGI_FORMAT bbFmt = presenter->format();
        const DXGI_FORMAT hudlessFmt = inputs.hudlessColor
                                           ? inputs.hudlessColor->GetDesc().Format
                                           : bbFmt;
        const bool lowResMv = (inputs.renderWidth < inputs.outputWidth) ||
                              (inputs.renderHeight < inputs.outputHeight);

        if (fgCtx && activeWidth == inputs.outputWidth && activeHeight == inputs.outputHeight &&
            inputs.renderWidth <= fgMaxRenderW && inputs.renderHeight <= fgMaxRenderH &&
            activeBackbufferFmt == bbFmt && activeHudlessFmt == hudlessFmt &&
            activeIsHdr == inputs.isHdr && activeLowResMv == lowResMv) {
            return true;
        }

        destroyFgContextOnly();
        lastErrorMsg[0] = L'\0';

        ID3D12Device* dev12 = presenter->bridge().d3d12Device();
        queryOfferedVersions(dev12);
        if (faulted) return false;

        const uint32_t maxRenW = inputs.outputWidth;
        const uint32_t maxRenH = inputs.outputHeight;
        const uint32_t baseFlags =
            FFX_FRAMEGENERATION_ENABLE_DEPTH_INVERTED |
            FFX_FRAMEGENERATION_ENABLE_DEPTH_INFINITE |
            (!lowResMv ? FFX_FRAMEGENERATION_ENABLE_DISPLAY_RESOLUTION_MOTION_VECTORS : 0u) |
            (inputs.isHdr ? FFX_FRAMEGENERATION_ENABLE_HIGH_DYNAMIC_RANGE : 0u);
        // Keep FSR FG synchronous on the bridge's Direct queue to avoid WDDM cross-API
        // preemption spikes against D3D11 and ensure slotPresentFence_ covers FG reads.
        const bool tryAsync = false;

        const auto attempts = fg_logic::buildFgContextAttempts(
            FFX_FRAMEGENERATION_VERSION, offeredVersionIds, offeredVersionNames);
        fg_logic::FgCreateAttempt succeededAttempt{};
        ffxReturnCode_t lastRc = FFX_API_RETURN_ERROR;

        for (const auto& attempt : attempts) {
            if (faulted) return false;

            ffxCreateBackendDX12Desc backendDesc{};
            backendDesc.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_DX12;
            backendDesc.device = dev12;

            ffxOverrideVersion overrideDesc{};
            overrideDesc.header.type = FFX_API_DESC_TYPE_OVERRIDE_VERSION;
            overrideDesc.versionId = attempt.overrideVersionId;

            ffxCreateContextDescFrameGenerationVersion verDesc{};
            verDesc.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION_VERSION;
            verDesc.version = attempt.apiVersion;

            ffxCreateContextDescFrameGenerationHudless hudlessDesc{};
            hudlessDesc.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION_HUDLESS;
            hudlessDesc.hudlessBackBufferFormat = ffxApiGetSurfaceFormatDX12(hudlessFmt);

            ffxApiHeader* tail = &backendDesc.header;
            if (attempt.overrideVersionId != 0) {
                overrideDesc.header.pNext = tail;
                tail = &overrideDesc.header;
            }
            if (attempt.includeVersionDesc) {
                verDesc.header.pNext = tail;
                tail = &verDesc.header;
            }
            if (hudlessFmt != bbFmt) {
                hudlessDesc.header.pNext = tail;
                tail = &hudlessDesc.header;
            }

            ffxCreateContextDescFrameGeneration fgDesc{};
            fgDesc.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION;
            fgDesc.header.pNext = tail;
            fgDesc.displaySize = {inputs.outputWidth, inputs.outputHeight};
            fgDesc.maxRenderSize = {maxRenW, maxRenH};
            fgDesc.backBufferFormat = ffxApiGetSurfaceFormatDX12(bbFmt);
            fgDesc.flags = baseFlags;

            fgCtx = nullptr;
            lastRc = callFfxGuarded(L"ffxCreateContext(FrameGeneration)", &faulted,
                                    [&] { return ffx.CreateContext(&fgCtx, &fgDesc.header, nullptr); });
            if (lastRc == FFX_API_RETURN_OK && fgCtx) {
                succeededAttempt = attempt;
                break;
            }
            fgCtx = nullptr;
            if (faulted || !isVersionNegotiationRetryable(lastRc)) {
                break;
            }
        }

        if (lastRc != FFX_API_RETURN_OK || !fgCtx) {
            logFfxError(L"ffxCreateContext(FrameGeneration)", lastRc);
            const std::string offeredList = fg_logic::formatFgProviderList(offeredVersionNames);
            if (!offeredList.empty()) {
                std::swprintf(lastErrorMsg, 256,
                              L"FSR FG context failed (rc=%u, offered: %hs)",
                              lastRc, offeredList.c_str());
            } else {
                std::swprintf(lastErrorMsg, 256,
                              L"FSR FG context failed (rc=%u)", lastRc);
            }
            fgCtx = nullptr;
            return false;
        }

        ffxQueryGetProviderVersion verQuery{};
        verQuery.header.type = FFX_API_QUERY_DESC_TYPE_GET_PROVIDER_VERSION;
        const ffxReturnCode_t verRc = callFfxGuarded(L"ffxQuery(ProviderVersion)", &faulted,
                                                     [&] { return ffx.Query(&fgCtx, &verQuery.header); });
        if (verRc == FFX_API_RETURN_OK && verQuery.versionName) {
            std::snprintf(providerVersion, sizeof(providerVersion), "%s", verQuery.versionName);
        }
        if (faulted) return false;

        {
            wchar_t msg[320]{};
            if (succeededAttempt.includeVersionDesc) {
                uint32_t maj = 0, min = 0, pat = 0;
                fg_logic::decodeFfxVersion(succeededAttempt.apiVersion, &maj, &min, &pat);
                std::swprintf(msg, 320,
                              L"EDPE AmdFsrFg: FG context created (provider=%hs, api=%u.%u.%u, %ux%u, lowResMv=%d, hdr=%d, override=%d)",
                              providerVersion, maj, min, pat,
                              inputs.outputWidth, inputs.outputHeight,
                              lowResMv ? 1 : 0, inputs.isHdr ? 1 : 0,
                              succeededAttempt.overrideVersionId != 0 ? 1 : 0);
            } else {
                std::swprintf(msg, 320,
                              L"EDPE AmdFsrFg: FG context created (provider=%hs, api=default, %ux%u, lowResMv=%d, hdr=%d, override=%d)",
                              providerVersion,
                              inputs.outputWidth, inputs.outputHeight,
                              lowResMv ? 1 : 0, inputs.isHdr ? 1 : 0,
                              succeededAttempt.overrideVersionId != 0 ? 1 : 0);
            }
            EdpeLog(msg);
        }

        activeWidth = inputs.outputWidth;
        activeHeight = inputs.outputHeight;
        fgMaxRenderW = maxRenW;
        fgMaxRenderH = maxRenH;
        activeBackbufferFmt = bbFmt;
        activeHudlessFmt = hudlessFmt;
        activeIsHdr = inputs.isHdr;
        activeLowResMv = lowResMv;
        asyncWorkloadsSupported = tryAsync;
        lastErrorMsg[0] = L'\0';
        return true;
    }
#endif
};

AmdFsrFgBackend::AmdFsrFgBackend() : impl_(std::make_unique<Impl>()) {}

AmdFsrFgBackend::~AmdFsrFgBackend() {
    shutdown();
}

bool AmdFsrFgBackend::isAvailable() const {
#if defined(EDPE_ENABLE_FFX_FG) && EDPE_ENABLE_FFX_FG
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->ensureLoaderLoaded();
#else
    return false;
#endif
}

const wchar_t* AmdFsrFgBackend::unavailableReason() const {
#if defined(EDPE_ENABLE_FFX_FG) && EDPE_ENABLE_FFX_FG
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (!impl_->ensureLoaderLoaded()) {
        return impl_->unavailableMsg;
    }
    if (impl_->lastErrorMsg[0] != L'\0') {
        return impl_->lastErrorMsg;
    }
    return L"";
#else
    return L"Built without FidelityFX SDK v2.4+ (EDPE_ENABLE_FFX_FG=0)";
#endif
}

bool AmdFsrFgBackend::initialize(D3D12ProxyPresenter* presenter) {
#if defined(EDPE_ENABLE_FFX_FG) && EDPE_ENABLE_FFX_FG
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (impl_->initialized && impl_->presenter == presenter) return true;
    // A fault belongs to the contexts that threw. Clear it only once none is left, so a throw on a live context
    // (for example from the present thread) is never discarded by this reset.
    if (!impl_->fgCtx && !impl_->swapChainCtx) impl_->faulted = false;
    if (!presenter || !presenter->isInitialized() || !presenter->dxgiFactory() ||
        !presenter->targetHwnd() || !presenter->bridge().commandQueue()) {
        return false;
    }
    if (!impl_->ensureLoaderLoaded()) {
        return false;
    }

    impl_->lastErrorMsg[0] = L'\0';
    impl_->queriedOfferedVersions = false;
    impl_->offeredVersionIds.clear();
    impl_->offeredVersionNames.clear();

    const bool hadPlainSc = (presenter->swapChain() != nullptr);
    if (hadPlainSc) {
        IDXGISwapChain4* rawSc = presenter->detachSwapChainForWrap();
        if (rawSc) rawSc->Release();
    }

    DXGI_SWAP_CHAIN_DESC1 scDesc = sanitizeFlipSwapChainDesc(
        presenter->width(), presenter->height(),
        presenter->format(), presenter->bufferCount(),
        presenter->swapChainFlags(), presenter->isTearingSupported());

    const auto scCandidates =
        fg_logic::buildSwapChainVersionCandidates(FFX_FRAMEGENERATION_SWAPCHAIN_DX12_VERSION);
    IDXGISwapChain4* wrappedSc = nullptr;
    ffxReturnCode_t rc = FFX_API_RETURN_ERROR;

    for (const uint32_t verCandidate : scCandidates) {
        if (impl_->faulted) break;
        wrappedSc = nullptr;

        ffxCreateContextDescFrameGenerationSwapChainVersionDX12 scVer{};
        scVer.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_VERSION_DX12;
        scVer.version = verCandidate;

        ffxCreateContextDescFrameGenerationSwapChainForHwndDX12 hwndDesc{};
        hwndDesc.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_FOR_HWND_DX12;
        hwndDesc.header.pNext = (verCandidate != 0) ? &scVer.header : nullptr;
        hwndDesc.swapchain = &wrappedSc;
        hwndDesc.hwnd = presenter->targetHwnd();
        hwndDesc.desc = &scDesc;
        hwndDesc.fullscreenDesc = nullptr;
        hwndDesc.dxgiFactory = presenter->dxgiFactory();
        hwndDesc.gameQueue = presenter->bridge().commandQueue();

        impl_->swapChainCtx = nullptr;
        rc = callFfxGuarded(L"ffxCreateContext(SwapChainForHwndDX12)", &impl_->faulted,
                            [&] { return impl_->ffx.CreateContext(&impl_->swapChainCtx, &hwndDesc.header, nullptr); });
        if (rc == FFX_API_RETURN_OK && impl_->swapChainCtx && wrappedSc) {
            break;
        }
        if (impl_->swapChainCtx && !impl_->faulted) {
            callFfxGuarded(L"ffxDestroyContext(SwapChain, partial)", &impl_->faulted,
                           [&] { return impl_->ffx.DestroyContext(&impl_->swapChainCtx, nullptr); });
        }
        impl_->swapChainCtx = nullptr;
        if (wrappedSc) {
            wrappedSc->Release();
            wrappedSc = nullptr;
        }
        if (impl_->faulted || !Impl::isVersionNegotiationRetryable(rc)) {
            break;
        }
    }

    if (rc != FFX_API_RETURN_OK || !impl_->swapChainCtx || !wrappedSc) {
        logFfxError(L"ffxCreateContext(SwapChainForHwndDX12)", rc);
        std::swprintf(impl_->lastErrorMsg, 256, L"SwapChainForHwndDX12 failed (rc=%u)", rc);
        impl_->swapChainCtx = nullptr;
        if (hadPlainSc && !presenter->suppressPlainSwapChainRestore()) {
            presenter->recreatePlainSwapChain();
        }
        return false;
    }

    if (!presenter->attachWrappedSwapChain(wrappedSc)) {
        if (IDXGISwapChain4* detached = presenter->detachSwapChainForWrap()) {
            detached->Release();
        }
        if (!impl_->faulted) {
            callFfxGuarded(L"ffxDestroyContext(SwapChain, attach failed)", &impl_->faulted,
                           [&] { return impl_->ffx.DestroyContext(&impl_->swapChainCtx, nullptr); });
        }
        impl_->swapChainCtx = nullptr;
        if (hadPlainSc && !presenter->suppressPlainSwapChainRestore()) {
            presenter->recreatePlainSwapChain();
        }
        return false;
    }

    presenter->dxgiFactory()->MakeWindowAssociation(presenter->targetHwnd(), DXGI_MWA_NO_ALT_ENTER);

    impl_->presenter = presenter;
    impl_->swapChainWrapped = true;
    impl_->initialized = true;
    impl_->forceResetNext = true;
    impl_->hasRegisteredUiState = false;
    impl_->lastRegisteredUiRes = nullptr;
    return true;
#else
    (void)presenter;
    return false;
#endif
}

void AmdFsrFgBackend::shutdown() {
#if defined(EDPE_ENABLE_FFX_FG) && EDPE_ENABLE_FFX_FG
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (!impl_->initialized) return;

    impl_->destroyFgContextOnly();
    impl_->hasRegisteredUiState = false;
    impl_->lastRegisteredUiRes = nullptr;

    if (impl_->presenter) {
        impl_->presenter->waitAllGpuIdle();
    }
    if (impl_->swapChainWrapped && impl_->presenter) {
        if (IDXGISwapChain4* sc = impl_->presenter->detachSwapChainForWrap()) {
            sc->Release();
        }
    }

    if (impl_->swapChainCtx) {
        if (!impl_->faulted) {
            callFfxGuarded(L"ffxDestroyContext(SwapChain)", &impl_->faulted,
                           [&] { return impl_->ffx.DestroyContext(&impl_->swapChainCtx, nullptr); });
        }
        impl_->swapChainCtx = nullptr;
    }

    if (impl_->swapChainWrapped && impl_->presenter && impl_->presenter->isInitialized() &&
        !impl_->presenter->suppressPlainSwapChainRestore()) {
        impl_->presenter->recreatePlainSwapChain();
    }

    impl_->swapChainWrapped = false;
    impl_->presenter = nullptr;
    impl_->initialized = false;
#endif
}

bool AmdFsrFgBackend::isFaulted() const {
#if defined(EDPE_ENABLE_FFX_FG) && EDPE_ENABLE_FFX_FG
    return impl_->faulted;
#else
    return false;
#endif
}

bool AmdFsrFgBackend::evaluate(ID3D12GraphicsCommandList* cmdList,
                               const FrameGenerationInputs& inputs,
                               bool enabled,
                               uint32_t /*requestedExtraFrames*/,
                               uint32_t* outGeneratedFrames) {
    if (outGeneratedFrames) *outGeneratedFrames = 0;
#if defined(EDPE_ENABLE_FFX_FG) && EDPE_ENABLE_FFX_FG
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (!impl_->initialized || !impl_->presenter || !cmdList || impl_->faulted) return false;
    if (!enabled) {
        if (impl_->antiLag2 && impl_->presenter && impl_->presenter->swapChain()) {
            impl_->antiLag2->registerWithFsrSwapChain(impl_->presenter->swapChain(), false);
        }
        if (!impl_->fgCtx) {
            return true;
        }
        ffxConfigureDescFrameGeneration cfg{};
        cfg.header.type = FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATION;
        cfg.swapChain = impl_->presenter->swapChain();
        cfg.presentCallback = nullptr;
        cfg.presentCallbackUserContext = nullptr;
        cfg.frameGenerationCallback = nullptr;
        cfg.frameGenerationCallbackUserContext = nullptr;
        cfg.frameGenerationEnabled = false;
        cfg.allowAsyncWorkloads = false;
        cfg.HUDLessColor = FfxApiResource{};
        cfg.flags = 0;
        cfg.onlyPresentGenerated = false;
        cfg.generationRect = {0, 0, static_cast<int32_t>(inputs.outputWidth), static_cast<int32_t>(inputs.outputHeight)};
        cfg.frameID = inputs.frameIndex;
        const ffxReturnCode_t cfgRc = callFfxGuarded(L"ffxConfigure(FrameGeneration/StandDown)", &impl_->faulted,
                                                     [&] { return impl_->ffx.Configure(&impl_->fgCtx, &cfg.header); });
        if (cfgRc != FFX_API_RETURN_OK) {
            logFfxError(L"ffxConfigure(FrameGeneration/StandDown)", cfgRc);
            return false;
        }
        return true;
    }
    if (!impl_->ensureFgContext(inputs)) return false;

    // HUDLessColor and RegisterUiResourceDX12 are mutually exclusive UI paths in FSR FG.
    // When HUDLessColor is supplied, the backbuffer already carries composited game UI + ImGui,
    // so let FSR FG extract UI via (backbuffer - HUDLessColor) and avoid double-compositing UI.
    const bool usePackedUi = (!inputs.hudlessColor && inputs.packedUiColorAndAlpha != nullptr);
    ID3D12Resource* desiredUiRes = usePackedUi ? inputs.packedUiColorAndAlpha : nullptr;
    if (!impl_->hasRegisteredUiState || impl_->lastRegisteredUiRes != desiredUiRes) {
        ffxConfigureDescFrameGenerationSwapChainRegisterUiResourceDX12 uiCfg{};
        uiCfg.header.type = FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_REGISTERUIRESOURCE_DX12;
        if (usePackedUi) {
            uiCfg.uiResource = ffxApiGetResourceDX12(
                inputs.packedUiColorAndAlpha, FFX_API_RESOURCE_STATE_COMMON);
            uiCfg.flags = FFX_FRAMEGENERATION_UI_COMPOSITION_FLAG_USE_PREMUL_ALPHA |
                          FFX_FRAMEGENERATION_UI_COMPOSITION_FLAG_ENABLE_INTERNAL_UI_DOUBLE_BUFFERING;
        } else {
            uiCfg.uiResource = FfxApiResource{};
            uiCfg.flags = 0;
        }
        const ffxReturnCode_t uiRc = callFfxGuarded(L"ffxConfigure(RegisterUiResourceDX12)", &impl_->faulted,
                                                    [&] { return impl_->ffx.Configure(&impl_->swapChainCtx, &uiCfg.header); });
        if (uiRc != FFX_API_RETURN_OK) {
            logFfxError(L"ffxConfigure(RegisterUiResourceDX12)", uiRc);
            return false;
        }
        impl_->hasRegisteredUiState = true;
        impl_->lastRegisteredUiRes = desiredUiRes;
    }

    uint32_t dispatchFlags = 0;
    if (impl_->debugTearLines) dispatchFlags |= FFX_FRAMEGENERATION_FLAG_DRAW_DEBUG_TEAR_LINES;
    if (impl_->debugPacingLines) dispatchFlags |= FFX_FRAMEGENERATION_FLAG_DRAW_DEBUG_PACING_LINES;
    if (impl_->debugView) dispatchFlags |= FFX_FRAMEGENERATION_FLAG_DRAW_DEBUG_VIEW;

    // 1. Strict FSR SDK 2.4 order: Configure -> Dispatch(PrepareV2) -> Present/Dispatch(FG).
    ffxConfigureDescFrameGeneration cfg{};
    cfg.header.type = FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATION;
    cfg.swapChain = impl_->presenter->swapChain();
    cfg.presentCallback = nullptr;
    cfg.presentCallbackUserContext = nullptr;
    cfg.frameGenerationCallback = enabled ? &Impl::fgDispatchCallback : nullptr;
    cfg.frameGenerationCallbackUserContext = enabled ? impl_.get() : nullptr;
    cfg.frameGenerationEnabled = enabled;
    cfg.allowAsyncWorkloads = impl_->asyncWorkloadsSupported;
    cfg.HUDLessColor = inputs.hudlessColor
                           ? ffxApiGetResourceDX12(inputs.hudlessColor, FFX_API_RESOURCE_STATE_COMMON)
                           : FfxApiResource{};
    cfg.flags = dispatchFlags;
    cfg.onlyPresentGenerated = false;
    cfg.generationRect = {0, 0, static_cast<int32_t>(inputs.outputWidth), static_cast<int32_t>(inputs.outputHeight)};
    cfg.frameID = inputs.frameIndex;

    const ffxReturnCode_t cfgRc = callFfxGuarded(L"ffxConfigure(FrameGeneration)", &impl_->faulted,
                                                 [&] { return impl_->ffx.Configure(&impl_->fgCtx, &cfg.header); });
    if (cfgRc != FFX_API_RETURN_OK) {
        logFfxError(L"ffxConfigure(FrameGeneration)", cfgRc);
        return false;
    }

    FgCameraMatrices camMats{};
    if (!computeFgCameraMatrices(inputs.cameraNow, inputs.cameraPrevious, &camMats)) {
        return false;
    }

    // Transition shared inputs from COMMON -> NON_PIXEL_SHADER_RESOURCE for PrepareV2 compute,
    // then back to COMMON before cmdList ends.
    D3D11D3D12Bridge::transitionResources2(
        cmdList,
        inputs.depth, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
        inputs.motionVectors, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);

    ffxDispatchDescFrameGenerationPrepareV2 prep{};
    prep.header.type = FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION_PREPARE_V2;
    prep.frameID = inputs.frameIndex;
    prep.flags = dispatchFlags;
    prep.commandList = cmdList;
    prep.renderSize = {inputs.renderWidth, inputs.renderHeight};
    prep.jitterOffset = {inputs.jitterX, inputs.jitterY};
    prep.motionVectorScale = {inputs.motionScaleX, inputs.motionScaleY};
    prep.frameTimeDelta = inputs.frameTimeMs;
    const bool renderSizeChanged =
        (impl_->lastRenderW != 0 && impl_->lastRenderH != 0) &&
        (impl_->lastRenderW != inputs.renderWidth || impl_->lastRenderH != inputs.renderHeight);
    if (renderSizeChanged) {
        impl_->forceResetNext = true;
    }
    impl_->lastRenderW = inputs.renderWidth;
    impl_->lastRenderH = inputs.renderHeight;
    prep.reset = inputs.reset || impl_->forceResetNext;
    // FFX_FRAMEGENERATION_ENABLE_DEPTH_INVERTED | FFX_FRAMEGENERATION_ENABLE_DEPTH_INFINITE:
    // FidelityFX swaps near/far for reversed-infinite depth (cameraNear=FLT_MAX, cameraFar=nearPlane).
    prep.cameraNear = FLT_MAX;
    prep.cameraFar = camMats.nearPlane;
    prep.cameraFovAngleVertical = camMats.verticalFovRad;
    prep.viewSpaceToMetersFactor = inputs.viewSpaceToMeters;
    prep.depth = ffxApiGetResourceDX12(inputs.depth, FFX_API_RESOURCE_STATE_COMPUTE_READ);
    prep.motionVectors = ffxApiGetResourceDX12(inputs.motionVectors, FFX_API_RESOURCE_STATE_COMPUTE_READ);

    prep.cameraPosition[0] = camMats.position.x;
    prep.cameraPosition[1] = camMats.position.y;
    prep.cameraPosition[2] = camMats.position.z;
    prep.cameraUp[0] = camMats.up.x;
    prep.cameraUp[1] = camMats.up.y;
    prep.cameraUp[2] = camMats.up.z;
    prep.cameraRight[0] = camMats.right.x;
    prep.cameraRight[1] = camMats.right.y;
    prep.cameraRight[2] = camMats.right.z;
    prep.cameraForward[0] = camMats.forward.x;
    prep.cameraForward[1] = camMats.forward.y;
    prep.cameraForward[2] = camMats.forward.z;

    if (impl_->antiLag2 && impl_->presenter && impl_->presenter->swapChain()) {
        impl_->antiLag2->registerWithFsrSwapChain(impl_->presenter->swapChain(), impl_->antiLag2Enabled);
        if (impl_->antiLag2Enabled) {
            impl_->antiLag2->markEndOfFrameRendering();
        }
    }

    const ffxReturnCode_t prepRc = callFfxGuarded(L"ffxDispatch(PrepareV2)", &impl_->faulted,
                                                  [&] { return impl_->ffx.Dispatch(&impl_->fgCtx, &prep.header); });

    D3D11D3D12Bridge::transitionResources2(
        cmdList,
        inputs.depth, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON,
        inputs.motionVectors, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);

    if (prepRc != FFX_API_RETURN_OK) {
        logFfxError(L"ffxDispatch(PrepareV2)", prepRc);
        return false;
    }

    impl_->forceResetNext = false;
    if (outGeneratedFrames) *outGeneratedFrames = 1;
    return true;
#else
    (void)cmdList;
    (void)inputs;
    (void)enabled;
    return false;
#endif
}

void AmdFsrFgBackend::resetHistory() {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->forceResetNext = true;
}

void AmdFsrFgBackend::setDebugFlags(bool tearLines, bool pacingLines, bool debugView) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->debugTearLines = tearLines;
    impl_->debugPacingLines = pacingLines;
    impl_->debugView = debugView;
}

void AmdFsrFgBackend::abandonAntiLag2ForProcessExit() {
    if (!impl_) return;
    impl_->antiLag2Abandoned.store(true, std::memory_order_release);
}

void AmdFsrFgBackend::setAntiLag2Backend(AmdAntiLag2D3D12Backend* backend, bool enabled) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (impl_->antiLag2 && impl_->antiLag2 != backend && impl_->presenter && impl_->presenter->swapChain()) {
        impl_->antiLag2->registerWithFsrSwapChain(impl_->presenter->swapChain(), false);
    }
    impl_->antiLag2 = backend;
    impl_->antiLag2Enabled = (backend != nullptr) && enabled;
    if (!impl_->antiLag2Enabled && backend && impl_->presenter && impl_->presenter->swapChain()) {
        backend->registerWithFsrSwapChain(impl_->presenter->swapChain(), false);
    }
}

void AmdFsrFgBackend::setDebugView(bool enabled) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->debugView = enabled;
}

bool AmdFsrFgBackend::isDebugViewEnabled() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->debugView;
}

bool AmdFsrFgBackend::queryGpuMemoryUsage(uint64_t* outFgTotalBytes,
                                          uint64_t* outSwapChainTotalBytes) const {
    if (outFgTotalBytes) *outFgTotalBytes = 0;
    if (outSwapChainTotalBytes) *outSwapChainTotalBytes = 0;
#if defined(EDPE_ENABLE_FFX_FG) && EDPE_ENABLE_FFX_FG
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (!impl_->initialized) return false;

    if (outFgTotalBytes && impl_->fgCtx && !impl_->faulted) {
        FfxApiEffectMemoryUsage usage{};
        ffxQueryDescFrameGenerationGetGPUMemoryUsage q{};
        q.header.type = FFX_API_QUERY_DESC_TYPE_FRAMEGENERATION_GPU_MEMORY_USAGE;
        q.gpuMemoryUsageFrameGeneration = &usage;
        const ffxReturnCode_t queryRc = callFfxGuarded(L"ffxQuery(FrameGeneration memory usage)", &impl_->faulted,
                                                       [&] { return impl_->ffx.Query(&impl_->fgCtx, &q.header); });
        if (queryRc == FFX_API_RETURN_OK) {
            *outFgTotalBytes = usage.totalUsageInBytes;
        }
    }
    if (outSwapChainTotalBytes && impl_->swapChainCtx && !impl_->faulted) {
        FfxApiEffectMemoryUsage usage{};
        ffxQueryFrameGenerationSwapChainGetGPUMemoryUsageDX12 q{};
        q.header.type = FFX_API_QUERY_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_GPU_MEMORY_USAGE_DX12;
        q.gpuMemoryUsageFrameGenerationSwapchain = &usage;
        const ffxReturnCode_t queryRc = callFfxGuarded(L"ffxQuery(SwapChain memory usage)", &impl_->faulted,
                                                       [&] { return impl_->ffx.Query(&impl_->swapChainCtx, &q.header); });
        if (queryRc == FFX_API_RETURN_OK) {
            *outSwapChainTotalBytes = usage.totalUsageInBytes;
        }
    }
    return true;
#else
    return false;
#endif
}

const char* AmdFsrFgBackend::providerVersionString() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->providerVersion;
}

} // namespace edpe
