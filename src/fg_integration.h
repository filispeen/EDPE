#pragma once

#include "amd_fsr_fg_logic.h"
#include "fg_backend.h"
#include "fg_ui_pack_pass.h"
#include "nvidia_sl_fg_backend.h"
#include "temporal_math.h"

#include <d3d11_4.h>
#include <dxgi1_6.h>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <mutex>
#include <thread>

namespace edpe {

class AmdAntiLag2D3D12Backend;
class IntelXeLLBackend;
struct MotionPassExternalOutputs;

// Frame snapshot exported from ContextCensus to FgRuntime on Present().
struct FgSceneSnapshot {
    bool valid = false;
    ID3D11Texture2D* hudlessColorTex = nullptr;
    ID3D11Texture2D* depthTex = nullptr;
    ID3D11ShaderResourceView* depthSrv = nullptr;
    ID3D11Texture2D* motionVectorsTex = nullptr;
    ID3D11ShaderResourceView* uiHdrSrv = nullptr;
    ID3D11ShaderResourceView* uiLdrSrv = nullptr;
    ID3D11ShaderResourceView* uiMultSrv = nullptr;
    uint32_t renderWidth = 0;
    uint32_t renderHeight = 0;
    uint32_t outputWidth = 0;
    uint32_t outputHeight = 0;
    float jitterX = 0.0f;
    float jitterY = 0.0f;
    float motionScaleX = 1.0f;
    float motionScaleY = 1.0f;
    float frameTimeMs = 16.667f;
    uint64_t frameIndex = 0;
    bool reset = false;
    bool colorIsHdr = false;
    bool isPauseOrMenu = false;
    CameraProjection cameraNow{};
    CameraProjection cameraPrevious{};
    bool motionVectorsDilated = false;
    float viewmodelNearScale = 1.0f;
    bool onFootActive = false;
    uint32_t weaponMatchedDraws = 0;
};

struct FgRuntimeTelemetry {
    FrameGenerationBackend configuredBackend = FrameGenerationBackend::Off;
    FrameGenerationBackend activeBackend = FrameGenerationBackend::Off;
    bool active = false;
    bool pausedForMenu = false;
    bool inGameVsyncActive = false;
    bool exclusiveFullscreenBlocked = false;
    bool renderDocBlocked = false;
    bool initFailed = false;
    uint32_t maxFramesToGenerate = 0;
    bool dynamicMfgSupported = false;
    uint32_t dlssgPreset = 3;
    bool dlssgPresetHookInstalled = false;
    bool dlssgPresetApplied = false;
    uint32_t generatedFramesThisCycle = 0;
    uint32_t presentedFramesThisCycle = 1;
    uint64_t totalGeneratedFrames = 0;
    float renderedFps = 0.0f;
    float presentedFps = 0.0f;
    float fgGpuTimeMs = 0.0f;
    double d3d12CopyMs = 0.0;
    double d3d12PrepareMs = 0.0;
    bool amdAntiLag2Dx12Available = false;
    bool amdAntiLag2Dx12Active = false;
    bool intelXeLLAvailable = false;
    bool intelXeLLActive = false;
    uint64_t bridgeCpuWaitCount = 0;
    wchar_t statusMessage[256] = L"Off";
};

struct FgInputsDiagFields {
    FrameGenerationBackend backend = FrameGenerationBackend::Off;
    bool lowResMv = false;
    bool dilated = false;
    float viewmodelNearScale = 1.0f;
    bool onFoot = false;
    uint32_t weaponMatched = 0;
    uint32_t hudlessFmt = 0;
    uint32_t bbRawFmt = 0;
    uint32_t bbCleanFmt = 0;
    uint32_t renderW = 0;
    uint32_t renderH = 0;
    uint32_t outW = 0;
    uint32_t outH = 0;
    bool isHdr = false;
};

// Intentionally ignores weaponMatched so 0 <-> 1 flicker during ship/menu transitions
// does not spam edpe.log; weaponMatched is still printed whenever another field changes.
inline bool shouldEmitFgInputsDiagLog(bool hasLogged,
                                      const FgInputsDiagFields& prev,
                                      const FgInputsDiagFields& cur) noexcept {
    if (!hasLogged) return true;
    return cur.backend != prev.backend ||
           cur.lowResMv != prev.lowResMv ||
           cur.dilated != prev.dilated ||
           std::fabs(cur.viewmodelNearScale - prev.viewmodelNearScale) > 1e-3f ||
           cur.onFoot != prev.onFoot ||
           cur.hudlessFmt != prev.hudlessFmt ||
           cur.bbRawFmt != prev.bbRawFmt ||
           cur.bbCleanFmt != prev.bbCleanFmt ||
           cur.renderW != prev.renderW ||
           cur.renderH != prev.renderH ||
           cur.outW != prev.outW ||
           cur.outH != prev.outH ||
           cur.isHdr != prev.isHdr;
}

// Live runtime orchestrator bridging EDPE's D3D11 scene + HUD layers into
// D3D12ProxyPresenter + FrameGenerationManager (Phase 14 FSR FG / Phase 15 DLSS-G).
// Mounts a click-through WS_CHILD Flip-model D3D12 overlay over Elite's client area
// so toggling FG ON/OFF at runtime requires no game restart and fails open on any error.
class FgRuntime {
public:
    static FgRuntime& instance();

