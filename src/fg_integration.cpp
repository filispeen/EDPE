#include "fg_integration.h"

#include "amd_fsr_fg_backend.h"
#include "context_census.h"
#include "log.h"
#include "nvidia_sl_fg_backend.h"
#include "renderdoc_support.h"

#include <d3dcompiler.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <cwchar>

namespace edpe {

namespace {

constexpr UINT kWmEdpeFgCreateChild = WM_APP + 0x4E1;
constexpr UINT kWmEdpeFgResizeChild = WM_APP + 0x4E2;
constexpr UINT kWmEdpeFgDestroyChild = WM_APP + 0x4E3;

struct CreateChildParams {
    HWND parent = nullptr;
    uint32_t width = 0;
    uint32_t height = 0;
    HINSTANCE hInstance = nullptr;
    const wchar_t* className = nullptr;
    HWND outHwnd = nullptr;
};

constexpr const char kDepthExtractCsHlsl[] = R"hlsl(
Texture2D<float4> srcDepth : register(t0);
RWTexture2D<float> dstDepth : register(u0);

[numthreads(8, 8, 1)]
void main(uint3 tid : SV_DispatchThreadID) {
    uint w, h;
    dstDepth.GetDimensions(w, h);
    if (tid.x < w && tid.y < h) {
        dstDepth[tid.xy] = srcDepth.Load(int3(tid.xy, 0)).r;
    }
}
)hlsl";

LRESULT CALLBACK edpeOverlayChildWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_NCHITTEST:
        // Keep the child overlay completely click-through so game & ImGui inputs stay on parent.
        return HTTRANSPARENT;
    case WM_MOUSEACTIVATE:
        return MA_NOACTIVATE;
    case WM_ERASEBKGND:
        return 1;
    default:
        return DefWindowProcW(hwnd, msg, wp, lp);
    }
}

FrameGenerationBackend intToFgBackend(int v) {
    switch (v) {
    case 1: return FrameGenerationBackend::AmdFsrFg;
    case 2: return FrameGenerationBackend::NvidiaDlssG;
    default: return FrameGenerationBackend::Off;
    }
}

DXGI_FORMAT canonicalNonSrgbFormat(DXGI_FORMAT fmt) {
    switch (fmt) {
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:
        return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:
        return DXGI_FORMAT_B8G8R8A8_UNORM;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS:
        return DXGI_FORMAT_R10G10B10A2_UNORM;
    default:
        return fmt;
    }
}

bool areCopyCompatible(DXGI_FORMAT a, DXGI_FORMAT b) {
    return canonicalNonSrgbFormat(a) == canonicalNonSrgbFormat(b);
}

struct EvalHookCtx {
    FrameGenerationManager* manager = nullptr;
    FrameGenerationInputs inputs{};
    bool enabled = false;
    bool evalOk = false;
};

bool prePresentFgCallback(ID3D12GraphicsCommandList* cmdList, void* userCtx) {
    auto* ctx = static_cast<EvalHookCtx*>(userCtx);
    if (!ctx || !ctx->manager) return false;
    ctx->evalOk = ctx->manager->evaluate(cmdList, ctx->inputs, ctx->enabled);
    return ctx->evalOk;
}

} // namespace

FgRuntime& FgRuntime::instance() {
    static FgRuntime s_rt;
    return s_rt;
}

FgRuntime::FgRuntime() {
    auto amd = std::make_unique<AmdFsrFgBackend>();
    amdDllAvailable_ = amd->isAvailable();
    if (!amdDllAvailable_) {
        std::wcsncpy(amdUnavailableReason_, amd->unavailableReason(), 255);
    }
    manager_.registerBackend(std::move(amd));

    auto sl = std::make_unique<NvidiaStreamlineFgBackend>();
    dlssgCapAvailable_ = sl->isAvailable();
    if (!dlssgCapAvailable_) {
        std::wcsncpy(dlssgUnavailableReason_, sl->unavailableReason(), 255);
    }
    manager_.registerBackend(std::move(sl));
}

FgRuntime::~FgRuntime() {
    shutdown();
}

void FgRuntime::joinProbeThread() {
    if (probeThread_.joinable() && probeThread_.get_id() != std::this_thread::get_id()) {
        probeThread_.join();
    }
}

void FgRuntime::applyConfig(int backendInt,
                            int multiplier,
                            bool dynamicMfg,
                            float dynamicTargetFps,
                            bool reflexBoost) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    const FrameGenerationBackend nextBackend = intToFgBackend(backendInt);
    if (nextBackend != configuredBackend_) {
        // Clear prior init-failure latch when user switches backend selection.
        failedBackend_ = FrameGenerationBackend::Off;
        telemetry_.initFailed = false;
    }
    configuredBackend_ = nextBackend;
    requestedMultiplier_ = static_cast<uint32_t>((std::max)(2, (std::min)(multiplier, 4)));
    dynamicMfg_ = dynamicMfg;
    dynamicTargetFps_ = dynamicTargetFps;
    reflexBoost_ = reflexBoost;
    telemetry_.configuredBackend = configuredBackend_;

    if (auto* b = manager_.getBackend(FrameGenerationBackend::NvidiaDlssG)) {
        auto* sl = static_cast<NvidiaStreamlineFgBackend*>(b);
        sl->setLowLatencyBoost(reflexBoost_);
        sl->setDynamicMfgMode(dynamicMfg_, dynamicTargetFps_);
        b->setDebugView(fgDebugView_);
    }
    if (auto* b = manager_.getBackend(FrameGenerationBackend::AmdFsrFg)) {
        b->setDebugView(fgDebugView_);
    }
}

void FgRuntime::setFgDebugView(bool enabled) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    fgDebugView_ = enabled;
    if (auto* b = manager_.getBackend(FrameGenerationBackend::AmdFsrFg)) {
        b->setDebugView(fgDebugView_);
    }
    if (auto* b = manager_.getBackend(FrameGenerationBackend::NvidiaDlssG)) {
        b->setDebugView(fgDebugView_);
    }
}

bool FgRuntime::fgDebugView() const {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    return fgDebugView_;
}

bool FgRuntime::isMotionNeeded() const {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    return configuredBackend_ != FrameGenerationBackend::Off &&
           configuredBackend_ != failedBackend_ &&
           !D3D12ProxyPresenter::isCrossApiPresentBlockedByRenderDoc();
}

