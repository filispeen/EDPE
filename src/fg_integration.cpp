#include "fg_integration.h"

#include "amd_antilag2_dx12_backend.h"
#include "intel_xell_backend.h"
#include "amd_fsr_fg_backend.h"
#include "amd_fsr_fg_logic.h"
#include "config.h"
#include "profiler.h"
#include "context_census.h"
#include "latency_manager.h"
#include "log.h"
#include "mod_compat.h"
#include "motion_pass.h"
#include "nvidia_sl_fg_backend.h"
#include "nvidia_dlss_nr_backend.h"
#include "renderdoc_support.h"
#include "upscaler_backend.h"

#include "d3d_compile_flags.h"
#include <d3dcompiler.h>
#include "shader_cache.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <cwchar>

namespace edpe {

namespace {

constexpr UINT kWmEdpeFgCreateChild = WM_APP + 0x4E1;
constexpr UINT kWmEdpeFgResizeChild = WM_APP + 0x4E2;
constexpr UINT kWmEdpeFgDestroyChild = WM_APP + 0x4E3;
constexpr UINT kWmEdpeFgShowChild = WM_APP + 0x4E4;

std::atomic<HWND> g_fgOverlayHwnd{nullptr};
std::atomic<bool> g_fgOverlayForwardInput{false};

bool isForwardableOverlayInputMessage(UINT msg) noexcept {
    switch (msg) {
    case WM_KEYDOWN:
    case WM_KEYUP:
    case WM_SYSKEYDOWN:
    case WM_SYSKEYUP:
    case WM_CHAR:
    case WM_SYSCHAR:
    case WM_DEADCHAR:
    case WM_SYSDEADCHAR:
    case WM_MOUSEMOVE:
    case WM_LBUTTONDOWN:
    case WM_LBUTTONUP:
    case WM_LBUTTONDBLCLK:
    case WM_RBUTTONDOWN:
    case WM_RBUTTONUP:
    case WM_RBUTTONDBLCLK:
    case WM_MBUTTONDOWN:
    case WM_MBUTTONUP:
    case WM_MBUTTONDBLCLK:
    case WM_XBUTTONDOWN:
    case WM_XBUTTONUP:
    case WM_XBUTTONDBLCLK:
    case WM_MOUSEWHEEL:
    case WM_MOUSEHWHEEL:
        return true;
    default:
        return false;
    }
}

bool shouldForwardOverlayInput() {
    if (mod_compat::getSnapshot().dxgiChained) return true;
    return GetModuleHandleW(L"reshade.dll") != nullptr ||
           GetModuleHandleW(L"ReShade64.dll") != nullptr;
}

// KNOWN ISSUE (RX 7900 XTX, FSR 4): toggling frame generation can leave the game window in a state with a
// persistent metronome judder below the display rate. Evidence (2026-11-30, same machine and scene): the judder
// appears in some sessions and not others, and clears sometimes via minimize, sometimes via an upscaler toggle,
// sometimes by itself. Submission-side metrics are identical between clean and juddering sessions, so the
// divergence is downstream of Present, in DWM's composition state. Newest capture evidence clock-aligns the judder
// to the FG-enable transient: the first ~175 ms of the flip chain after enable, with no protection marker firing
// and steady-state clean. Read: a suspected race inside the FG arm/teardown lifecycle latches a bad presentation
// state; unproven, no deterministic fix known. A candidate fix is forcing an FSR 4 reinitialization whenever FG is
// disabled; that needs its own design and test cycle and is deliberately not shipped here. Rare path: users set
// FG once and play.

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

bool isRunningUnderWine() {
    static const bool s_wine = []() {
        HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
        return ntdll && (GetProcAddress(ntdll, "wine_get_version") != nullptr);
    }();
    return s_wine;
}

template <size_t N>
void copyWideTrunc(wchar_t (&dst)[N], const wchar_t* src) {
    if (!src) {
        dst[0] = L'\0';
        return;
    }
    std::wcsncpy(dst, src, N - 1);
    dst[N - 1] = L'\0';
}

void resolveOverlayClientSize(HWND parentHwnd,
                              uint32_t fallbackW,
                              uint32_t fallbackH,
                              uint32_t& outW,
                              uint32_t& outH) {
    outW = fallbackW;
    outH = fallbackH;
    if (!parentHwnd || !IsWindow(parentHwnd)) return;
    RECT rc{};
    if (GetClientRect(parentHwnd, &rc)) {
        const long w = rc.right - rc.left;
        const long h = rc.bottom - rc.top;
        if (w > 0 && h > 0) {
            outW = static_cast<uint32_t>(w);
            outH = static_cast<uint32_t>(h);
        }
    }
}

DXGI_COLOR_SPACE_TYPE desiredSwapChainColorSpace(DXGI_FORMAT cleanFmt, bool isHdr) {
    if (cleanFmt == DXGI_FORMAT_R16G16B16A16_FLOAT) {
        return DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709;
    }
    if (cleanFmt == DXGI_FORMAT_R10G10B10A2_UNORM && isHdr) {
        return DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020;
    }
    return DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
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
        copyWideTrunc(amdUnavailableReason_, amd->unavailableReason());
    }
    manager_.registerBackend(std::move(amd));

    auto sl = std::make_unique<NvidiaStreamlineFgBackend>();
    dlssgCapAvailable_ = sl->isAvailable();
    if (!dlssgCapAvailable_) {
        copyWideTrunc(dlssgUnavailableReason_, sl->unavailableReason());
    }
    manager_.registerBackend(std::move(sl));
    telemetry_.renderDocBlocked = D3D12ProxyPresenter::isCrossApiPresentBlockedByRenderDoc();
}

FgRuntime::~FgRuntime() {
    if (processExiting_.load(std::memory_order_acquire)) {
        return;
    }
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
                            bool reflexBoost,
                            int dlssgPreset) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    const FrameGenerationBackend nextBackend = intToFgBackend(backendInt);
    if (nextBackend != configuredBackend_) {
        // Clear prior init-failure latch when user switches backend selection.
        failedBackend_ = FrameGenerationBackend::Off;
        telemetry_.initFailed = false;
        evalFailureGate_.reset();
    }
    configuredBackend_ = nextBackend;
    requestedMultiplier_ = static_cast<uint32_t>((std::max)(2, (std::min)(multiplier, 4)));
    dynamicMfg_ = dynamicMfg;
    dynamicTargetFps_ = dynamicTargetFps;
    reflexBoost_ = reflexBoost;
    dlssgPreset_ = sanitizeDlssgPreset(dlssgPreset);
    telemetry_.configuredBackend = configuredBackend_;
    telemetry_.dlssgPreset = static_cast<uint32_t>(dlssgPreset_);
    updateMotionNeededLocked();

    if (auto* b = manager_.getBackend(FrameGenerationBackend::NvidiaDlssG)) {
        auto* sl = static_cast<NvidiaStreamlineFgBackend*>(b);
        sl->setLowLatencyBoost(reflexBoost_);
        const float overrideTarget = dynamicTargetFpsOverride_.load(std::memory_order_relaxed);
        const float effectiveDynTarget = (dynamicTargetFps_ > 0.0f && overrideTarget > 0.0f)
            ? (std::min)(dynamicTargetFps_, overrideTarget)
            : ((dynamicTargetFps_ > 0.0f) ? dynamicTargetFps_ : overrideTarget);
        sl->setDynamicMfgMode(dynamicMfg_, effectiveDynTarget);
        sl->setDlssgPreset(dlssgPreset_);
        b->setDebugView(fgDebugView_);
    }
    if (auto* b = manager_.getBackend(FrameGenerationBackend::AmdFsrFg)) {
        b->setDebugView(fgDebugView_);
    }