    FgRuntime(const FgRuntime&) = delete;
    FgRuntime& operator=(const FgRuntime&) = delete;

    // Applies UI/INI configuration. Changing target backend clears prior init-failure latch.
    void applyConfig(int backendInt,
                     int multiplier,
                     bool dynamicMfg,
                     float dynamicTargetFps,
                     bool reflexBoost,
                     int dlssgPreset = 3);

    // True when ContextCensus must generate depth + camera motion vectors even if SR is Bypass.
    bool isMotionNeeded() const;
    FrameGenerationBackend configuredBackend() const noexcept {
        return configuredBackendAtomic_.load(std::memory_order_relaxed);
    }
    bool isInitFailed() const noexcept {
        return initFailedAtomic_.load(std::memory_order_relaxed);
    }

    // Called from observedPresent after UiOnPresent(). If *outPresentedViaProxy is true,
    // observedPresent must skip original(gameSwapChain->Present) for this frame and return
    // *outProxyPresentHr (if provided) as the Present HRESULT.
    void onPresent(IDXGISwapChain* gameSwapChain,
                   UINT syncInterval,
                   UINT flags,
                   bool* outPresentedViaProxy,
                   bool overlayMenuVisible = false,
                   HRESULT* outProxyPresentHr = nullptr,
                   bool standDownLatency = false);

    // Called from observedResizeBuffers before native ResizeBuffers executes.
    void onResize(IDXGISwapChain* gameSwapChain);

    // Called from observedRelease when a DXGI swapchain is destroyed.
    void onSwapChainRelease(IUnknown* object);

    void shutdown();
    void onProcessExit();

    // Turns frame generation off (waiting for its GPU work) so it starts again on the next frame. Called before an
    // upscaler backend change, which can change the render size: frame generation must not have GPU work in flight
    // that still reads the shared textures sized for the old render size.
    void restartForUpscalerChange();

    // Runs lightweight once-per-process capability detection (e.g. DLSS-G adapter check on NVIDIA)
    // without disrupting the active swapchain.
    void ensureCapabilitiesProbed(ID3D11Device* d3d11Device);

    // Launches capability detection on a background thread so Present/UI never stalls.
    void startCapabilitiesProbeAsync(ID3D11Device* d3d11Device);
    bool isCapabilitiesProbeInProgress() const;

    FgRuntimeTelemetry telemetry() const;
    LatencyTelemetry streamlineLatencyTelemetry() const;
    LatencyTelemetry intelXeLLTelemetry() const;
    bool isBackendAvailable(FrameGenerationBackend backend) const;
    void setFgDebugView(bool enabled);
    bool fgDebugView() const;
    const wchar_t* backendUnavailableReason(FrameGenerationBackend backend) const;

    void setTelemetryTimingEnabled(bool enabled);
    void setFrameLimitFps(float maxFps);
    void setDynamicTargetFpsOverride(float targetFps);
    bool isReflexFrameLimiterActive() const;
    void onMainSceneRenderStart();