void FgRuntime::setTelemetryTimingEnabled(bool enabled) {
    presenter_.setTelemetryTimingEnabled(enabled);
}

void FgRuntime::setFrameLimitFps(float maxFps) {
    const float clamped = (maxFps > 0.0f) ? maxFps : 0.0f;
    if (frameLimitFps_.load(std::memory_order_relaxed) == clamped) return;
    frameLimitFps_.store(clamped, std::memory_order_relaxed);
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (auto* b = manager_.getBackend(FrameGenerationBackend::NvidiaDlssG)) {
        auto* sl = static_cast<NvidiaStreamlineFgBackend*>(const_cast<IFrameGenerationBackend*>(b));
        sl->setFrameLimitFps(clamped);
        reflexLimiterActive_.store(
            manager_.selectedBackend() == FrameGenerationBackend::NvidiaDlssG &&
                sl->isReflexFrameLimiterActive(),
            std::memory_order_relaxed);
    }
}

bool FgRuntime::isReflexFrameLimiterActive() const {
    return reflexLimiterActive_.load(std::memory_order_relaxed);
}

void FgRuntime::onMainSceneRenderStart() {
    if (!nvidiaFgActive_.load(std::memory_order_relaxed)) return;
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (manager_.selectedBackend() != FrameGenerationBackend::NvidiaDlssG) return;
    if (auto* b = manager_.getBackend(FrameGenerationBackend::NvidiaDlssG)) {
        static_cast<NvidiaStreamlineFgBackend*>(const_cast<IFrameGenerationBackend*>(b))
            ->markRenderSubmitStart();
    }
}

bool FgRuntime::handleWindowMessage(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp, LRESULT* outResult) {
    if (msg == kWmEdpeFgCreateChild) {
        auto* p = reinterpret_cast<CreateChildParams*>(lp);
        if (p && p->parent == hwnd && p->className && p->width > 0 && p->height > 0) {
            p->outHwnd = CreateWindowExW(
                WS_EX_TRANSPARENT | WS_EX_NOPARENTNOTIFY | WS_EX_NOACTIVATE,
                p->className,
                L"EDPE_FgOverlay",
                WS_CHILD | WS_VISIBLE | WS_DISABLED,
                0, 0, static_cast<int>(p->width), static_cast<int>(p->height),
                p->parent, nullptr, p->hInstance, nullptr);
            if (p->outHwnd) {
                SetWindowPos(p->outHwnd, HWND_TOP, 0, 0,
                             static_cast<int>(p->width), static_cast<int>(p->height),
                             SWP_NOACTIVATE | SWP_SHOWWINDOW);
            }
        }
        if (outResult) *outResult = p && p->outHwnd ? 1 : 0;
        return true;
    }
    if (msg == kWmEdpeFgResizeChild) {
        HWND child = reinterpret_cast<HWND>(wp);
        const UINT w = LOWORD(lp);
        const UINT h = HIWORD(lp);
        if (child && IsWindow(child) && w > 0 && h > 0) {
            SetWindowPos(child, HWND_TOP, 0, 0, static_cast<int>(w), static_cast<int>(h),
                         SWP_NOACTIVATE | SWP_NOMOVE | SWP_SHOWWINDOW);
        }
        if (outResult) *outResult = 1;
        return true;
    }
    if (msg == kWmEdpeFgDestroyChild) {
        HWND child = reinterpret_cast<HWND>(lp);
        if (child && IsWindow(child)) {
            DestroyWindow(child);
        }
        if (outResult) *outResult = 1;
        return true;
    }
    return false;
}

bool FgRuntime::ensureOverlayWindow(HWND parentHwnd, uint32_t width, uint32_t height) {
    if (!parentHwnd || !IsWindow(parentHwnd) || width == 0 || height == 0) return false;
    if (overlayHwnd_ && IsWindow(overlayHwnd_) && gameHwnd_ == parentHwnd) {
        syncOverlayWindowSize(width, height);
        return true;
    }
    destroyOverlayWindow();

    HINSTANCE hInst = GetModuleHandleW(nullptr);
    static constexpr const wchar_t* kOverlayClass = L"EDPE_FgChildOverlayClass";
    if (!overlayClassAtom_) {
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.style = CS_OWNDC;
        wc.lpfnWndProc = &edpeOverlayChildWndProc;
        wc.hInstance = hInst;
        wc.lpszClassName = kOverlayClass;
        overlayClassAtom_ = RegisterClassExW(&wc);
        if (!overlayClassAtom_ && GetLastError() == ERROR_CLASS_ALREADY_EXISTS) {
            overlayClassAtom_ = 1;
        }
    }

    CreateChildParams params{};
    params.parent = parentHwnd;
    params.width = width;
    params.height = height;
    params.hInstance = hInst;
    params.className = kOverlayClass;

    const DWORD ownerTid = GetWindowThreadProcessId(parentHwnd, nullptr);
    if (ownerTid == GetCurrentThreadId()) {
        handleWindowMessage(parentHwnd, kWmEdpeFgCreateChild, 0,
                            reinterpret_cast<LPARAM>(&params), nullptr);
    } else {
        DWORD_PTR res = 0;
        SendMessageTimeoutW(parentHwnd, kWmEdpeFgCreateChild, 0,
                            reinterpret_cast<LPARAM>(&params),
                            SMTO_ABORTIFHUNG | SMTO_BLOCK, 500, &res);
        // Fallback if parent's WndProc hasn't been hooked or is a test HWND without message pump.
        if (!params.outHwnd) {
            params.outHwnd = CreateWindowExW(
                WS_EX_TRANSPARENT | WS_EX_NOPARENTNOTIFY | WS_EX_NOACTIVATE,
                kOverlayClass,
                L"EDPE_FgOverlay",
                WS_CHILD | WS_VISIBLE | WS_DISABLED,
                0, 0, static_cast<int>(width), static_cast<int>(height),
                parentHwnd, nullptr, hInst, nullptr);
        }
    }

    overlayHwnd_ = params.outHwnd;
    gameHwnd_ = parentHwnd;
    return overlayHwnd_ != nullptr;
}