    if (configuredBackend_ == FrameGenerationBackend::Off && !presenter_.isInitialized()) {
        telemetry_.exclusiveFullscreenBlocked = false;
        telemetry_.renderDocBlocked = D3D12ProxyPresenter::isCrossApiPresentBlockedByRenderDoc();
        wcscpy_s(telemetry_.statusMessage, L"Off");
        fastOffReady_.store(true, std::memory_order_release);
    } else {
        fastOffReady_.store(false, std::memory_order_release);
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

void FgRuntime::updateMotionNeededLocked() {
    const bool failed = (configuredBackend_ != FrameGenerationBackend::Off &&
                         configuredBackend_ == failedBackend_);
    configuredBackendAtomic_.store(configuredBackend_, std::memory_order_relaxed);
    initFailedAtomic_.store(failed, std::memory_order_relaxed);
    const bool needed =
        configuredBackend_ != FrameGenerationBackend::Off &&
        !failed &&
        !D3D12ProxyPresenter::isCrossApiPresentBlockedByRenderDoc();
    motionNeeded_.store(needed, std::memory_order_relaxed);
}

bool FgRuntime::isMotionNeeded() const {
    return motionNeeded_.load(std::memory_order_relaxed);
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

void FgRuntime::setDynamicTargetFpsOverride(float targetFps) {
    const float clamped = (targetFps > 0.0f) ? targetFps : 0.0f;
    if (dynamicTargetFpsOverride_.load(std::memory_order_relaxed) == clamped) return;
    dynamicTargetFpsOverride_.store(clamped, std::memory_order_relaxed);
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (auto* b = manager_.getBackend(FrameGenerationBackend::NvidiaDlssG)) {
        auto* sl = static_cast<NvidiaStreamlineFgBackend*>(const_cast<IFrameGenerationBackend*>(b));
        const float effectiveDynTarget = (dynamicTargetFps_ > 0.0f && clamped > 0.0f)
            ? (std::min)(dynamicTargetFps_, clamped)
            : ((dynamicTargetFps_ > 0.0f) ? dynamicTargetFps_ : clamped);
        sl->setDynamicMfgMode(dynamicMfg_, effectiveDynTarget);
    }
}

bool FgRuntime::isReflexFrameLimiterActive() const {
    return reflexLimiterActive_.load(std::memory_order_relaxed);
}

void FgRuntime::onMainSceneRenderStart() {
    const bool nvActive = nvidiaFgActive_.load(std::memory_order_relaxed);
    const bool xlActive = intelXeLLActiveAtomic_.load(std::memory_order_relaxed);
    if (!nvActive && !xlActive) return;
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (nvActive && manager_.selectedBackend() == FrameGenerationBackend::NvidiaDlssG) {
        if (auto* b = manager_.getBackend(FrameGenerationBackend::NvidiaDlssG)) {
            static_cast<NvidiaStreamlineFgBackend*>(const_cast<IFrameGenerationBackend*>(b))
                ->markRenderSubmitStart();
        }
    }
    if (xlActive && intelXeLL_ && intelXeLL_->isActive()) {
        const uint64_t fid = intelXeLLNextFrameId_.load(std::memory_order_relaxed);
        if (fid != 0 && intelXeLLRenderSubmitStartedFrame_ != fid) {
            intelXeLL_->setMarker(LatencyMarker::SimulationEnd, fid);
            intelXeLL_->setMarker(LatencyMarker::RenderSubmitStart, fid);
            intelXeLLRenderSubmitStartedFrame_ = fid;
        }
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
                WS_CHILD | WS_VISIBLE,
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
    if (msg == kWmEdpeFgShowChild) {
        HWND child = reinterpret_cast<HWND>(wp);
        const int showCmd = static_cast<int>(lp);
        if (child && IsWindow(child)) {
            ShowWindow(child, showCmd);
        }
        if (outResult) *outResult = 1;
        return true;
    }
    if (msg == kWmEdpeFgDestroyChild) {
        HWND child = reinterpret_cast<HWND>(lp);
        if (child && g_fgOverlayHwnd.load(std::memory_order_acquire) == child) {
            g_fgOverlayForwardInput.store(false, std::memory_order_release);
            g_fgOverlayHwnd.store(nullptr, std::memory_order_release);
        }
        if (child && IsWindow(child)) {
            DestroyWindow(child);
        }
        if (outResult) *outResult = 1;
        return true;
    }
    return false;
}

void FgRuntime::forwardInputToOverlay(HWND parentHwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (!g_fgOverlayForwardInput.load(std::memory_order_acquire)) return;
    if (!isForwardableOverlayInputMessage(msg)) return;
    HWND overlay = g_fgOverlayHwnd.load(std::memory_order_acquire);
    if (!overlay || overlay == parentHwnd || !IsWindow(overlay)) return;
    if (GetParent(overlay) != parentHwnd) return;
    PostMessageW(overlay, msg, wp, lp);
}

bool FgRuntime::ensureOverlayWindow(HWND parentHwnd, uint32_t width, uint32_t height) {
    if (!parentHwnd || !IsWindow(parentHwnd) || width == 0 || height == 0) return false;
    uint32_t clientW = width;
    uint32_t clientH = height;
    resolveOverlayClientSize(parentHwnd, width, height, clientW, clientH);

    if (overlayHwnd_ && IsWindow(overlayHwnd_) && overlayParentHwnd_ == parentHwnd) {
        gameHwnd_ = parentHwnd;
        syncOverlayWindowSize(clientW, clientH);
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
    params.width = clientW;
    params.height = clientH;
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
                WS_CHILD | WS_VISIBLE,
                0, 0, static_cast<int>(clientW), static_cast<int>(clientH),
                parentHwnd, nullptr, hInst, nullptr);
        }
    }

    overlayHwnd_ = params.outHwnd;
    overlayParentHwnd_ = overlayHwnd_ ? parentHwnd : nullptr;
    gameHwnd_ = parentHwnd;
    const bool forwardInput = overlayHwnd_ != nullptr && shouldForwardOverlayInput();
    g_fgOverlayForwardInput.store(forwardInput, std::memory_order_release);
    g_fgOverlayHwnd.store(overlayHwnd_, std::memory_order_release);
    if (forwardInput) {
        wchar_t msg[160]{};
        swprintf_s(msg, L"EDPE: FG overlay input forwarding enabled for chained DXGI/ReShade (hwnd=0x%p)",
                   overlayHwnd_);
        EdpeLog(msg);
    }
    return overlayHwnd_ != nullptr;
}

void FgRuntime::syncOverlayWindowSize(uint32_t fallbackWidth, uint32_t fallbackHeight) {
    if (!overlayHwnd_ || !IsWindow(overlayHwnd_) || !gameHwnd_) return;
    uint32_t width = fallbackWidth;
    uint32_t height = fallbackHeight;
    resolveOverlayClientSize(gameHwnd_, fallbackWidth, fallbackHeight, width, height);
    if (width == 0 || height == 0) return;

    RECT rc{};
    if (GetClientRect(overlayHwnd_, &rc)) {
        const uint32_t curW = static_cast<uint32_t>((std::max)(0L, rc.right - rc.left));
        const uint32_t curH = static_cast<uint32_t>((std::max)(0L, rc.bottom - rc.top));
        if (curW == width && curH == height && IsWindowVisible(overlayHwnd_)) return;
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

// Formats the destroy-child failure line for destroyOverlayWindow(). Declared in fg_integration.h so the unit
// test calls this real formatter; the wording is a pinned contract with that test.
int formatDestroyChildFailure(wchar_t (&out)[224], bool sent, DWORD err, DWORD_PTR res) {
    return swprintf_s(out, L"EDPE FG: destroy-child send %ls (error %lu, res=%llu); child stays until its thread exits",
                      sent ? L"not acted on" : L"failed", static_cast<unsigned long>(err),
                      static_cast<unsigned long long>(res));
}

int formatFgInputsDiagLog(wchar_t (&out)[320], const FgInputsDiagFields& f) {
    const wchar_t* tag = L"Off";
    switch (f.backend) {
    case FrameGenerationBackend::AmdFsrFg: tag = L"AmdFsrFg"; break;
    case FrameGenerationBackend::NvidiaDlssG: tag = L"NvidiaDlssG"; break;
    case FrameGenerationBackend::Off:
    default: break;
    }
    return swprintf_s(
        out,
        L"EDPE FgRuntime: FG inputs backend=%ls lowResMv=%d dilated=%d viewmodelNearScale=%.4f onFoot=%d weaponMatched=%u hudlessFmt=%u bbRawFmt=%u bbCleanFmt=%u render=%ux%u out=%ux%u hdr=%d",
        tag,
        f.lowResMv ? 1 : 0,
        f.dilated ? 1 : 0,
        f.viewmodelNearScale,
        f.onFoot ? 1 : 0,
        f.weaponMatched,
        f.hudlessFmt,
        f.bbRawFmt,
        f.bbCleanFmt,
        f.renderW, f.renderH,
        f.outW, f.outH,
        f.isHdr ? 1 : 0);
}

void FgRuntime::hideOverlayWindow() {
    if (!overlayHwnd_ || !IsWindow(overlayHwnd_)) return;
    HWND parent = gameHwnd_ ? gameHwnd_ : overlayParentHwnd_;
    const DWORD ownerTid = GetWindowThreadProcessId(overlayHwnd_, nullptr);
    if (ownerTid == GetCurrentThreadId()) {
        ShowWindow(overlayHwnd_, SW_HIDE);
    } else if (parent && IsWindow(parent)) {
        DWORD_PTR res = 0;
        SendMessageTimeoutW(parent, kWmEdpeFgShowChild,
                            reinterpret_cast<WPARAM>(overlayHwnd_),
                            static_cast<LPARAM>(SW_HIDE),
                            SMTO_ABORTIFHUNG | SMTO_BLOCK, 200, &res);
    }
}

void FgRuntime::destroyOverlayWindow() {
    if (!overlayHwnd_) return;
    HWND child = overlayHwnd_;
    HWND parent = gameHwnd_ ? gameHwnd_ : overlayParentHwnd_;
    overlayHwnd_ = nullptr;
    overlayParentHwnd_ = nullptr;
    g_fgOverlayForwardInput.store(false, std::memory_order_release);
    g_fgOverlayHwnd.store(nullptr, std::memory_order_release);
    if (IsWindow(child)) {
        const DWORD ownerTid = GetWindowThreadProcessId(child, nullptr);
        if (ownerTid == GetCurrentThreadId()) {
            DestroyWindow(child);
        } else if (parent && IsWindow(parent)) {
            DWORD_PTR res = 0;
            const BOOL sent = SendMessageTimeoutW(parent, kWmEdpeFgDestroyChild, 0,
                                                  reinterpret_cast<LPARAM>(child),
                                                  SMTO_ABORTIFHUNG | SMTO_BLOCK, 500, &res);
            if (!sent || res != 1) {
                // One send, one bound (500 ms), one log; no retry. A !sent failure is either a hang
                // (SMTO_ABORTIFHUNG, error 1460) or a race where the window died in between
                // (ERROR_INVALID_WINDOW_HANDLE, 1400). A sent send with res != 1 means the parent's WndProc did
                // not act on the destroy - an unhooked parent answers via DefWindowProcW with 0 - so the child
                // stays alive without acting. Either way the child stays until its owning thread exits; log so
                // the leak is visible.
                const DWORD err = sent ? 0 : GetLastError();
                wchar_t message[224];
                formatDestroyChildFailure(message, sent, err, res);
                EdpeLog(message);
            }
        } else {
            // Cross-thread destroy needs a live parent to send the destroy message to. With no live parent there
            // is nothing this thread may do: the child belongs to another thread, so DestroyWindow here is not
            // allowed. The child handle is released by the OS when its owning thread exits; reaping it from
            // here would need a cross-thread DestroyWindow, which is what the message path above exists to do.
            EdpeLog(kFgDestroyChildNoParentMessage);
        }
    }
}

bool FgRuntime::ensureDepthExtractCs(ID3D11Device* dev11) {
    if (depthExtractCs_) return true;
    if (!dev11) return false;
    Microsoft::WRL::ComPtr<ID3DBlob> csBlob;
    Microsoft::WRL::ComPtr<ID3DBlob> errBlob;
    if (FAILED(edpe::compileShaderCached(
            kDepthExtractCsHlsl, sizeof(kDepthExtractCsHlsl) - 1,
            "FgDepthExtract.hlsl", nullptr, nullptr, "main", "cs_5_0",
            d3dCompileOptFlags(), 0, &csBlob, &errBlob))) {
        return false;
    }
    return SUCCEEDED(dev11->CreateComputeShader(
        csBlob->GetBufferPointer(), csBlob->GetBufferSize(), nullptr, &depthExtractCs_));
}

bool FgRuntime::ensureSharedHudlessSlot(uint32_t slot,
                                          uint32_t outW,
                                          uint32_t outH,
                                          DXGI_FORMAT cleanFmt) {
    if (slot >= kSharedSlotCount || !presenter_.isInitialized() || !outW || !outH) return false;
    auto& bridge = presenter_.bridge();
    const DXGI_FORMAT cleanOutFmt = canonicalNonSrgbFormat(cleanFmt);

    bool anySizeMismatch = false;
    for (const auto& s : sharedHudless_) {
        if (s.isValid() && (s.width != outW || s.height != outH || s.format != cleanOutFmt)) {
            anySizeMismatch = true;
            break;
        }
    }
    if (anySizeMismatch) {
        if (!gpuIdleDrainedThisFrame_) {
            presenter_.waitAllGpuIdle();
            gpuIdleDrainedThisFrame_ = true;
        }
        for (auto& s : sharedHudless_) {
            s.reset();
        }
    }
    if (sharedHudless_[slot].isValid()) return true;

    if (!bridge.createSharedTexture(
            outW, outH, cleanOutFmt,
            D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET,
            sharedHudless_[slot])) {
        return false;
    }
    char n11[64]{};
    char n12[64]{};
    std::snprintf(n11, sizeof(n11), "EDPE_FgSharedHudless_%u_D3D11", slot);
    std::snprintf(n12, sizeof(n12), "EDPE_FgSharedHudless_%u_D3D12", slot);
    SetD3D11DebugName(sharedHudless_[slot].d3d11.Get(), n11);
    SetD3D12DebugName(sharedHudless_[slot].d3d12.Get(), n12);
    return true;
}

bool FgRuntime::ensureSharedDepthSlot(ID3D11Device* dev11,
                                        uint32_t slot,
                                        uint32_t renderW,
                                        uint32_t renderH) {
    if (!dev11 || slot >= kSharedSlotCount || !presenter_.isInitialized() || !renderW || !renderH) {
        return false;
    }
    bool anySizeMismatch = false;
    for (const auto& s : sharedDepth_) {
        if (s.isValid() && (s.width != renderW || s.height != renderH)) {
            anySizeMismatch = true;
            break;
        }
    }
    if (anySizeMismatch) {
        if (!gpuIdleDrainedThisFrame_) {
            presenter_.waitAllGpuIdle();
            gpuIdleDrainedThisFrame_ = true;
        }
        for (uint32_t i = 0; i < kSharedSlotCount; ++i) {
            sharedDepthUav_[i].Reset();
            sharedDepthSrv_[i].Reset();
            sharedDepth_[i].reset();
        }
    }
    if (sharedDepth_[slot].isValid() && sharedDepthUav_[slot] && sharedDepthSrv_[slot]) {
        return true;
    }
    sharedDepthUav_[slot].Reset();
    sharedDepthSrv_[slot].Reset();
    sharedDepth_[slot].reset();

    if (!presenter_.bridge().createSharedTexture(
            renderW, renderH, DXGI_FORMAT_R32_FLOAT,
            D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS,
            sharedDepth_[slot])) {
        return false;
    }
    D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
    uavDesc.Format = DXGI_FORMAT_R32_FLOAT;
    uavDesc.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
    if (FAILED(dev11->CreateUnorderedAccessView(sharedDepth_[slot].d3d11.Get(), &uavDesc, &sharedDepthUav_[slot])) ||
        FAILED(dev11->CreateShaderResourceView(sharedDepth_[slot].d3d11.Get(), nullptr, &sharedDepthSrv_[slot]))) {
        sharedDepthUav_[slot].Reset();
        sharedDepthSrv_[slot].Reset();
        sharedDepth_[slot].reset();
        return false;
    }
    char n11[64]{};
    char n12[64]{};
    std::snprintf(n11, sizeof(n11), "EDPE_FgSharedDepth_%u_D3D11", slot);
    std::snprintf(n12, sizeof(n12), "EDPE_FgSharedDepth_%u_D3D12", slot);
    SetD3D11DebugName(sharedDepth_[slot].d3d11.Get(), n11);
    SetD3D12DebugName(sharedDepth_[slot].d3d12.Get(), n12);
    return true;
}

bool FgRuntime::ensureSharedMvecSlot(ID3D11Device* dev11,
                                       uint32_t slot,
                                       uint32_t renderW,
                                       uint32_t renderH) {
    if (!dev11 || slot >= kSharedSlotCount || !presenter_.isInitialized() || !renderW || !renderH) {
        return false;
    }
    bool anySizeMismatch = false;
    for (const auto& s : sharedMvec_) {
        if (s.isValid() && (s.width != renderW || s.height != renderH)) {
            anySizeMismatch = true;
            break;
        }
    }
    if (anySizeMismatch) {
        if (!gpuIdleDrainedThisFrame_) {
            presenter_.waitAllGpuIdle();
            gpuIdleDrainedThisFrame_ = true;
        }
        for (uint32_t i = 0; i < kSharedSlotCount; ++i) {
            sharedMvecUav_[i].Reset();
            sharedMvecSrv_[i].Reset();
            sharedMvec_[i].reset();
        }
    }
    if (sharedMvec_[slot].isValid() && sharedMvecSrv_[slot]) {
        return true;
    }
    sharedMvecUav_[slot].Reset();
    sharedMvecSrv_[slot].Reset();
    sharedMvec_[slot].reset();

    auto& bridge = presenter_.bridge();
    const bool motionHasUav = bridge.createSharedTexture(
        renderW, renderH, DXGI_FORMAT_R16G16_FLOAT,
        D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS,
        sharedMvec_[slot]);
    if (!motionHasUav &&
        !bridge.createSharedTexture(
            renderW, renderH, DXGI_FORMAT_R16G16_FLOAT,
            D3D11_BIND_SHADER_RESOURCE,
            sharedMvec_[slot])) {
        return false;
    }
    if (motionHasUav) {
        dev11->CreateUnorderedAccessView(sharedMvec_[slot].d3d11.Get(), nullptr, &sharedMvecUav_[slot]);
    }
    if (FAILED(dev11->CreateShaderResourceView(sharedMvec_[slot].d3d11.Get(), nullptr, &sharedMvecSrv_[slot]))) {
        sharedMvecUav_[slot].Reset();
        sharedMvecSrv_[slot].Reset();
        sharedMvec_[slot].reset();
        return false;
    }
    char n11[64]{};
    char n12[64]{};
    std::snprintf(n11, sizeof(n11), "EDPE_FgSharedMvec_%u_D3D11", slot);
    std::snprintf(n12, sizeof(n12), "EDPE_FgSharedMvec_%u_D3D12", slot);
    SetD3D11DebugName(sharedMvec_[slot].d3d11.Get(), n11);
    SetD3D12DebugName(sharedMvec_[slot].d3d12.Get(), n12);
    return true;
}

bool FgRuntime::ensureSharedUiSlot(ID3D11Device* dev11,
                                     ID3D11DeviceContext* ctx11,
                                     uint32_t slot,
                                     uint32_t outW,
                                     uint32_t outH) {
    if (!dev11 || !ctx11 || slot >= kSharedSlotCount || !outW || !outH || !presenter_.isInitialized()) {
        return false;
    }
    if (!uiPackPassInitialized_) {
        uiPackPassInitialized_ = uiPackPass_.initialize(dev11, ctx11);
        if (!uiPackPassInitialized_) return false;
    }
    bool anySizeMismatch = false;
    for (const auto& s : sharedUi_) {
        if (s.isValid() && (s.width != outW || s.height != outH)) {
            anySizeMismatch = true;
            break;
        }
    }
    if (anySizeMismatch) {
        if (!gpuIdleDrainedThisFrame_) {
            presenter_.waitAllGpuIdle();
            gpuIdleDrainedThisFrame_ = true;
        }
        for (uint32_t i = 0; i < kSharedSlotCount; ++i) {
            sharedUiUav_[i].Reset();
            sharedUi_[i].reset();
        }
    }
    if (!sharedUi_[slot].isValid()) {
        sharedUiUav_[slot].Reset();
        sharedUi_[slot].reset();
        if (!presenter_.bridge().createSharedTexture(
                outW, outH, DXGI_FORMAT_R8G8B8A8_UNORM,
                D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS,
                sharedUi_[slot])) {
            return false;
        }
        D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
        uavDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        uavDesc.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
        if (FAILED(dev11->CreateUnorderedAccessView(sharedUi_[slot].d3d11.Get(), &uavDesc, &sharedUiUav_[slot]))) {
            sharedUi_[slot].reset();
            return false;
        }
        char n11[64]{};
        char n12[64]{};
        std::snprintf(n11, sizeof(n11), "EDPE_FgSharedUi_%u_D3D11", slot);
        std::snprintf(n12, sizeof(n12), "EDPE_FgSharedUi_%u_D3D12", slot);
        SetD3D11DebugName(sharedUi_[slot].d3d11.Get(), n11);
        SetD3D12DebugName(sharedUi_[slot].d3d12.Get(), n12);
    }
    return sharedUi_[slot].isValid() && sharedUiUav_[slot] != nullptr;
}

bool FgRuntime::extractDepthToShared(ID3D11DeviceContext* ctx,
                                     ID3D11ShaderResourceView* depthSrv,
                                     uint32_t renderW,
                                     uint32_t renderH,
                                     uint32_t slot) {
    if (!ctx || !depthSrv || !depthExtractCs_ || slot >= kSharedSlotCount || !sharedDepthUav_[slot]) {
        return false;
    }
    Microsoft::WRL::ComPtr<ID3D11ComputeShader> prevCs;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> prevSrv;
    Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> prevUav;
    ctx->CSGetShader(&prevCs, nullptr, nullptr);
    ctx->CSGetShaderResources(0, 1, &prevSrv);
    ctx->CSGetUnorderedAccessViews(0, 1, &prevUav);

    ctx->CSSetShader(depthExtractCs_.Get(), nullptr, 0);
    ID3D11ShaderResourceView* srvs[1] = {depthSrv};
    ID3D11UnorderedAccessView* uavs[1] = {sharedDepthUav_[slot].Get()};
    const UINT initial = 0;
    ctx->CSSetShaderResources(0, 1, srvs);
    ctx->CSSetUnorderedAccessViews(0, 1, uavs, &initial);
    ctx->Dispatch((renderW + 7u) / 8u, (renderH + 7u) / 8u, 1u);

    ID3D11ShaderResourceView* nullSrvs[1] = {nullptr};
    ID3D11UnorderedAccessView* nullUavs[1] = {nullptr};
    ctx->CSSetUnorderedAccessViews(0, 1, nullUavs, &initial);
    ctx->CSSetShaderResources(0, 1, nullSrvs);

    const UINT restoreInitial = static_cast<UINT>(-1);
    ID3D11ShaderResourceView* restoreSrv = prevSrv.Get();
    ID3D11UnorderedAccessView* restoreUav = prevUav.Get();
    ctx->CSSetShader(prevCs.Get(), nullptr, 0);
    ctx->CSSetShaderResources(0, 1, &restoreSrv);
    ctx->CSSetUnorderedAccessViews(0, 1, &restoreUav, &restoreInitial);
    return true;
}

void FgRuntime::releaseBridgeResources() {
    for (auto& u : sharedUiUav_) u.Reset();
    for (auto& u : sharedDepthUav_) u.Reset();
    for (auto& s : sharedDepthSrv_) s.Reset();
    for (auto& u : sharedMvecUav_) u.Reset();
    for (auto& s : sharedMvecSrv_) s.Reset();
    for (auto& s : sharedHudless_) s.reset();
    for (auto& s : sharedUi_) s.reset();
    for (auto& s : sharedDepth_) s.reset();
    for (auto& s : sharedMvec_) s.reset();
    depthExtractCs_.Reset();
    uiPackPass_.shutdown();
    uiPackPassInitialized_ = false;
}

void FgRuntime::shutdownLocked(bool keepBridge, const wchar_t* reason) {
    if (presenter_.isInitialized() && reason && reason[0]) {
        wchar_t msg[256]{};
        std::swprintf(msg, 256,
                      L"EDPE FG: tearing down proxy presenter (keepBridge=%d, reason=%ls)",
                      keepBridge ? 1 : 0, reason);
        EdpeLog(msg);
    }
    evalFailureGate_.reset();
    nvidiaFgActive_.store(false, std::memory_order_relaxed);
    reflexLimiterActive_.store(false, std::memory_order_relaxed);
    presenter_.setPrePresentCallback(nullptr, nullptr);
    if (slInputHandlerRegistered_) {
        LatencyManager::instance().clearExternalInputSampleHandler(false);
        slInputHandlerRegistered_ = false;
    }
    if (auto* b = manager_.getBackend(FrameGenerationBackend::AmdFsrFg)) {
        static_cast<AmdFsrFgBackend*>(b)->setAntiLag2Backend(nullptr, false);
    }
    if (amdAntiLag2Dx12_) {
        amdAntiLag2Dx12_->configure(LatencyMode::Off, 0.0f, false);
    }
    intelXeLLActiveAtomic_.store(false, std::memory_order_release);
    intelXeLLNextFrameId_.store(0, std::memory_order_release);
    intelXeLLSimStartFrame_ = 0;
    intelXeLLRenderSubmitStartedFrame_ = 0;
    if (intelXeLL_) {
        intelXeLL_->configure(LatencyMode::Off, 0.0f, false);
    }
    if (presenter_.isInitialized()) {
        presenter_.setSuppressPlainSwapChainRestore(true);
        presenter_.waitAllGpuIdle();
    }
    manager_.shutdown();
    if (amdAntiLag2Dx12_ && !keepBridge) {
        // Destroy Anti-Lag 2 DX12 context AFTER manager_.shutdown() tears down FSR's
        // FrameInterpolationSwapChain (preventing UAF on Context*), and BEFORE
        // presenter_.shutdown(false) destroys the ID3D12Device.
        amdAntiLag2Dx12_->shutdown();
        amdAntiLag2Dx12_.reset();
        amdAntiLag2Dx12InitAttempted_ = false;
        amdAntiLag2Dx12Device_ = nullptr;
    }
    if (intelXeLL_ && !keepBridge) {
        intelXeLL_->shutdown();
        intelXeLL_.reset();
        intelXeLLInitAttempted_ = false;
        intelXeLLDevice_ = nullptr;
    }
    releaseBridgeResources();
    presenter_.shutdown(keepBridge);
    // FG-01: Keep and hide the WS_CHILD overlay HWND across FG Off/On toggles (keepBridge=true)
    // to avoid the ~175 ms DWM composition stall caused by DestroyWindow + CreateWindowExW.
    // Destroy it unconditionally on full shutdown or when the window is no longer valid.
    if (keepBridge && overlayHwnd_ && IsWindow(overlayHwnd_)) {
        hideOverlayWindow();
    } else {
        destroyOverlayWindow();
    }
    trackedSwapChain_ = nullptr;
    gameHwnd_ = nullptr;
    cachedDev11_.Reset();
    cachedCtx11_.Reset();
    cachedCtx4_.Reset();
    cachedScHwnd_ = nullptr;
    monotonicFrameIndex_ = 0;
    waitedSlotForFrame_ = UINT32_MAX;
    lastAppliedColorSpace_ = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
    lastValidRenderW_ = 0;
    lastValidRenderH_ = 0;
    missedSnapLogCount_ = 0;
    hasLoggedFgInputs_ = false;
    lastLoggedFgInputs_ = {};

    telemetry_.active = false;
    telemetry_.inGameVsyncActive = false;
    telemetry_.activeBackend = FrameGenerationBackend::Off;
    telemetry_.generatedFramesThisCycle = 0;
    telemetry_.presentedFramesThisCycle = 1;
    telemetry_.renderedFps = 0.0f;
    telemetry_.presentedFps = 0.0f;
    telemetry_.fgGpuTimeMs = 0.0f;
    telemetry_.amdAntiLag2Dx12Available = (amdAntiLag2Dx12_ != nullptr && amdAntiLag2Dx12_->isAvailable());
    telemetry_.amdAntiLag2Dx12Active = false;
    telemetry_.intelXeLLAvailable = (intelXeLL_ != nullptr && intelXeLL_->isAvailable());
    telemetry_.intelXeLLActive = false;
}

void FgRuntime::shutdown() {
    if (processExiting_.load(std::memory_order_acquire)) {
        return;
    }
    joinProbeThread();
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    shutdownLocked(false, L"shutdown");
}

void FgRuntime::onProcessExit() {
    processExiting_.store(true, std::memory_order_release);
    LatencyManager::instance().clearExternalInputSampleHandler(true);
    if (auto* b = manager_.getBackend(FrameGenerationBackend::NvidiaDlssG)) {
        static_cast<NvidiaStreamlineFgBackend*>(b)->abandonForProcessExit();
    }
    if (auto* b = manager_.getBackend(FrameGenerationBackend::AmdFsrFg)) {
        static_cast<AmdFsrFgBackend*>(b)->abandonAntiLag2ForProcessExit();
    }
    std::unique_lock<std::recursive_mutex> lock(mutex_, std::try_to_lock);
    if (amdAntiLag2Dx12_) {
        amdAntiLag2Dx12_->abandonForProcessExit();
    }
    intelXeLLActiveAtomic_.store(false, std::memory_order_release);
    intelXeLLNextFrameId_.store(0, std::memory_order_release);
    if (intelXeLL_) {
        intelXeLL_->abandonForProcessExit();
    }
    NvidiaDlssNrBackend::instance().abandonForProcessExit();
}

void FgRuntime::restartForUpscalerChange() {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!presenter_.isInitialized()) return;
    EdpeLog(L"EDPE FG: frame generation off for the upscaler change; it starts again on the next frame");
    shutdownLocked(true, L"upscaler change");
}

// When the frame generation D3D12 device is removed (GPU hang or reset), turn frame generation off and keep it off
// until it is selected again. Without this, every frame reopened shared textures on the dead device and the game
// eventually stopped responding.
bool FgRuntime::handleDeviceLostLocked() {
    if (!presenter_.isInitialized()) return false;
    ID3D12Device* device = presenter_.bridge().d3d12Device();
    const HRESULT reason = device ? device->GetDeviceRemovedReason() : S_OK;
    if (SUCCEEDED(reason)) return false;
    wchar_t message[256];
    swprintf_s(message,
        L"EDPE FG: frame generation D3D12 device lost (reason 0x%08X); frame generation is off until it is selected again",
        static_cast<unsigned>(reason));
    EdpeLog(message);
    // Latch the failure after the teardown, so nothing that the teardown resets can clear it.
    shutdownLocked(false, L"D3D12 device lost");
    failedBackend_ = configuredBackend_;
    updateMotionNeededLocked();
    telemetry_.initFailed = true;
    copyWideTrunc(telemetry_.statusMessage,
                  L"Off: the frame generation GPU device was lost. Select frame generation again to retry.");
    return true;
}

// A provider call that threw without a device loss leaves the backend refusing every frame. Turn frame generation off
// the same way as for a lost device, so the wrapped swap chain goes away and the UI says why.
bool FgRuntime::handleBackendFaultLocked() {
    const IFrameGenerationBackend* backend = manager_.activeBackend();
    if (!backend || !backend->isFaulted()) return false;
    EdpeLog(L"EDPE FG: the frame generation provider failed; frame generation is off until it is selected again");
    shutdownLocked(false, L"backend fault");
    failedBackend_ = configuredBackend_;
    updateMotionNeededLocked();
    telemetry_.initFailed = true;
    copyWideTrunc(telemetry_.statusMessage,
                  L"Off: the frame generation provider failed. Select frame generation again to retry.");
    return true;
}

void FgRuntime::onResize(IDXGISwapChain* gameSwapChain) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!trackedSwapChain_ || trackedSwapChain_ == gameSwapChain) {
        // Turn off & release FG + proxy swapchain before DXGI ResizeBuffers per SL/FSR docs.
        // Keep the D3D12 bridge device alive so Streamline never sees a second slSetD3DDevice().
        shutdownLocked(true, L"swapchain resize");
    }
}

void FgRuntime::onSwapChainRelease(IUnknown* object) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (trackedSwapChain_ && static_cast<IUnknown*>(trackedSwapChain_) == object) {
        shutdownLocked(false, L"swapchain released");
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
                          bool overlayMenuVisible,
                          HRESULT* outProxyPresentHr,
                          bool standDownLatency) {
    if (outPresentedViaProxy) *outPresentedViaProxy = false;
    if (outProxyPresentHr) *outProxyPresentHr = S_OK;
    if (!gameSwapChain || (flags & DXGI_PRESENT_TEST)) return;
    if (fastOffReady_.load(std::memory_order_acquire)) {
        return;
    }

    std::lock_guard<std::recursive_mutex> lock(mutex_);
    struct ResetFrameGuards {
        uint32_t& slot;
        bool& gpuIdleDrained;
        ResetFrameGuards(uint32_t& s, bool& g) : slot(s), gpuIdleDrained(g) { gpuIdleDrained = false; }
        ~ResetFrameGuards() {
            slot = UINT32_MAX;
            gpuIdleDrained = false;
        }
    } resetFrameGuards{waitedSlotForFrame_, gpuIdleDrainedThisFrame_};

    telemetry_.configuredBackend = configuredBackend_;
    telemetry_.renderDocBlocked = D3D12ProxyPresenter::isCrossApiPresentBlockedByRenderDoc();
    telemetry_.exclusiveFullscreenBlocked = false;

    if (configuredBackend_ == FrameGenerationBackend::Off || telemetry_.renderDocBlocked) {
        if (presenter_.isInitialized()) {
            shutdownLocked(true, telemetry_.renderDocBlocked ? L"RenderDoc active" : L"FG turned off");
        }
        if (telemetry_.renderDocBlocked && configuredBackend_ != FrameGenerationBackend::Off) {
            wcscpy_s(telemetry_.statusMessage, L"Disabled (Windows renderdoc.dll in-process)");
            fastOffReady_.store(false, std::memory_order_release);
        } else {
            wcscpy_s(telemetry_.statusMessage, L"Off");
            if (configuredBackend_ == FrameGenerationBackend::Off && !presenter_.isInitialized()) {
                fastOffReady_.store(true, std::memory_order_release);
            }
        }
        return;
    }

    if (configuredBackend_ == failedBackend_) {
        return;
    }

    if (configuredBackend_ == FrameGenerationBackend::NvidiaDlssG &&
        probeInProgress_.load(std::memory_order_acquire)) {
        copyWideTrunc(telemetry_.statusMessage, L"Probing NVIDIA DLSS-G capabilities...");
        return;
    }

    BOOL isFullscreen = FALSE;
    if (SUCCEEDED(gameSwapChain->GetFullscreenState(&isFullscreen, nullptr)) && isFullscreen) {
        if (presenter_.isInitialized()) {
            shutdownLocked(true, L"exclusive fullscreen");
        }
        telemetry_.exclusiveFullscreenBlocked = true;
        copyWideTrunc(telemetry_.statusMessage,
                      L"Paused: requires Borderless / Windowed (Exclusive Fullscreen active)");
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

    if (IsIconic(scHwnd)) {
        if (amdAntiLag2Dx12_) {
            amdAntiLag2Dx12_->configure(LatencyMode::Off, 0.0f, false);
            if (auto* b = manager_.getBackend(FrameGenerationBackend::AmdFsrFg)) {
                static_cast<AmdFsrFgBackend*>(b)->setAntiLag2Backend(amdAntiLag2Dx12_.get(), false);
            }
            telemetry_.amdAntiLag2Dx12Active = false;
        }
        intelXeLLActiveAtomic_.store(false, std::memory_order_release);
        intelXeLLNextFrameId_.store(0, std::memory_order_release);
        intelXeLLSimStartFrame_ = 0;
        intelXeLLRenderSubmitStartedFrame_ = 0;
        if (intelXeLL_) {
            intelXeLL_->configure(LatencyMode::Off, 0.0f, false);
            telemetry_.intelXeLLActive = false;
        }
        if (presenter_.isInitialized()) {
            if (outPresentedViaProxy) *outPresentedViaProxy = true;
            if (outProxyPresentHr) *outProxyPresentHr = DXGI_STATUS_OCCLUDED;
            telemetry_.pausedForMenu = true;
        }
        return;
    }

    Microsoft::WRL::ComPtr<ID3D11Texture2D> gameBackbuffer;
    if (FAILED(gameSwapChain->GetBuffer(0, IID_PPV_ARGS(&gameBackbuffer))) || !gameBackbuffer) {
        return;
    }
    D3D11_TEXTURE2D_DESC bbDesc{};
    gameBackbuffer->GetDesc(&bbDesc);
    const DXGI_FORMAT cleanFormat = canonicalNonSrgbFormat(bbDesc.Format);

    if (handleDeviceLostLocked()) {
        return;
    }

    if (presenter_.isInitialized() &&
        (trackedSwapChain_ != gameSwapChain ||
         gameHwnd_ != scHwnd ||
         presenter_.width() != bbDesc.Width ||
         presenter_.height() != bbDesc.Height ||
         presenter_.format() != cleanFormat)) {
        shutdownLocked(true, L"swapchain or backbuffer changed");
    }

    if (!presenter_.isInitialized()) {
        if (!ensureOverlayWindow(scHwnd, bbDesc.Width, bbDesc.Height)) {
            failedBackend_ = configuredBackend_;
            updateMotionNeededLocked();
            telemetry_.initFailed = true;
            copyWideTrunc(telemetry_.statusMessage, L"Failed to create child overlay HWND");
            return;
        }
        if (!presenter_.initialize(dev11.Get(), overlayHwnd_, bbDesc.Width, bbDesc.Height,
                                   cleanFormat, 3, 0, /*createSwapChain=*/false)) {
            destroyOverlayWindow();
            failedBackend_ = configuredBackend_;
            updateMotionNeededLocked();
            telemetry_.initFailed = true;
            copyWideTrunc(telemetry_.statusMessage, L"D3D12ProxyPresenter init failed");
            return;
        }
        trackedSwapChain_ = gameSwapChain;
        lastAppliedColorSpace_ = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
    }

    cachedDev11_ = dev11;
    cachedCtx11_ = ctx11;
    cachedCtx4_ = ctx4;
    cachedScHwnd_ = scHwnd;

    if (manager_.selectedBackend() != configuredBackend_) {
        if (auto* b = manager_.getBackend(FrameGenerationBackend::NvidiaDlssG)) {
            auto* sl = static_cast<NvidiaStreamlineFgBackend*>(b);
            sl->setLowLatencyBoost(reflexBoost_);
            const float overrideTarget = dynamicTargetFpsOverride_.load(std::memory_order_relaxed);
            const float effectiveDynTarget = (dynamicTargetFps_ > 0.0f && overrideTarget > 0.0f)
                ? (std::min)(dynamicTargetFps_, overrideTarget)
                : ((dynamicTargetFps_ > 0.0f) ? dynamicTargetFps_ : overrideTarget);
            sl->setDynamicMfgMode(dynamicMfg_, effectiveDynTarget);
            sl->setFrameLimitFps(frameLimitFps_.load(std::memory_order_relaxed));
            sl->setDlssgPreset(dlssgPreset_);
            b->setDebugView(fgDebugView_);
        }
        if (auto* b = manager_.getBackend(FrameGenerationBackend::AmdFsrFg)) {
            b->setDebugView(fgDebugView_);
        }
        if (!manager_.selectBackend(configuredBackend_, &presenter_)) {
            const wchar_t* reason = backendUnavailableReasonLocked(configuredBackend_);
            if (configuredBackend_ == FrameGenerationBackend::AmdFsrFg) {
                amdDllAvailable_ = false;
                if (reason && reason[0]) copyWideTrunc(amdUnavailableReason_, reason);
            } else if (configuredBackend_ == FrameGenerationBackend::NvidiaDlssG) {
                dlssgCapAvailable_ = false;
                if (reason && reason[0]) copyWideTrunc(dlssgUnavailableReason_, reason);
            }
            failedBackend_ = configuredBackend_;
            updateMotionNeededLocked();
            telemetry_.initFailed = true;
            copyWideTrunc(telemetry_.statusMessage,
                          (reason && reason[0]) ? reason : L"FG backend init failed");
            shutdownLocked(true, L"backend init failed");
            return;
        }
    }

    syncOverlayWindowSize(bbDesc.Width, bbDesc.Height);

    FgSceneSnapshot snap{};
    const bool hasSnap = ContextCensusGetFgSnapshot(&snap) && snap.valid;

    const bool fgRenderSizeChanged =
        hasSnap && snap.renderWidth > 0 && snap.renderHeight > 0 &&
        lastValidRenderW_ > 0 && lastValidRenderH_ > 0 &&
        (snap.renderWidth != lastValidRenderW_ || snap.renderHeight != lastValidRenderH_);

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
    in.reset = !hasSnap || snap.reset || fgRenderSizeChanged || (monotonicFrameIndex_ == 1);
    in.isHdr = hasSnap ? snap.colorIsHdr : false;
    in.isPauseOrMenu = !canGenerateThisFrame;

    const DXGI_COLOR_SPACE_TYPE desiredCs = desiredSwapChainColorSpace(cleanFormat, in.isHdr);
    if (desiredCs != lastAppliedColorSpace_) {
        if (presenter_.setColorSpace(desiredCs)) {
            lastAppliedColorSpace_ = desiredCs;
        }
    }

    const uint32_t slot = presenter_.nextSharedSlot();
    BridgeFrameOutputs upscalerOut{};
    const bool hasUpscalerBridge =
        canGenerateThisFrame && UpscalerManager::instance().getLatestBridgeFrameOutputs(&upscalerOut);
    const bool wineRuntime = edpe::isRunningUnderWine();
    const bool sameD3D12Device =
        !wineRuntime &&
        hasUpscalerBridge &&
        upscalerOut.d3d12Device != nullptr &&
        upscalerOut.d3d12Device == presenter_.bridge().d3d12Device();
    if (wineRuntime && hasUpscalerBridge && upscalerOut.d3d12Device != nullptr &&
        upscalerOut.d3d12Device == presenter_.bridge().d3d12Device()) {
        static bool s_loggedWineBypass = false;
        if (!s_loggedWineBypass) {
            s_loggedWineBypass = true;
            EdpeLog(L"EDPE FgRuntime: Wine/Proton detected; bypassing zero-copy D3D12 handoff to isolate DXVK/vkd3d-proton queues");
        }
    }
    bool borrowedUpscalerSlot = false;
    bool slotAlreadyWaited = (waitedSlotForFrame_ == slot);

    if (canGenerateThisFrame) {
        // Ensure D3D12 (PrepareV2 + FG Present) from the previous use of this ring slot
        // has finished reading shared bridge textures before D3D11 overwrites them.
        if (!slotAlreadyWaited) {
            presenter_.waitForSharedSlotOnD3D11(ctx4.Get(), slot);
            slotAlreadyWaited = true;
        }

        if (sharedMvec_[slot].isValid() && snap.motionVectorsTex == sharedMvec_[slot].d3d11.Get() &&
            sharedMvec_[slot].width == renderW && sharedMvec_[slot].height == renderH) {
            in.motionVectors = sharedMvec_[slot].d3d12.Get();
        } else {
            D3D11_TEXTURE2D_DESC mvDesc{};
            snap.motionVectorsTex->GetDesc(&mvDesc);
            if (mvDesc.Width == renderW && mvDesc.Height == renderH &&
                mvDesc.Format == DXGI_FORMAT_R16G16_FLOAT) {
                if (sameD3D12Device && snap.motionVectorsTex == upscalerOut.motionD3D11 &&
                    upscalerOut.motionD3D12) {
                    in.motionVectors = upscalerOut.motionD3D12;
                    borrowedUpscalerSlot = true;
                } else if (ensureSharedMvecSlot(dev11.Get(), slot, renderW, renderH)) {
                    ctx11->CopyResource(sharedMvec_[slot].d3d11.Get(), snap.motionVectorsTex);
                    in.motionVectors = sharedMvec_[slot].d3d12.Get();
                }
            }
        }
        bool depthCopied = false;
        if (snap.depthTex && sharedDepth_[slot].isValid() &&
            snap.depthTex == sharedDepth_[slot].d3d11.Get() &&
            sharedDepth_[slot].width == renderW && sharedDepth_[slot].height == renderH) {
            in.depth = sharedDepth_[slot].d3d12.Get();
            depthCopied = true;
        } else if (snap.depthTex) {
            D3D11_TEXTURE2D_DESC dDesc{};
            snap.depthTex->GetDesc(&dDesc);
            if (dDesc.Width == renderW && dDesc.Height == renderH &&
                dDesc.MipLevels == 1 && dDesc.ArraySize == 1 &&
                dDesc.SampleDesc.Count == 1) {
                if (sameD3D12Device && snap.depthTex == upscalerOut.depthD3D11 &&
                    upscalerOut.depthD3D12 && dDesc.Format == DXGI_FORMAT_R32_FLOAT) {
                    in.depth = upscalerOut.depthD3D12;
                    depthCopied = true;
                    borrowedUpscalerSlot = true;
                } else if ((dDesc.Format == DXGI_FORMAT_R32_FLOAT ||
                            dDesc.Format == DXGI_FORMAT_R32_TYPELESS ||
                            dDesc.Format == DXGI_FORMAT_D32_FLOAT) &&
                           ensureSharedDepthSlot(dev11.Get(), slot, renderW, renderH)) {
                    ctx11->CopyResource(sharedDepth_[slot].d3d11.Get(), snap.depthTex);
                    in.depth = sharedDepth_[slot].d3d12.Get();
                    depthCopied = true;
                }
            }
        }
        if (!depthCopied &&
            ensureSharedDepthSlot(dev11.Get(), slot, renderW, renderH) &&
            ensureDepthExtractCs(dev11.Get()) &&
            extractDepthToShared(ctx11.Get(), snap.depthSrv, renderW, renderH, slot)) {
            in.depth = sharedDepth_[slot].d3d12.Get();
        }
        DXGI_FORMAT hudlessRawFmt = DXGI_FORMAT_UNKNOWN;
        if (snap.hudlessColorTex) {
            D3D11_TEXTURE2D_DESC hlDesc{};
            snap.hudlessColorTex->GetDesc(&hlDesc);
            hudlessRawFmt = hlDesc.Format;
            if (hlDesc.Width == bbDesc.Width && hlDesc.Height == bbDesc.Height &&
                areCopyCompatible(hlDesc.Format, cleanFormat)) {
                if (sameD3D12Device && snap.hudlessColorTex == upscalerOut.outputD3D11 &&
                    upscalerOut.outputD3D12 && hlDesc.Format == cleanFormat) {
                    in.hudlessColor = upscalerOut.outputD3D12;
                    borrowedUpscalerSlot = true;
                } else if (ensureSharedHudlessSlot(slot, bbDesc.Width, bbDesc.Height, cleanFormat)) {
                    ctx11->CopyResource(sharedHudless_[slot].d3d11.Get(), snap.hudlessColorTex);
                    in.hudlessColor = sharedHudless_[slot].d3d12.Get();
                }
            }
        }
        if (borrowedUpscalerSlot) {
            static bool s_loggedD3D12Handoff = false;
            if (!s_loggedD3D12Handoff) {
                s_loggedD3D12Handoff = true;
                EdpeLog(L"EDPE FgRuntime: zero-copy D3D12 handoff active on shared ID3D12Device");
            }
        }
        // When hudlessColor is available, let both AMD FSR FG and NVIDIA DLSS-G derive
        // UI protection from (backbuffer vs hudlessColor). Pass 54 2D UI (on-foot HUD,
        // chat, notifications, ImGui) and the on-foot visor delta are drawn onto the
        // backbuffer outside UiLayer, so tagging a UiLayer-only or all-zero
        // kBufferTypeUIColorAndAlpha with UI recomposition causes DLSS-G to treat
        // Pass 54 on-foot HUD pixels as non-UI and ghost/warp them.
        if (!in.hudlessColor && (snap.uiHdrSrv || snap.uiLdrSrv || snap.uiMultSrv)) {
            if (ensureSharedUiSlot(dev11.Get(), ctx11.Get(), slot, bbDesc.Width, bbDesc.Height) &&
                uiPackPass_.pack(snap.uiHdrSrv,
                                 snap.uiLdrSrv,
                                 snap.uiMultSrv,
                                 snap.uiMultSrv != nullptr,
                                 bbDesc.Width,
                                 bbDesc.Height,
                                 sharedUi_[slot].d3d11.Get(),
                                 sharedUiUav_[slot].Get())) {
                in.packedUiColorAndAlpha = sharedUi_[slot].d3d12.Get();
            }
        }
        in.finalBackbuffer = presenter_.currentBackBuffer();
        in.jitterX = snap.jitterX;
        in.jitterY = snap.jitterY;
        in.motionScaleX = snap.motionScaleX;
        in.motionScaleY = snap.motionScaleY;
        in.cameraNow = snap.cameraNow;
        in.cameraPrevious = snap.cameraPrevious;
        in.motionVectorsDilated = snap.motionVectorsDilated;
        in.isPauseOrMenu = !(in.depth != nullptr && in.motionVectors != nullptr);
        evalCtx.enabled = true;
        const auto selectedFgBackend = manager_.selectedBackend();
        if (selectedFgBackend == FrameGenerationBackend::NvidiaDlssG ||
            selectedFgBackend == FrameGenerationBackend::AmdFsrFg) {
            FgInputsDiagFields fields{};
            fields.backend = selectedFgBackend;
            fields.lowResMv = (renderW < bbDesc.Width) || (renderH < bbDesc.Height);
            fields.dilated = snap.motionVectorsDilated;
            fields.viewmodelNearScale = snap.viewmodelNearScale;
            fields.onFoot = snap.onFootActive;
            fields.weaponMatched = snap.weaponMatchedDraws;
            fields.hudlessFmt = static_cast<uint32_t>(hudlessRawFmt);
            fields.bbRawFmt = static_cast<uint32_t>(bbDesc.Format);
            fields.bbCleanFmt = static_cast<uint32_t>(cleanFormat);
            fields.renderW = renderW;
            fields.renderH = renderH;
            fields.outW = bbDesc.Width;
            fields.outH = bbDesc.Height;
            fields.isHdr = in.isHdr;
            if (shouldEmitFgInputsDiagLog(hasLoggedFgInputs_, lastLoggedFgInputs_, fields)) {
                hasLoggedFgInputs_ = true;
                lastLoggedFgInputs_ = fields;
                wchar_t fgDiagMsg[320]{};
                formatFgInputsDiagLog(fgDiagMsg, fields);
                EdpeLog(fgDiagMsg);
            }
        }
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

    if (borrowedUpscalerSlot && upscalerOut.doneFence && upscalerOut.doneFenceValue > 0) {
        if (ID3D12CommandQueue* pq = presenter_.bridge().commandQueue()) {
            pq->Wait(upscalerOut.doneFence, upscalerOut.doneFenceValue);
        }
    }

    const bool isNvidiaDlssG = (manager_.selectedBackend() == FrameGenerationBackend::NvidiaDlssG);
    if (isNvidiaDlssG) {
        if (!slInputHandlerRegistered_) {
            if (auto* b = manager_.getBackend(FrameGenerationBackend::NvidiaDlssG)) {
                auto* slBackend = static_cast<NvidiaStreamlineFgBackend*>(b);
                LatencyManager::instance().setExternalInputSampleHandler(
                    [](void* ctx) {
                        if (ctx) {
                            static_cast<NvidiaStreamlineFgBackend*>(ctx)->notifyInputSample();
                        }
                    },
                    slBackend);
                slInputHandlerRegistered_ = true;
            }
        }
    } else if (slInputHandlerRegistered_) {
        LatencyManager::instance().clearExternalInputSampleHandler(false);
        slInputHandlerRegistered_ = false;
    }

    const bool isAmdFsrFg = (manager_.selectedBackend() == FrameGenerationBackend::AmdFsrFg);
    bool wantAntiLag2Dx12 = false;
    const int configuredLatencyMode = Config::instance().latencyMode;
    if (isAmdFsrFg) {
        ID3D12Device* dev12 = presenter_.bridge().d3d12Device();
        if (dev12 && (!amdAntiLag2Dx12InitAttempted_ || amdAntiLag2Dx12Device_ != dev12)) {
            if (amdAntiLag2Dx12_) {
                if (auto* b = manager_.getBackend(FrameGenerationBackend::AmdFsrFg)) {
                    static_cast<AmdFsrFgBackend*>(b)->setAntiLag2Backend(nullptr, false);
                }
                amdAntiLag2Dx12_->shutdown();
                amdAntiLag2Dx12_.reset();
            }
            amdAntiLag2Dx12InitAttempted_ = true;
            amdAntiLag2Dx12Device_ = dev12;
            auto candidate = std::make_unique<AmdAntiLag2D3D12Backend>();
            if (candidate->initialize(dev11.Get(), dev12)) {
                amdAntiLag2Dx12_ = std::move(candidate);
            }
        }
        wantAntiLag2Dx12 = (configuredLatencyMode > 0) &&
                           !in.isPauseOrMenu &&
                           !standDownLatency &&
                           !LatencyManager::instance().isWatchdogTriggered() &&
                           amdAntiLag2Dx12_ != nullptr &&
                           amdAntiLag2Dx12_->isAvailable();
        if (wantAntiLag2Dx12) {
            // Stand down standalone DX11 backend BEFORE activating DX12 Anti-Lag 2.
            LatencyManager::instance().standDownStandaloneForFg();
            const LatencyMode alMode = (configuredLatencyMode == 2) ? LatencyMode::OnBoost : LatencyMode::On;
            amdAntiLag2Dx12_->configure(alMode, 0.0f, /*fgActive=*/true);
        } else if (amdAntiLag2Dx12_) {
            amdAntiLag2Dx12_->configure(LatencyMode::Off, 0.0f, /*fgActive=*/false);
        }
        if (auto* b = manager_.getBackend(FrameGenerationBackend::AmdFsrFg)) {
            static_cast<AmdFsrFgBackend*>(b)->setAntiLag2Backend(amdAntiLag2Dx12_.get(), wantAntiLag2Dx12);
        }
    } else if (amdAntiLag2Dx12_) {
        amdAntiLag2Dx12_->configure(LatencyMode::Off, 0.0f, /*fgActive=*/false);
        if (auto* b = manager_.getBackend(FrameGenerationBackend::AmdFsrFg)) {
            static_cast<AmdFsrFgBackend*>(b)->setAntiLag2Backend(nullptr, false);
        }
    }

    bool wantIntelXeLL = false;
    if (!isNvidiaDlssG && !wantAntiLag2Dx12) {
        ID3D12Device* dev12 = presenter_.bridge().d3d12Device();
        const bool al2Available = (amdAntiLag2Dx12_ != nullptr && amdAntiLag2Dx12_->isAvailable());
        if (dev12 && !al2Available && (!intelXeLLInitAttempted_ || intelXeLLDevice_ != dev12)) {
            if (intelXeLL_) {
                intelXeLL_->shutdown();
                intelXeLL_.reset();
            }
            intelXeLLInitAttempted_ = true;
            intelXeLLDevice_ = dev12;
            auto candidate = std::make_unique<IntelXeLLBackend>();
            if (candidate->initialize(dev11.Get(), dev12)) {
                intelXeLL_ = std::move(candidate);
            }
        }
        wantIntelXeLL = !al2Available &&
                        (configuredLatencyMode > 0) &&
                        !in.isPauseOrMenu &&
                        !standDownLatency &&
                        !LatencyManager::instance().isWatchdogTriggered() &&
                        intelXeLL_ != nullptr &&
                        intelXeLL_->isAvailable();
        if (wantIntelXeLL) {
            LatencyManager::instance().standDownStandaloneForFg();
            // XeLL SDK currently treats Boost as unsupported; use LatencyMode::On and maxFpsCap = 0
            // so FrameLimiter retains FPS-cap ownership under FG.
            intelXeLL_->configure(LatencyMode::On, 0.0f, /*fgActive=*/true);
            // Emit all required XeLL markers (xell.h): ensure SimStart/SimEnd/RenderSubmitStart
            // are present even on the first active frame or if onMainSceneRenderStart was skipped.
            if (intelXeLLSimStartFrame_ != monotonicFrameIndex_) {
                intelXeLL_->setMarker(LatencyMarker::SimulationStart, monotonicFrameIndex_);
                intelXeLLSimStartFrame_ = monotonicFrameIndex_;
            }
            if (intelXeLLRenderSubmitStartedFrame_ != monotonicFrameIndex_) {
                intelXeLL_->setMarker(LatencyMarker::SimulationEnd, monotonicFrameIndex_);
                intelXeLL_->setMarker(LatencyMarker::RenderSubmitStart, monotonicFrameIndex_);
                intelXeLLRenderSubmitStartedFrame_ = monotonicFrameIndex_;
            }
            intelXeLL_->setMarker(LatencyMarker::RenderSubmitEnd, monotonicFrameIndex_);
            intelXeLL_->setMarker(LatencyMarker::PresentStart, monotonicFrameIndex_);
        } else if (intelXeLL_) {
            intelXeLLActiveAtomic_.store(false, std::memory_order_release);
            intelXeLLNextFrameId_.store(0, std::memory_order_release);
            intelXeLLSimStartFrame_ = 0;
            intelXeLLRenderSubmitStartedFrame_ = 0;
            intelXeLL_->configure(LatencyMode::Off, 0.0f, /*fgActive=*/false);
        }
    } else if (intelXeLL_) {
        intelXeLLActiveAtomic_.store(false, std::memory_order_release);
        intelXeLLNextFrameId_.store(0, std::memory_order_release);
        intelXeLLSimStartFrame_ = 0;
        intelXeLLRenderSubmitStartedFrame_ = 0;
        intelXeLL_->configure(LatencyMode::Off, 0.0f, /*fgActive=*/false);
    }

    presenter_.setPrePresentCallback(&prePresentFgCallback, &evalCtx);
    HRESULT presentHr = E_FAIL;
    double copyMs = 0.0;
    double prepareMs = 0.0;
    const bool presentedOk = presenter_.presentFromD3D11Texture(
        ctx4.Get(), gameBackbuffer.Get(), syncInterval, flags, &presentHr, &copyMs, slotAlreadyWaited, &prepareMs);
    presenter_.setPrePresentCallback(nullptr, nullptr);

    if (isAmdFsrFg && amdAntiLag2Dx12_) {
        if (presentedOk && presentHr != DXGI_STATUS_OCCLUDED && wantAntiLag2Dx12 &&
            amdAntiLag2Dx12_->isAvailable()) {
            // Execute Anti-Lag 2 DX12 sleep immediately after FG present and BEFORE FrameLimiter.
            // AntiLag2-SDK#3: maxFPS is always 0 inside AmdAntiLag2D3D12Backend::sleep().
            amdAntiLag2Dx12_->sleep(monotonicFrameIndex_ + 1);
        } else {
            amdAntiLag2Dx12_->configure(LatencyMode::Off, 0.0f, /*fgActive=*/false);
        }
    }
    if (wantIntelXeLL && intelXeLL_) {
        if (presentedOk && presentHr != DXGI_STATUS_OCCLUDED) {
            const uint64_t nextFid = monotonicFrameIndex_ + 1ULL;
            intelXeLL_->setMarker(LatencyMarker::PresentEnd, monotonicFrameIndex_);
            intelXeLL_->sleep(nextFid);
            intelXeLL_->setMarker(LatencyMarker::SimulationStart, nextFid);
            intelXeLLSimStartFrame_ = nextFid;
            intelXeLLNextFrameId_.store(nextFid, std::memory_order_release);
            intelXeLLActiveAtomic_.store(true, std::memory_order_release);
        } else {
            intelXeLLActiveAtomic_.store(false, std::memory_order_release);
            intelXeLLNextFrameId_.store(0, std::memory_order_release);
            intelXeLLSimStartFrame_ = 0;
            intelXeLLRenderSubmitStartedFrame_ = 0;
            intelXeLL_->configure(LatencyMode::Off, 0.0f, /*fgActive=*/false);
        }
    }

    if (borrowedUpscalerSlot) {
        auto& um = UpscalerManager::instance();
        if (const uint64_t doneFence = presenter_.lastPresentDoneFence(); doneFence != 0) {
            um.recordBridgeSlotExternalFence(
                upscalerOut.slot, presenter_.bridge().d12ToD11Fence12(), doneFence);
        }
        ID3D12Fence* extFence = nullptr;
        uint64_t extVal = 0;
        if (presenter_.lastPresentedExternalFence(&extFence, &extVal)) {
            um.recordBridgeSlotExternalFence(upscalerOut.slot, extFence, extVal);
        }
    }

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
    lastPrepareMs_ = prepareMs;

    const auto& mgrDiag = manager_.diagnostics();
    telemetry_.active = presentedOk;
    telemetry_.activeBackend = manager_.selectedBackend();
    telemetry_.pausedForMenu = in.isPauseOrMenu;
    telemetry_.inGameVsyncActive = (presentedOk && syncInterval > 0);
    telemetry_.generatedFramesThisCycle = mgrDiag.generatedFramesThisCycle;
    telemetry_.presentedFramesThisCycle = mgrDiag.presentedFramesThisCycle;
    telemetry_.totalGeneratedFrames = mgrDiag.totalGeneratedFrames;
    telemetry_.renderedFps = mgrDiag.renderedFps;
    telemetry_.presentedFps = mgrDiag.presentedFps;
    telemetry_.fgGpuTimeMs = mgrDiag.fgGpuTimeMs;
    telemetry_.d3d12CopyMs = lastCopyMs_;
    telemetry_.d3d12PrepareMs = lastPrepareMs_;
    telemetry_.bridgeCpuWaitCount = presenter_.bridge().cpuWaitCount();
    if (presentedOk && (Config::instance().isDevModeEnabled() || Profiler::instance().isEnabled())) {
        if (profWindowFrames_ == 0u) {
            profWindowStartCpuWaits_ = telemetry_.bridgeCpuWaitCount;
            profWindowPrepareMsSum_ = 0.0;
            profWindowCopyMsSum_ = 0.0;
        }
        profWindowPrepareMsSum_ += lastPrepareMs_;
        profWindowCopyMsSum_ += lastCopyMs_;
        ++profWindowFrames_;
        if (profWindowFrames_ >= 1000u) {
            const uint64_t deltaWaits = (telemetry_.bridgeCpuWaitCount >= profWindowStartCpuWaits_)
                ? (telemetry_.bridgeCpuWaitCount - profWindowStartCpuWaits_) : 0u;
            const double avgPrep = profWindowPrepareMsSum_ / static_cast<double>(profWindowFrames_);
            const double avgCopy = profWindowCopyMsSum_ / static_cast<double>(profWindowFrames_);
            wchar_t fgProfMsg[256]{};
            std::swprintf(fgProfMsg, 256,
                L"EDPE PROFILE_SUB (1000f FG-01) | cpuWaits=%llu d3d12PrepareMs=%.3f d3d12CopyMs=%.3f idleExec=%llu idleCoalesced=%llu",
                static_cast<unsigned long long>(deltaWaits),
                avgPrep, avgCopy,
                static_cast<unsigned long long>(presenter_.bridge().waitGpuIdleExecutedCount()),
                static_cast<unsigned long long>(presenter_.bridge().waitGpuIdleCoalescedCount()));
            EdpeLog(fgProfMsg);
            profWindowFrames_ = 0u;
        }
    } else if (profWindowFrames_ > 0u) {
        profWindowFrames_ = 0u;
    }
    telemetry_.amdAntiLag2Dx12Available = (amdAntiLag2Dx12_ != nullptr && amdAntiLag2Dx12_->isAvailable());
    telemetry_.amdAntiLag2Dx12Active = (isAmdFsrFg && presentedOk && presentHr != DXGI_STATUS_OCCLUDED &&
                                        amdAntiLag2Dx12_ != nullptr && amdAntiLag2Dx12_->isActive());
    telemetry_.intelXeLLAvailable = (intelXeLL_ != nullptr && intelXeLL_->isAvailable());
    telemetry_.intelXeLLActive = (wantIntelXeLL && presentedOk && presentHr != DXGI_STATUS_OCCLUDED &&
                                  intelXeLL_ != nullptr && intelXeLL_->isActive());
    if (const auto* activeB = manager_.activeBackend()) {
        telemetry_.maxFramesToGenerate = activeB->maxFramesToGenerate();
        telemetry_.dynamicMfgSupported = activeB->isDynamicMfgSupported();
    } else {
        telemetry_.maxFramesToGenerate = 0;
        telemetry_.dynamicMfgSupported = false;
    }
    if (const auto* nvB = manager_.getBackend(FrameGenerationBackend::NvidiaDlssG)) {
        const auto snap = static_cast<const NvidiaStreamlineFgBackend*>(nvB)->statusSnapshot();
        telemetry_.dlssgPreset = static_cast<uint32_t>(snap.requestedPreset);
        telemetry_.dlssgPresetHookInstalled = snap.ngxPresetHookInstalled;
        telemetry_.dlssgPresetApplied = snap.ngxPresetApplied;
    } else {
        telemetry_.dlssgPreset = static_cast<uint32_t>(dlssgPreset_);
        telemetry_.dlssgPresetHookInstalled = false;
        telemetry_.dlssgPresetApplied = false;
    }
    copyWideTrunc(telemetry_.statusMessage, mgrDiag.statusMessage);

    // After the status copy above, so the failure message is not overwritten. This frame was presented already.
    const bool backendFaulted = handleBackendFaultLocked();

    bool latchedEvalFailure = false;
    if (!backendFaulted && presentedOk && SUCCEEDED(presentHr)) {
        if (!evalCtx.enabled || in.isPauseOrMenu || evalCtx.evalOk) {
            evalFailureGate_.reset();
        } else if (evalFailureGate_.onFailure()) {
            wchar_t reasonBuf[256]{};
            const wchar_t* reason = backendUnavailableReasonLocked(configuredBackend_);
            if (reason && reason[0]) {
                std::wcsncpy(reasonBuf, reason, 255);
            }
            wchar_t msg[384]{};
            if (reasonBuf[0]) {
                std::swprintf(msg, 384,
                              L"EDPE FG: backend evaluate failed %u times in a row (%ls); turning frame generation off until reselected",
                              fg_logic::kMaxConsecutiveEvalFailures, reasonBuf);
            } else {
                std::swprintf(msg, 384,
                              L"EDPE FG: backend evaluate failed %u times in a row; turning frame generation off until reselected",
                              fg_logic::kMaxConsecutiveEvalFailures);
            }
            EdpeLog(msg);

            const FrameGenerationBackend failing = configuredBackend_;
            shutdownLocked(false, L"persistent evaluate failure");
            failedBackend_ = failing;
            updateMotionNeededLocked();
            telemetry_.initFailed = true;
            if (reasonBuf[0]) {
                std::swprintf(telemetry_.statusMessage, 256,
                              L"Off: %.180ls. Select frame generation again to retry.", reasonBuf);
            } else {
                std::wcsncpy(telemetry_.statusMessage,
                             L"Off: the frame generation provider failed. Select frame generation again to retry.", 255);
            }
            latchedEvalFailure = true;
        }
    }

    if (backendFaulted || latchedEvalFailure) {
        const bool ok = presentedOk && SUCCEEDED(presentHr);
        if (outPresentedViaProxy) *outPresentedViaProxy = ok;
        if (ok && outProxyPresentHr) *outProxyPresentHr = presentHr;
    } else if (presentedOk && SUCCEEDED(presentHr)) {
        if (outPresentedViaProxy) *outPresentedViaProxy = true;
        if (outProxyPresentHr) *outProxyPresentHr = presentHr;
    } else {
        // Fail open back to native D3D11 swapchain if proxy presentation ever fails.
        std::wstring msg = L"[EDPE][FG] Proxy present failed; falling back to native Present.";
        EdpeLog(msg.c_str());
        shutdownLocked(false, L"proxy present failed");
        if (outPresentedViaProxy) *outPresentedViaProxy = false;
    }
}

LatencyTelemetry FgRuntime::intelXeLLTelemetry() const {
    if (processExiting_.load(std::memory_order_acquire)) {
        return {};
    }
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (intelXeLL_) {
        return intelXeLL_->queryTelemetry();
    }
    return {};
}

LatencyTelemetry FgRuntime::streamlineLatencyTelemetry() const {
    if (processExiting_.load(std::memory_order_acquire)) {
        return {};
    }
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (auto* b = manager_.getBackend(FrameGenerationBackend::NvidiaDlssG)) {
        return static_cast<const NvidiaStreamlineFgBackend*>(b)->latencyTelemetry();
    }
    return {};
}

FgRuntimeTelemetry FgRuntime::telemetry() const {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    FgRuntimeTelemetry tel = telemetry_;
    tel.dlssgPreset = static_cast<uint32_t>(dlssgPreset_);
    if (const auto* b = manager_.getBackend(FrameGenerationBackend::NvidiaDlssG)) {
        const auto snap = static_cast<const NvidiaStreamlineFgBackend*>(b)->statusSnapshot();
        tel.dlssgPreset = static_cast<uint32_t>(snap.requestedPreset);
        tel.dlssgPresetHookInstalled = snap.ngxPresetHookInstalled;
        tel.dlssgPresetApplied = snap.ngxPresetApplied;
    }
    return tel;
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

bool FgRuntime::acquireSharedMotionDepthSlot(ID3D11DeviceContext4* ctx4,
                                             uint32_t renderW,
                                             uint32_t renderH,
                                             MotionPassExternalOutputs* out) {
    if (!ctx4 || !out || !renderW || !renderH) return false;
    if (!motionNeeded_.load(std::memory_order_acquire)) return false;
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    struct ResetGpuIdleGuard {
        bool& drained;
        explicit ResetGpuIdleGuard(bool& d) : drained(d) { drained = false; }
        ~ResetGpuIdleGuard() { drained = false; }
    } resetGpuIdleGuard{gpuIdleDrainedThisFrame_};
    if (configuredBackend_ == FrameGenerationBackend::Off ||
        !motionNeeded_.load(std::memory_order_relaxed) ||
        !presenter_.isInitialized() || !cachedDev11_) {
        return false;
    }
    const uint32_t slot = presenter_.nextSharedSlot();
    if (!ensureSharedDepthSlot(cachedDev11_.Get(), slot, renderW, renderH) ||
        !ensureSharedMvecSlot(cachedDev11_.Get(), slot, renderW, renderH)) {
        return false;
    }
    if (!sharedMvecUav_[slot] || !sharedMvecSrv_[slot] ||
        !sharedDepthUav_[slot] || !sharedDepthSrv_[slot]) {
        return false;
    }
    presenter_.waitForSharedSlotOnD3D11(ctx4, slot);
    waitedSlotForFrame_ = slot;
    out->motionTex = sharedMvec_[slot].d3d11.Get();
    out->motionUav = sharedMvecUav_[slot].Get();
    out->motionSrv = sharedMvecSrv_[slot].Get();
    out->depthTex = sharedDepth_[slot].d3d11.Get();
    out->depthUav = sharedDepthUav_[slot].Get();
    out->depthSrv = sharedDepthSrv_[slot].Get();
    return true;
}

} // namespace edpe