    bool acquireSharedMotionDepthSlot(ID3D11DeviceContext4* ctx4,
                                      uint32_t renderW,
                                      uint32_t renderH,
                                      MotionPassExternalOutputs* out);

    // Custom window message dispatcher invoked from edpeWndProc on gameHwnd's UI thread
    // so the WS_CHILD overlay HWND is created/resized/destroyed on the owning thread.
    static bool handleWindowMessage(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp, LRESULT* outResult);

    // Forwards keyboard and mouse messages from gameHwnd to the active FG overlay child HWND
    // when a chained DXGI overlay (such as ReShade) is loaded, so it can receive input without
    // stealing window focus from the game.
    static void forwardInputToOverlay(HWND parentHwnd, UINT msg, WPARAM wp, LPARAM lp);

private:
    FgRuntime();
    ~FgRuntime();

    bool ensureOverlayWindow(HWND parentHwnd, uint32_t width, uint32_t height);
    void hideOverlayWindow();
    void destroyOverlayWindow();
    void syncOverlayWindowSize(uint32_t fallbackWidth, uint32_t fallbackHeight);

    bool ensureSharedHudlessSlot(uint32_t slot, uint32_t outW, uint32_t outH, DXGI_FORMAT cleanFmt);
    bool ensureSharedDepthSlot(ID3D11Device* dev11, uint32_t slot, uint32_t renderW, uint32_t renderH);
    bool ensureSharedMvecSlot(ID3D11Device* dev11, uint32_t slot, uint32_t renderW, uint32_t renderH);
    bool ensureDepthExtractCs(ID3D11Device* dev11);
    bool extractDepthToShared(ID3D11DeviceContext* ctx,
                              ID3D11ShaderResourceView* depthSrv,
                              uint32_t renderW,
                              uint32_t renderH,
                              uint32_t slot);
    bool ensureSharedUiSlot(ID3D11Device* dev11,
                            ID3D11DeviceContext* ctx11,
                            uint32_t slot,
                            uint32_t outW,
                            uint32_t outH);
    void releaseBridgeResources();
    void shutdownLocked(bool keepBridge = false, const wchar_t* reason = nullptr);
    bool handleDeviceLostLocked();
    bool handleBackendFaultLocked();
    void joinProbeThread();
    void updateMotionNeededLocked();
    const wchar_t* backendUnavailableReasonLocked(FrameGenerationBackend backend) const;

    std::thread probeThread_;
    std::atomic<bool> probeStarted_{false};
    std::atomic<bool> probeInProgress_{false};

    mutable std::recursive_mutex mutex_;
    FrameGenerationBackend configuredBackend_ = FrameGenerationBackend::Off;
    FrameGenerationBackend failedBackend_ = FrameGenerationBackend::Off;
    uint32_t requestedMultiplier_ = 2;
    bool dynamicMfg_ = false;
    float dynamicTargetFps_ = 0.0f;
    bool reflexBoost_ = false;
    DlssgPreset dlssgPreset_ = kDefaultDlssgPreset;
    bool fgDebugView_ = false;

    IDXGISwapChain* trackedSwapChain_ = nullptr;
    HWND gameHwnd_ = nullptr;
    HWND overlayParentHwnd_ = nullptr;
    HWND overlayHwnd_ = nullptr;
    ATOM overlayClassAtom_ = 0;

    Microsoft::WRL::ComPtr<ID3D11Device> cachedDev11_;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> cachedCtx11_;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext4> cachedCtx4_;
    HWND cachedScHwnd_ = nullptr;

    D3D12ProxyPresenter presenter_;
    // Declared BEFORE manager_ so reverse member destruction destroys manager_
    // (including AmdFsrFgBackend) before amdAntiLag2Dx12_, and amdAntiLag2Dx12_ before presenter_.
    std::unique_ptr<AmdAntiLag2D3D12Backend> amdAntiLag2Dx12_;
    bool amdAntiLag2Dx12InitAttempted_ = false;
    ID3D12Device* amdAntiLag2Dx12Device_ = nullptr;
    std::unique_ptr<IntelXeLLBackend> intelXeLL_;
    bool intelXeLLInitAttempted_ = false;
    ID3D12Device* intelXeLLDevice_ = nullptr;
    std::atomic<bool> intelXeLLActiveAtomic_{false};
    std::atomic<uint64_t> intelXeLLNextFrameId_{0};
    uint64_t intelXeLLSimStartFrame_ = 0;
    uint64_t intelXeLLRenderSubmitStartedFrame_ = 0;
    FrameGenerationManager manager_;
    FgUiPackPass uiPackPass_;