void FgRuntime::syncOverlayWindowSize(uint32_t width, uint32_t height) {
    if (!overlayHwnd_ || !IsWindow(overlayHwnd_) || !gameHwnd_) return;
    RECT rc{};
    if (GetClientRect(overlayHwnd_, &rc)) {
        const uint32_t curW = static_cast<uint32_t>((std::max)(0L, rc.right - rc.left));
        const uint32_t curH = static_cast<uint32_t>((std::max)(0L, rc.bottom - rc.top));
        if (curW == width && curH == height) return;
    }

    const DWORD ownerTid = GetWindowThreadProcessId(overlayHwnd_, nullptr);
    if (ownerTid == GetCurrentThreadId()) {
        SetWindowPos(overlayHwnd_, HWND_TOP, 0, 0,
                     static_cast<int>(width), static_cast<int>(height),
                     SWP_NOACTIVATE | SWP_NOMOVE | SWP_SHOWWINDOW);
    } else {
        DWORD_PTR res = 0;
        SendMessageTimeoutW(gameHwnd_, kWmEdpeFgResizeChild,
                            reinterpret_cast<WPARAM>(overlayHwnd_),
                            MAKELPARAM(width, height),
                            SMTO_ABORTIFHUNG | SMTO_BLOCK, 200, &res);
    }
}

void FgRuntime::destroyOverlayWindow() {
    if (!overlayHwnd_) return;
    HWND child = overlayHwnd_;
    HWND parent = gameHwnd_;
    overlayHwnd_ = nullptr;
    if (IsWindow(child)) {
        const DWORD ownerTid = GetWindowThreadProcessId(child, nullptr);
        if (ownerTid == GetCurrentThreadId()) {
            DestroyWindow(child);
        } else if (parent && IsWindow(parent)) {
            DWORD_PTR res = 0;
            SendMessageTimeoutW(parent, kWmEdpeFgDestroyChild, 0,
                                reinterpret_cast<LPARAM>(child),
                                SMTO_ABORTIFHUNG | SMTO_BLOCK, 500, &res);
        }
    }
}

bool FgRuntime::ensureDepthExtractCs(ID3D11Device* dev11) {
    if (depthExtractCs_) return true;
    if (!dev11) return false;
    Microsoft::WRL::ComPtr<ID3DBlob> csBlob;
    Microsoft::WRL::ComPtr<ID3DBlob> errBlob;
    if (FAILED(D3DCompile(
            kDepthExtractCsHlsl, sizeof(kDepthExtractCsHlsl) - 1,
            "FgDepthExtract.hlsl", nullptr, nullptr, "main", "cs_5_0",
            D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &csBlob, &errBlob))) {
        return false;
    }
    return SUCCEEDED(dev11->CreateComputeShader(
        csBlob->GetBufferPointer(), csBlob->GetBufferSize(), nullptr, &depthExtractCs_));
}

bool FgRuntime::ensureBridgeResources(ID3D11Device* dev11,
                                      ID3D11DeviceContext* ctx11,
                                      uint32_t renderW,
                                      uint32_t renderH,
                                      uint32_t outW,
                                      uint32_t outH,
                                      DXGI_FORMAT bbFormat) {
    if (!dev11 || !ctx11 || !presenter_.isInitialized() || !renderW || !renderH || !outW || !outH) {
        return false;
    }
    auto& bridge = presenter_.bridge();
    const DXGI_FORMAT cleanOutFmt = canonicalNonSrgbFormat(bbFormat);

    for (uint32_t i = 0; i < kSharedSlotCount; ++i) {
        if (!sharedHudless_[i].isValid() || sharedHudless_[i].width != outW ||
            sharedHudless_[i].height != outH || sharedHudless_[i].format != cleanOutFmt) {
            sharedHudless_[i].reset();
            if (!bridge.createSharedTexture(
                    outW, outH, cleanOutFmt,
                    D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET,
                    sharedHudless_[i])) {
                return false;
            }
            char n11[64]{};
            char n12[64]{};
            std::snprintf(n11, sizeof(n11), "EDPE_FgSharedHudless_%u_D3D11", i);
            std::snprintf(n12, sizeof(n12), "EDPE_FgSharedHudless_%u_D3D12", i);
            SetD3D11DebugName(sharedHudless_[i].d3d11.Get(), n11);
            SetD3D12DebugName(sharedHudless_[i].d3d12.Get(), n12);
        }

        if (!sharedUi_[i].isValid() || sharedUi_[i].width != outW || sharedUi_[i].height != outH) {
            sharedUiUav_[i].Reset();
            sharedUi_[i].reset();
            if (!bridge.createSharedTexture(
                    outW, outH, DXGI_FORMAT_R8G8B8A8_UNORM,
                    D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS,
                    sharedUi_[i])) {
                return false;
            }
            D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
            uavDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            uavDesc.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
            if (FAILED(dev11->CreateUnorderedAccessView(sharedUi_[i].d3d11.Get(), &uavDesc, &sharedUiUav_[i]))) {
                return false;
            }
            char n11[64]{};
            char n12[64]{};
            std::snprintf(n11, sizeof(n11), "EDPE_FgSharedUi_%u_D3D11", i);
            std::snprintf(n12, sizeof(n12), "EDPE_FgSharedUi_%u_D3D12", i);
            SetD3D11DebugName(sharedUi_[i].d3d11.Get(), n11);
            SetD3D12DebugName(sharedUi_[i].d3d12.Get(), n12);
        }

        if (!sharedDepth_[i].isValid() || sharedDepth_[i].width != renderW || sharedDepth_[i].height != renderH) {
            sharedDepthSrv_[i].Reset();
            sharedDepthUav_[i].Reset();
            sharedDepth_[i].reset();
            if (!bridge.createSharedTexture(
                    renderW, renderH, DXGI_FORMAT_R32_FLOAT,
                    D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS,
                    sharedDepth_[i])) {
                return false;
            }
            D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
            srvDesc.Format = DXGI_FORMAT_R32_FLOAT;
            srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
            srvDesc.Texture2D.MipLevels = 1;
            if (FAILED(dev11->CreateShaderResourceView(sharedDepth_[i].d3d11.Get(), &srvDesc, &sharedDepthSrv_[i]))) {
                return false;
            }
            D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
            uavDesc.Format = DXGI_FORMAT_R32_FLOAT;
            uavDesc.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
            if (FAILED(dev11->CreateUnorderedAccessView(sharedDepth_[i].d3d11.Get(), &uavDesc, &sharedDepthUav_[i]))) {
                return false;
            }
            char n11[64]{};
            char n12[64]{};
            std::snprintf(n11, sizeof(n11), "EDPE_FgSharedDepth_%u_D3D11", i);
            std::snprintf(n12, sizeof(n12), "EDPE_FgSharedDepth_%u_D3D12", i);
            SetD3D11DebugName(sharedDepth_[i].d3d11.Get(), n11);
            SetD3D12DebugName(sharedDepth_[i].d3d12.Get(), n12);
        }

        if (!sharedMvec_[i].isValid() || sharedMvec_[i].width != renderW || sharedMvec_[i].height != renderH) {
            sharedMvecSrv_[i].Reset();
            sharedMvecUav_[i].Reset();
            sharedMvec_[i].reset();
            if (!bridge.createSharedTexture(
                    renderW, renderH, DXGI_FORMAT_R16G16_FLOAT,
                    D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS,
                    sharedMvec_[i])) {
                return false;
            }
            D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
            srvDesc.Format = DXGI_FORMAT_R16G16_FLOAT;
            srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
            srvDesc.Texture2D.MipLevels = 1;
            if (FAILED(dev11->CreateShaderResourceView(sharedMvec_[i].d3d11.Get(), &srvDesc, &sharedMvecSrv_[i]))) {
                return false;
            }
            D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
            uavDesc.Format = DXGI_FORMAT_R16G16_FLOAT;
            uavDesc.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
            if (FAILED(dev11->CreateUnorderedAccessView(sharedMvec_[i].d3d11.Get(), &uavDesc, &sharedMvecUav_[i]))) {
                return false;
            }
            char n11[64]{};
            char n12[64]{};
            std::snprintf(n11, sizeof(n11), "EDPE_FgSharedMvec_%u_D3D11", i);
            std::snprintf(n12, sizeof(n12), "EDPE_FgSharedMvec_%u_D3D12", i);
            SetD3D11DebugName(sharedMvec_[i].d3d11.Get(), n11);
            SetD3D12DebugName(sharedMvec_[i].d3d12.Get(), n12);
        }
    }

    if (!uiPackPassInitialized_) {
        uiPackPassInitialized_ = uiPackPass_.initialize(dev11, ctx11);
    }
    return ensureDepthExtractCs(dev11) && uiPackPassInitialized_;
}

bool FgRuntime::extractDepthToShared(ID3D11DeviceContext* ctx,
                                     ID3D11ShaderResourceView* depthSrv,
                                     uint32_t renderW,
                                     uint32_t renderH,
                                     uint32_t slot) {
    if (!ctx || !depthSrv || !depthExtractCs_ || slot >= kSharedSlotCount || !sharedDepthUav_[slot]) {
        return false;
    }
    ctx->CSSetShader(depthExtractCs_.Get(), nullptr, 0);
    ID3D11ShaderResourceView* srvs[1] = {depthSrv};
    ID3D11UnorderedAccessView* uavs[1] = {sharedDepthUav_[slot].Get()};
    ctx->CSSetShaderResources(0, 1, srvs);
    ctx->CSSetUnorderedAccessViews(0, 1, uavs, nullptr);
    ctx->Dispatch((renderW + 7u) / 8u, (renderH + 7u) / 8u, 1u);

    ID3D11ShaderResourceView* nullSrvs[1] = {nullptr};
    ID3D11UnorderedAccessView* nullUavs[1] = {nullptr};
    ctx->CSSetShaderResources(0, 1, nullSrvs);
    ctx->CSSetUnorderedAccessViews(0, 1, nullUavs, nullptr);
    ctx->CSSetShader(nullptr, nullptr, 0);
    return true;
}

bool FgRuntime::acquireDirectWriteTargets(ID3D11Device* dev11,
                                          uint32_t renderW,
                                          uint32_t renderH,
                                          DirectWriteTargets& out) {
    out = {};
    if (!dev11 || !renderW || !renderH) return false;
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (configuredBackend_ == FrameGenerationBackend::Off ||
        !presenter_.isInitialized() ||
        cachedDev11_.Get() != dev11 ||
        !cachedCtx4_) {
        return false;
    }
    const uint32_t slot = presenter_.nextSharedSlot();
    if (slot >= kSharedSlotCount) return false;
    if (!sharedMvec_[slot].isValid() ||
        sharedMvec_[slot].width != renderW || sharedMvec_[slot].height != renderH ||
        !sharedMvecSrv_[slot] || !sharedMvecUav_[slot]) {
        return false;
    }
    if (!sharedDepth_[slot].isValid() ||
        sharedDepth_[slot].width != renderW || sharedDepth_[slot].height != renderH ||
        !sharedDepthSrv_[slot] || !sharedDepthUav_[slot]) {
        return false;
    }
    if (directWriteWaitedSlot_ != slot) {
        presenter_.waitForSharedSlotOnD3D11(cachedCtx4_.Get(), slot);
        directWriteWaitedSlot_ = slot;
    }
    out.slot = slot;
    out.mvecTex = sharedMvec_[slot].d3d11.Get();
    out.mvecSrv = sharedMvecSrv_[slot].Get();
    out.mvecUav = sharedMvecUav_[slot].Get();
    out.depthTex = sharedDepth_[slot].d3d11.Get();
    out.depthSrv = sharedDepthSrv_[slot].Get();
    out.depthUav = sharedDepthUav_[slot].Get();
    return true;
}

void FgRuntime::releaseBridgeResources() {
    for (auto& u : sharedUiUav_) u.Reset();
    for (auto& s : sharedDepthSrv_) s.Reset();
    for (auto& u : sharedDepthUav_) u.Reset();
    for (auto& s : sharedMvecSrv_) s.Reset();
    for (auto& u : sharedMvecUav_) u.Reset();
    for (auto& s : sharedHudless_) s.reset();
    for (auto& s : sharedUi_) s.reset();
    for (auto& s : sharedDepth_) s.reset();
    for (auto& s : sharedMvec_) s.reset();
    depthExtractCs_.Reset();
    uiPackPass_.shutdown();
    uiPackPassInitialized_ = false;
    directWriteWaitedSlot_ = ~0u;
}