    static constexpr uint32_t kSharedSlotCount = D3D11D3D12Bridge::kAllocatorCount;
    std::array<SharedBridgeTexture, kSharedSlotCount> sharedHudless_{};
    std::array<SharedBridgeTexture, kSharedSlotCount> sharedUi_{};
    std::array<SharedBridgeTexture, kSharedSlotCount> sharedDepth_{};
    std::array<SharedBridgeTexture, kSharedSlotCount> sharedMvec_{};
    std::array<Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView>, kSharedSlotCount> sharedUiUav_{};
    std::array<Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView>, kSharedSlotCount> sharedDepthUav_{};
    std::array<Microsoft::WRL::ComPtr<ID3D11ShaderResourceView>, kSharedSlotCount> sharedDepthSrv_{};
    std::array<Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView>, kSharedSlotCount> sharedMvecUav_{};
    std::array<Microsoft::WRL::ComPtr<ID3D11ShaderResourceView>, kSharedSlotCount> sharedMvecSrv_{};
    Microsoft::WRL::ComPtr<ID3D11ComputeShader> depthExtractCs_;

    std::atomic<bool> motionNeeded_{false};
    std::atomic<FrameGenerationBackend> configuredBackendAtomic_{FrameGenerationBackend::Off};
    std::atomic<bool> initFailedAtomic_{false};
    std::atomic<bool> fastOffReady_{true};
    std::atomic<bool> nvidiaFgActive_{false};
    std::atomic<bool> reflexLimiterActive_{false};
    std::atomic<bool> processExiting_{false};
    bool gpuIdleDrainedThisFrame_ = false;
    bool slInputHandlerRegistered_ = false;
    std::atomic<float> frameLimitFps_{0.0f};
    std::atomic<float> dynamicTargetFpsOverride_{0.0f};

    uint64_t monotonicFrameIndex_ = 0;
    uint32_t waitedSlotForFrame_ = UINT32_MAX;
    DXGI_COLOR_SPACE_TYPE lastAppliedColorSpace_ = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
    uint32_t lastValidRenderW_ = 0;
    uint32_t lastValidRenderH_ = 0;
    uint64_t missedSnapLogCount_ = 0;
    double lastCopyMs_ = 0.0;
    double lastPrepareMs_ = 0.0;
    uint32_t profWindowFrames_ = 0u;
    double profWindowPrepareMsSum_ = 0.0;
    double profWindowCopyMsSum_ = 0.0;
    uint64_t profWindowStartCpuWaits_ = 0u;
    bool hasLoggedFgInputs_ = false;
    FgInputsDiagFields lastLoggedFgInputs_{};
    bool capabilitiesProbed_ = false;
    bool uiPackPassInitialized_ = false;
    bool amdDllAvailable_ = false;
    bool dlssgCapAvailable_ = false;
    wchar_t amdUnavailableReason_[256]{};
    wchar_t dlssgUnavailableReason_[256]{};

    fg_logic::PersistentEvalFailureGate evalFailureGate_{};
    FgRuntimeTelemetry telemetry_{};
};

// Formats the destroy-child failure line for destroyOverlayWindow(). Exposed so the unit test asserts against
// this exact formatter; a change to the wording here must be matched in the test's REQUIREs.
int formatDestroyChildFailure(wchar_t (&out)[224], bool sent, DWORD err, DWORD_PTR res);

int formatFgInputsDiagLog(wchar_t (&out)[320], const FgInputsDiagFields& f);

// The gone-parent line destroyOverlayWindow() logs when no live parent can receive the destroy message.
// Named here so the unit test pins this exact text instead of a copy that can drift.
inline constexpr wchar_t kFgDestroyChildNoParentMessage[] =
    L"EDPE FG: overlay child left unreaped; no live game window to send the destroy message to";

} // namespace edpe