void FgRuntime::shutdownLocked(bool keepBridge) {
    nvidiaFgActive_.store(false, std::memory_order_relaxed);
    reflexLimiterActive_.store(false, std::memory_order_relaxed);
    presenter_.setPrePresentCallback(nullptr, nullptr);
    if (presenter_.isInitialized()) {
        presenter_.bridge().waitGpuIdle();
    }
    manager_.shutdown();
    releaseBridgeResources();
    presenter_.shutdown(keepBridge);
    destroyOverlayWindow();
    trackedSwapChain_ = nullptr;
    gameHwnd_ = nullptr;
    cachedDev11_.Reset();
    cachedCtx11_.Reset();
    cachedCtx4_.Reset();
    cachedScHwnd_ = nullptr;
    monotonicFrameIndex_ = 0;
    lastValidRenderW_ = 0;
    lastValidRenderH_ = 0;
    missedSnapLogCount_ = 0;

    telemetry_.active = false;
    telemetry_.activeBackend = FrameGenerationBackend::Off;
    telemetry_.generatedFramesThisCycle = 0;
    telemetry_.presentedFramesThisCycle = 1;
    telemetry_.renderedFps = 0.0f;
    telemetry_.presentedFps = 0.0f;
    telemetry_.fgGpuTimeMs = 0.0f;
}

void FgRuntime::shutdown() {
    joinProbeThread();
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    shutdownLocked(false);
}

void FgRuntime::onResize(IDXGISwapChain* gameSwapChain) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!trackedSwapChain_ || trackedSwapChain_ == gameSwapChain) {
        // Turn off & release FG + proxy swapchain before DXGI ResizeBuffers per SL/FSR docs.
        // Keep the D3D12 bridge device alive so Streamline never sees a second slSetD3DDevice().
        shutdownLocked(true);
    }
}

void FgRuntime::onSwapChainRelease(IUnknown* object) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (trackedSwapChain_ && static_cast<IUnknown*>(trackedSwapChain_) == object) {
        shutdownLocked(false);
    }
}

void FgRuntime::startCapabilitiesProbeAsync(ID3D11Device* d3d11Device) {
    if (!d3d11Device) return;
    if (probeStarted_.exchange(true, std::memory_order_acq_rel)) return;

    if (D3D12ProxyPresenter::isCrossApiPresentBlockedByRenderDoc()) {
        std::lock_guard<std::recursive_mutex> lock(mutex_);
        amdDllAvailable_ = false;
        dlssgCapAvailable_ = false;
        std::wcsncpy(amdUnavailableReason_, L"Blocked while Windows renderdoc.dll is active.", 255);
        std::wcsncpy(dlssgUnavailableReason_, L"Blocked while Windows renderdoc.dll is active.", 255);
        capabilitiesProbed_ = true;
        return;
    }

    bool localAmdAvail = false;
    wchar_t localAmdReason[256]{};
    {
        std::lock_guard<std::recursive_mutex> lock(mutex_);
        if (auto* b = manager_.getBackend(FrameGenerationBackend::AmdFsrFg)) {
            localAmdAvail = b->isAvailable();
            if (!localAmdAvail) {
                std::wcsncpy(localAmdReason, b->unavailableReason(), 255);
            }
        }
    }

    Microsoft::WRL::ComPtr<IDXGIDevice> dxgiDev;
    Microsoft::WRL::ComPtr<IDXGIAdapter> adapter;
    DXGI_ADAPTER_DESC desc{};
    if (SUCCEEDED(d3d11Device->QueryInterface(IID_PPV_ARGS(&dxgiDev))) &&
        SUCCEEDED(dxgiDev->GetAdapter(&adapter))) {
        adapter->GetDesc(&desc);
    }

    if (desc.VendorId != 0x10DE) {
        std::lock_guard<std::recursive_mutex> lock(mutex_);
        amdDllAvailable_ = localAmdAvail;
        if (!amdDllAvailable_ && localAmdReason[0]) {
            std::wcsncpy(amdUnavailableReason_, localAmdReason, 255);
        }
        dlssgCapAvailable_ = false;
        std::wcsncpy(dlssgUnavailableReason_,
                     L"Requires an NVIDIA GeForce RTX 40+ / 50+ GPU.", 255);
        capabilitiesProbed_ = true;
        return;
    }

#if !(defined(EDPE_ENABLE_STREAMLINE) && EDPE_ENABLE_STREAMLINE)
    {
        std::lock_guard<std::recursive_mutex> lock(mutex_);
        amdDllAvailable_ = localAmdAvail;
        if (!amdDllAvailable_ && localAmdReason[0]) {
            std::wcsncpy(amdUnavailableReason_, localAmdReason, 255);
        }
        dlssgCapAvailable_ = false;
        std::wcsncpy(dlssgUnavailableReason_,
                     L"Built without NVIDIA Streamline SDK headers.", 255);
        capabilitiesProbed_ = true;
    }
#else
    {
        std::lock_guard<std::recursive_mutex> lock(mutex_);
        amdDllAvailable_ = localAmdAvail;
        if (!amdDllAvailable_ && localAmdReason[0]) {
            std::wcsncpy(amdUnavailableReason_, localAmdReason, 255);
        }
        std::wcsncpy(dlssgUnavailableReason_,
                     L"Probing NVIDIA DLSS-G capabilities...", 255);
    }

    const LUID adapterLuid = desc.AdapterLuid;
    probeInProgress_.store(true, std::memory_order_release);
    probeThread_ = std::thread([this, adapterLuid]() {
        // Perform LUID-only Streamline capability probe WITHOUT holding mutex_ and without
        // creating a temporary D3D12 device or calling slSetD3DDevice (Streamline DLSS-G §3.0).
        StreamlineStatusSnapshot snap{};
        const bool localDlssgAvail =
            NvidiaStreamlineFgBackend::probeCapabilitiesForLuid(adapterLuid, &snap);

        std::lock_guard<std::recursive_mutex> lock(mutex_);
        dlssgCapAvailable_ = localDlssgAvail;
        if (!dlssgCapAvailable_ && snap.unavailableReason[0] != L'\0') {
            std::wcsncpy(dlssgUnavailableReason_, snap.unavailableReason, 255);
        }
        capabilitiesProbed_ = true;
        probeInProgress_.store(false, std::memory_order_release);
    });
#endif
}

bool FgRuntime::isCapabilitiesProbeInProgress() const {
    return probeInProgress_.load(std::memory_order_acquire);
}

void FgRuntime::ensureCapabilitiesProbed(ID3D11Device* d3d11Device) {
    startCapabilitiesProbeAsync(d3d11Device);
    joinProbeThread();
}

void FgRuntime::onPresent(IDXGISwapChain* gameSwapChain,
                          UINT syncInterval,
                          UINT flags,
                          bool* outPresentedViaProxy,
                          bool overlayMenuVisible) {
    if (outPresentedViaProxy) *outPresentedViaProxy = false;
    if (!gameSwapChain || (flags & DXGI_PRESENT_TEST)) return;

    std::lock_guard<std::recursive_mutex> lock(mutex_);

    telemetry_.configuredBackend = configuredBackend_;
    telemetry_.renderDocBlocked = D3D12ProxyPresenter::isCrossApiPresentBlockedByRenderDoc();
    telemetry_.exclusiveFullscreenBlocked = false;

    if (configuredBackend_ == FrameGenerationBackend::Off || telemetry_.renderDocBlocked) {
        if (presenter_.isInitialized()) {
            shutdownLocked(true);
        }
        if (telemetry_.renderDocBlocked && configuredBackend_ != FrameGenerationBackend::Off) {
            std::wcsncpy(telemetry_.statusMessage,
                         L"Disabled (Windows renderdoc.dll in-process)", 255);
        } else {
            std::wcsncpy(telemetry_.statusMessage, L"Off", 255);
        }
        return;
    }

    if (configuredBackend_ == failedBackend_) {
        return;
    }

    if (configuredBackend_ == FrameGenerationBackend::NvidiaDlssG &&
        probeInProgress_.load(std::memory_order_acquire)) {
        std::wcsncpy(telemetry_.statusMessage, L"Probing NVIDIA DLSS-G capabilities...", 255);
        return;
    }

    BOOL isFullscreen = FALSE;
    if (SUCCEEDED(gameSwapChain->GetFullscreenState(&isFullscreen, nullptr)) && isFullscreen) {
        if (presenter_.isInitialized()) {
            shutdownLocked(true);
        }
        telemetry_.exclusiveFullscreenBlocked = true;
        std::wcsncpy(telemetry_.statusMessage,
                     L"Paused: requires Borderless / Windowed (Exclusive Fullscreen active)",
                     255);
        return;
    }

    Microsoft::WRL::ComPtr<ID3D11Device> dev11 = cachedDev11_;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> ctx11 = cachedCtx11_;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext4> ctx4 = cachedCtx4_;
    HWND scHwnd = cachedScHwnd_;
    if (trackedSwapChain_ != gameSwapChain || !dev11 || !ctx11 || !ctx4 || !scHwnd) {
        DXGI_SWAP_CHAIN_DESC scDesc{};
        if (FAILED(gameSwapChain->GetDesc(&scDesc)) || !scDesc.OutputWindow) {
            return;
        }
        scHwnd = scDesc.OutputWindow;
        if (FAILED(gameSwapChain->GetDevice(IID_PPV_ARGS(&dev11))) || !dev11) {
            return;
        }
        dev11->GetImmediateContext(&ctx11);
        if (!ctx11 || FAILED(ctx11.As(&ctx4))) {
            return;
        }
    }

    Microsoft::WRL::ComPtr<ID3D11Texture2D> gameBackbuffer;
    if (FAILED(gameSwapChain->GetBuffer(0, IID_PPV_ARGS(&gameBackbuffer))) || !gameBackbuffer) {
        return;
    }
    D3D11_TEXTURE2D_DESC bbDesc{};
    gameBackbuffer->GetDesc(&bbDesc);
    const DXGI_FORMAT cleanFormat = canonicalNonSrgbFormat(bbDesc.Format);

    if (presenter_.isInitialized() &&
        (trackedSwapChain_ != gameSwapChain ||
         gameHwnd_ != scHwnd ||
         presenter_.width() != bbDesc.Width ||
         presenter_.height() != bbDesc.Height ||
         presenter_.format() != cleanFormat)) {
        shutdownLocked(true);
    }

    if (!presenter_.isInitialized()) {
        if (!ensureOverlayWindow(scHwnd, bbDesc.Width, bbDesc.Height)) {
            failedBackend_ = configuredBackend_;
            telemetry_.initFailed = true;
            std::wcsncpy(telemetry_.statusMessage, L"Failed to create child overlay HWND", 255);
            return;
        }
        if (!presenter_.initialize(dev11.Get(), overlayHwnd_, bbDesc.Width, bbDesc.Height,
                                   cleanFormat, 3, 0)) {
            destroyOverlayWindow();
            failedBackend_ = configuredBackend_;
            telemetry_.initFailed = true;
            std::wcsncpy(telemetry_.statusMessage, L"D3D12ProxyPresenter init failed", 255);
            return;
        }
        trackedSwapChain_ = gameSwapChain;
    }

    cachedDev11_ = dev11;
    cachedCtx11_ = ctx11;
    cachedCtx4_ = ctx4;
    cachedScHwnd_ = scHwnd;

    if (manager_.selectedBackend() != configuredBackend_) {
        if (auto* b = manager_.getBackend(FrameGenerationBackend::NvidiaDlssG)) {
            auto* sl = static_cast<NvidiaStreamlineFgBackend*>(b);
            sl->setLowLatencyBoost(reflexBoost_);
            sl->setDynamicMfgMode(dynamicMfg_, dynamicTargetFps_);
            sl->setFrameLimitFps(frameLimitFps_.load(std::memory_order_relaxed));
            b->setDebugView(fgDebugView_);
        }
        if (auto* b = manager_.getBackend(FrameGenerationBackend::AmdFsrFg)) {
            b->setDebugView(fgDebugView_);
        }
        if (!manager_.selectBackend(configuredBackend_, &presenter_)) {
            const wchar_t* reason = backendUnavailableReasonLocked(configuredBackend_);
            if (configuredBackend_ == FrameGenerationBackend::AmdFsrFg) {
                amdDllAvailable_ = false;
                if (reason && reason[0]) std::wcsncpy(amdUnavailableReason_, reason, 255);
            } else if (configuredBackend_ == FrameGenerationBackend::NvidiaDlssG) {
                dlssgCapAvailable_ = false;
                if (reason && reason[0]) std::wcsncpy(dlssgUnavailableReason_, reason, 255);
            }
            failedBackend_ = configuredBackend_;
            telemetry_.initFailed = true;
            std::wcsncpy(telemetry_.statusMessage,
                         (reason && reason[0]) ? reason : L"FG backend init failed", 255);
            shutdownLocked(true);
            return;
        }
    }

    syncOverlayWindowSize(bbDesc.Width, bbDesc.Height);

    FgSceneSnapshot snap{};
    const bool hasSnap = ContextCensusGetFgSnapshot(&snap) && snap.valid;

    if (hasSnap && snap.renderWidth > 0 && snap.renderHeight > 0) {
        lastValidRenderW_ = snap.renderWidth;
        lastValidRenderH_ = snap.renderHeight;
    } else if (lastValidRenderW_ > 0 && lastValidRenderH_ > 0) {
        ++missedSnapLogCount_;
        if (missedSnapLogCount_ <= 4 || (missedSnapLogCount_ % 120) == 0) {
            wchar_t msg[192]{};
            std::swprintf(msg, 192,
                          L"EDPE FgRuntime: missed FG snapshot #%llu (preserving render %ux%u)",
                          static_cast<unsigned long long>(missedSnapLogCount_),
                          lastValidRenderW_, lastValidRenderH_);
            EdpeLog(msg);
        }
    }

    const bool hasCachedRender =
        lastValidRenderW_ > 0 && lastValidRenderH_ > 0 &&
        lastValidRenderW_ <= bbDesc.Width && lastValidRenderH_ <= bbDesc.Height;
    const uint32_t renderW = (hasSnap && snap.renderWidth > 0)
                                 ? snap.renderWidth
                                 : (hasCachedRender ? lastValidRenderW_ : bbDesc.Width);
    const uint32_t renderH = (hasSnap && snap.renderHeight > 0)
                                 ? snap.renderHeight
                                 : (hasCachedRender ? lastValidRenderH_ : bbDesc.Height);

    if (!ensureBridgeResources(dev11.Get(), ctx11.Get(), renderW, renderH, bbDesc.Width, bbDesc.Height, cleanFormat)) {
        return;
    }

    ++monotonicFrameIndex_;
    EvalHookCtx evalCtx{};
    evalCtx.manager = &manager_;

    const bool canGenerateThisFrame =
        hasSnap && !snap.isPauseOrMenu && snap.depthSrv && snap.motionVectorsTex;

    FrameGenerationInputs& in = evalCtx.inputs;
    in.renderWidth = renderW;
    in.renderHeight = renderH;
    in.outputWidth = bbDesc.Width;
    in.outputHeight = bbDesc.Height;
    in.overlayMenuVisible = overlayMenuVisible;
    in.frameTimeMs = (hasSnap && snap.frameTimeMs > 0.0f) ? snap.frameTimeMs : 16.6667f;
    in.frameIndex = monotonicFrameIndex_;
    in.reset = !hasSnap || snap.reset || (monotonicFrameIndex_ == 1);
    in.isHdr = hasSnap ? snap.colorIsHdr : false;
    in.isPauseOrMenu = !canGenerateThisFrame;

    const uint32_t slot = presenter_.nextSharedSlot();
    const bool alreadyWaitedSlot = (directWriteWaitedSlot_ == slot);
    directWriteWaitedSlot_ = ~0u;
    if (canGenerateThisFrame) {
        // Ensure D3D12 (PrepareV2 + FG Present) from the previous use of this ring slot
        // has finished reading shared bridge textures before D3D11 overwrites them.
        if (!alreadyWaitedSlot) {
            presenter_.waitForSharedSlotOnD3D11(ctx4.Get(), slot);
        }

        if (snap.motionVectorsTex == sharedMvec_[slot].d3d11.Get()) {
            in.motionVectors = sharedMvec_[slot].d3d12.Get();
        } else {
            D3D11_TEXTURE2D_DESC mvDesc{};
            snap.motionVectorsTex->GetDesc(&mvDesc);
            if (mvDesc.Width == renderW && mvDesc.Height == renderH &&
                mvDesc.Format == DXGI_FORMAT_R16G16_FLOAT) {
                ctx11->CopyResource(sharedMvec_[slot].d3d11.Get(), snap.motionVectorsTex);
                in.motionVectors = sharedMvec_[slot].d3d12.Get();
            }
        }
        bool depthCopied = false;
        if (snap.depthTex == sharedDepth_[slot].d3d11.Get()) {
            in.depth = sharedDepth_[slot].d3d12.Get();
            depthCopied = true;
        } else if (snap.depthTex) {
            D3D11_TEXTURE2D_DESC dDesc{};
            snap.depthTex->GetDesc(&dDesc);
            if (dDesc.Width == renderW && dDesc.Height == renderH &&
                dDesc.MipLevels == 1 && dDesc.ArraySize == 1 &&
                dDesc.SampleDesc.Count == 1 &&
                (dDesc.Format == DXGI_FORMAT_R32_FLOAT ||
                 dDesc.Format == DXGI_FORMAT_R32_TYPELESS ||
                 dDesc.Format == DXGI_FORMAT_D32_FLOAT)) {
                ctx11->CopyResource(sharedDepth_[slot].d3d11.Get(), snap.depthTex);
                in.depth = sharedDepth_[slot].d3d12.Get();
                depthCopied = true;
            }
        }
        if (!depthCopied && extractDepthToShared(ctx11.Get(), snap.depthSrv, renderW, renderH, slot)) {
            in.depth = sharedDepth_[slot].d3d12.Get();
        }
        if (snap.hudlessColorTex) {
            D3D11_TEXTURE2D_DESC hlDesc{};
            snap.hudlessColorTex->GetDesc(&hlDesc);
            if (hlDesc.Width == bbDesc.Width && hlDesc.Height == bbDesc.Height &&
                areCopyCompatible(hlDesc.Format, cleanFormat)) {
                ctx11->CopyResource(sharedHudless_[slot].d3d11.Get(), snap.hudlessColorTex);
                in.hudlessColor = sharedHudless_[slot].d3d12.Get();
            }
        }
        const bool skipUiPackForAmd =
            (manager_.selectedBackend() == FrameGenerationBackend::AmdFsrFg &&
             in.hudlessColor != nullptr);
        if (!skipUiPackForAmd && (snap.uiHdrSrv || snap.uiLdrSrv || snap.uiMultSrv)) {
            if (uiPackPass_.pack(snap.uiHdrSrv,
                                  snap.uiLdrSrv,
                                  snap.uiMultSrv,
                                  snap.uiMultSrv != nullptr,
                                  bbDesc.Width,
                                  bbDesc.Height,
                                  sharedUi_[slot].d3d11.Get(),
                                  sharedUiUav_[slot].Get())) {
                in.packedUiColorAndAlpha = sharedUi_[slot].d3d12.Get();
            }
        } else if (manager_.selectedBackend() == FrameGenerationBackend::NvidiaDlssG &&
                   in.hudlessColor != nullptr &&
                   sharedUi_[slot].isValid() && sharedUiUav_[slot]) {
            static constexpr FLOAT kZeroUi[4] = {0.0f, 0.0f, 0.0f, 0.0f};
            ctx11->ClearUnorderedAccessViewFloat(sharedUiUav_[slot].Get(), kZeroUi);
            in.packedUiColorAndAlpha = sharedUi_[slot].d3d12.Get();
        }
        in.finalBackbuffer = presenter_.currentBackBuffer();
        in.jitterX = snap.jitterX;
        in.jitterY = snap.jitterY;
        in.motionScaleX = snap.motionScaleX;
        in.motionScaleY = snap.motionScaleY;
        in.cameraNow = snap.cameraNow;
        in.cameraPrevious = snap.cameraPrevious;
        in.isPauseOrMenu = !(in.depth != nullptr && in.motionVectors != nullptr);
        evalCtx.enabled = true;
    } else {
        in.cameraNow.worldFromView[0] = 1.0f;
        in.cameraNow.worldFromView[5] = 1.0f;
        in.cameraNow.worldFromView[10] = 1.0f;
        in.cameraNow.scaleX = 1.0f;
        in.cameraNow.scaleY = static_cast<float>(bbDesc.Width) / static_cast<float>((std::max)(1u, bbDesc.Height));
        in.cameraNow.depthB = 0.025f;
        in.cameraPrevious = in.cameraNow;
        in.isPauseOrMenu = true;
        evalCtx.enabled = true;
    }

    const uint32_t requestedExtra =
        (dynamicMfg_ && manager_.activeBackend() && manager_.activeBackend()->isDynamicMfgSupported())
            ? 0xFFFFFFFFu
            : (requestedMultiplier_ > 1 ? requestedMultiplier_ - 1u : 1u);
    manager_.setRequestedExtraFrames(requestedExtra);

    presenter_.setPrePresentCallback(&prePresentFgCallback, &evalCtx);
    HRESULT presentHr = E_FAIL;
    double copyMs = 0.0;
    const bool presentedOk = presenter_.presentFromD3D11Texture(
        ctx4.Get(), gameBackbuffer.Get(), syncInterval, flags, &presentHr, &copyMs, canGenerateThisFrame);
    presenter_.setPrePresentCallback(nullptr, nullptr);

    const bool isNv = (manager_.selectedBackend() == FrameGenerationBackend::NvidiaDlssG);
    nvidiaFgActive_.store(presentedOk && isNv, std::memory_order_relaxed);
    bool rlActive = false;
    if (presentedOk && isNv) {
        if (const auto* b = manager_.activeBackend()) {
            rlActive = static_cast<const NvidiaStreamlineFgBackend*>(b)->isReflexFrameLimiterActive();
        }
    }
    reflexLimiterActive_.store(rlActive, std::memory_order_relaxed);

    lastCopyMs_ = copyMs;

    const auto& mgrDiag = manager_.diagnostics();
    telemetry_.active = presentedOk;
    telemetry_.activeBackend = manager_.selectedBackend();
    telemetry_.pausedForMenu = in.isPauseOrMenu;
    telemetry_.generatedFramesThisCycle = mgrDiag.generatedFramesThisCycle;
    telemetry_.presentedFramesThisCycle = mgrDiag.presentedFramesThisCycle;
    telemetry_.totalGeneratedFrames = mgrDiag.totalGeneratedFrames;
    telemetry_.renderedFps = mgrDiag.renderedFps;
    telemetry_.presentedFps = mgrDiag.presentedFps;
    telemetry_.fgGpuTimeMs = mgrDiag.fgGpuTimeMs;
    telemetry_.d3d12CopyMs = lastCopyMs_;
    if (const auto* activeB = manager_.activeBackend()) {
        telemetry_.maxFramesToGenerate = activeB->maxFramesToGenerate();
        telemetry_.dynamicMfgSupported = activeB->isDynamicMfgSupported();
    } else {
        telemetry_.maxFramesToGenerate = 0;
        telemetry_.dynamicMfgSupported = false;
    }
    std::wcsncpy(telemetry_.statusMessage, mgrDiag.statusMessage, 255);

    if (presentedOk && SUCCEEDED(presentHr)) {
        if (outPresentedViaProxy) *outPresentedViaProxy = true;
    } else {
        // Fail open back to native D3D11 swapchain if proxy presentation ever fails.
        std::wstring msg = L"[EDPE][FG] Proxy present failed; falling back to native Present.";
        EdpeLog(msg.c_str());
        shutdownLocked();
        if (outPresentedViaProxy) *outPresentedViaProxy = false;
    }
}

FgRuntimeTelemetry FgRuntime::telemetry() const {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    return telemetry_;
}

bool FgRuntime::isBackendAvailable(FrameGenerationBackend backend) const {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (D3D12ProxyPresenter::isCrossApiPresentBlockedByRenderDoc()) return false;
    if (backend == FrameGenerationBackend::Off) return true;
    if (backend == FrameGenerationBackend::AmdFsrFg) return amdDllAvailable_;
    if (backend == FrameGenerationBackend::NvidiaDlssG) return dlssgCapAvailable_;
    return false;
}

const wchar_t* FgRuntime::backendUnavailableReason(FrameGenerationBackend backend) const {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    return backendUnavailableReasonLocked(backend);
}

const wchar_t* FgRuntime::backendUnavailableReasonLocked(FrameGenerationBackend backend) const {
    if (D3D12ProxyPresenter::isCrossApiPresentBlockedByRenderDoc()) {
        return L"Blocked while Windows renderdoc.dll is in-process.";
    }
    if (backend == FrameGenerationBackend::AmdFsrFg) {
        if (const auto* b = manager_.getBackend(FrameGenerationBackend::AmdFsrFg)) {
            const wchar_t* r = b->unavailableReason();
            if (r && r[0]) return r;
        }
        if (amdUnavailableReason_[0]) return amdUnavailableReason_;
    } else if (backend == FrameGenerationBackend::NvidiaDlssG) {
        if (const auto* b = manager_.getBackend(FrameGenerationBackend::NvidiaDlssG)) {
            const wchar_t* r = b->unavailableReason();
            if (r && r[0]) return r;
        }
        if (dlssgUnavailableReason_[0]) return dlssgUnavailableReason_;
    }
    return L"";
}

} // namespace edpe
