#pragma once

#include "fg_backend.h"
#include "latency_backend.h"

#include <cstdint>
#include <memory>
#include <type_traits>

namespace edpe {

enum class DlssgPreset : uint32_t {
    PresetA = 1,
    PresetB = 2,
    PresetC = 3
};

inline constexpr DlssgPreset kDefaultDlssgPreset = DlssgPreset::PresetC;

constexpr DlssgPreset sanitizeDlssgPreset(int raw) noexcept {
    switch (raw) {
    case 1: return DlssgPreset::PresetA;
    case 2: return DlssgPreset::PresetB;
    case 3: return DlssgPreset::PresetC;
    default: return kDefaultDlssgPreset;
    }
}

constexpr const char* dlssgPresetLetter(DlssgPreset p) noexcept {
    switch (p) {
    case DlssgPreset::PresetA: return "A";
    case DlssgPreset::PresetB: return "B";
    case DlssgPreset::PresetC:
    default: return "C";
    }
}

constexpr const wchar_t* dlssgPresetLetterW(DlssgPreset p) noexcept {
    switch (p) {
    case DlssgPreset::PresetA: return L"A";
    case DlssgPreset::PresetB: return L"B";
    case DlssgPreset::PresetC:
    default: return L"C";
    }
}

constexpr const char* dlssgPresetLabel(DlssgPreset p) noexcept {
    switch (p) {
    case DlssgPreset::PresetA: return "Preset A (Standard)";
    case DlssgPreset::PresetB: return "Preset B (UI Recomposition)";
    case DlssgPreset::PresetC:
    default: return "Preset C (FG Lite - Default)";
    }
}

constexpr bool shouldEnableSlUiRecomposition(DlssgPreset preset,
                                             bool effectiveEnable,
                                             bool keepOverlayVisible,
                                             bool hasHudless,
                                             bool hasPackedUi) noexcept {
    return preset == DlssgPreset::PresetB && effectiveEnable && !keepOverlayVisible && hasHudless &&
           hasPackedUi;
}

constexpr bool shouldEnableNgxLiteCandidateBlending(DlssgPreset preset) noexcept {
    return preset == DlssgPreset::PresetC;
}

inline bool shouldMarkSlMotionVectorsDilated(const FrameGenerationInputs& inputs) noexcept {
    return inputs.motionVectorsDilated;
}

constexpr bool shouldSetSlRenderingGameFrames(bool isPauseOrMenu) noexcept {
    return !isPauseOrMenu;
}

template <typename ConstsT>
constexpr bool hasSlRenderingGameFramesField() noexcept {
    return requires(ConstsT& c) { c.renderingGameFrames; };
}

template <typename ConstsT>
inline void assignSlRenderingGameFrames(ConstsT& c, bool renderingGameFrames) noexcept {
    if constexpr (requires { c.renderingGameFrames; }) {
        using BoolT = std::remove_cvref_t<decltype(c.renderingGameFrames)>;
        if constexpr (std::is_same_v<BoolT, bool>) {
            c.renderingGameFrames = renderingGameFrames;
        } else {
            c.renderingGameFrames = renderingGameFrames ? BoolT::eTrue : BoolT::eFalse;
        }
    }
}

// Capability & runtime diagnostics snapshot from NVIDIA Streamline (Phase 15).
struct StreamlineStatusSnapshot {
    bool interposerFound = false;
    bool signatureVerified = false;
    bool slInitialized = false;
    bool reflexSupported = false;
    bool pclSupported = false;
    bool dlssgSupported = false;
    bool vsyncSupported = false;
    bool dynamicMfgSupported = false;
    uint32_t maxFramesToGenerate = 0;
    uint32_t lastPresentedFrames = 0;
    uint32_t dlssgStatusFlags = 0; // sl::DLSSGStatus bitmask
    int32_t lastDlssgSupportCode = -1;
    int32_t lastReflexSupportCode = -1;
    int32_t lastSlResult = 0;
    uint64_t estimatedVramBytes = 0;
    bool hasInputsCompletionFence = false;
    DlssgPreset requestedPreset = kDefaultDlssgPreset;
    bool ngxPresetHookInstalled = false;
    bool ngxPresetApplied = false;
    uint32_t lastHookedUiRecomposition = 0;
    uint32_t lastHookedLiteCandidateBlending = 0;
    char slVersion[32]{};
    char dlssgVersion[32]{};
    char reflexVersion[32]{};
    wchar_t unavailableReason[256]{};
};

// NVIDIA DLSS Frame Generation backend via Streamline SDK v2.14+ (Phase 15).
// Uses ManualHooking (eUseManualHooking | eUseFrameBasedResourceTagging) and dynamic
// LoadLibrary("sl.interposer.dll") after embedded NVIDIA signature verification so
// EDPE's dxgi.dll proxy hooks are never bypassed or conflicted.
// Automatically couples mandatory sl.reflex + sl.pcl frame tokens with sl.dlss_g.
class NvidiaStreamlineFgBackend : public IFrameGenerationBackend {
public:
    NvidiaStreamlineFgBackend();
    ~NvidiaStreamlineFgBackend() override;

    FrameGenerationBackend backendType() const override { return FrameGenerationBackend::NvidiaDlssG; }
    const wchar_t* name() const override { return L"NVIDIA DLSS Frame Generation"; }

    bool isAvailable() const override;
    const wchar_t* unavailableReason() const override;

    // Capability-driven limits queried from slDLSSGGetState (never hardcoded).
    uint32_t maxFramesToGenerate() const override;
    bool isDynamicMfgSupported() const override;

    bool initialize(D3D12ProxyPresenter* presenter) override;
    void shutdown() override;

    bool evaluate(ID3D12GraphicsCommandList* cmdList,
                  const FrameGenerationInputs& inputs,
                  bool enabled,
                  uint32_t requestedExtraFrames,
                  uint32_t* outGeneratedFrames) override;

    void resetHistory() override;
    bool isFaulted() const override;

    // Reflex Boost (eLowLatency vs eLowLatencyWithBoost) and Dynamic MFG controls.
    void setLowLatencyBoost(bool boost);
    bool isLowLatencyBoost() const;

    void setDynamicMfgMode(bool enableDynamic, float targetFps = 0.0f);
    bool isDynamicMfgEnabled() const;

    void setDlssgPreset(DlssgPreset preset);
    DlssgPreset dlssgPreset() const;

    void setDebugView(bool enabled) override;
    bool isDebugViewEnabled() const override;
    bool presentsRealFrame() const override;

    // Invokes slReflexSleep for the current frame token when Reflex is active.
    bool reflexSleepCurrentFrame();

    // Configures Reflex frame-rate cap (microseconds) via sl::ReflexOptions::frameLimitUs.
    void setFrameLimitFps(float fps);
    bool isReflexFrameLimiterActive() const;

    // Emits early eSimulationEnd + eRenderSubmitStart PCL markers for the in-flight frame token.
    void markRenderSubmitStart();

    // Lock-free off-thread input marker (eInputSample, deduplicated 1/frame, never locks mutex).
    void notifyInputSample();

    // Unified Reflex latency telemetry populated from rate-limited slReflexGetState().
    LatencyTelemetry latencyTelemetry() const;

    // Safe process-exit teardown: closes lock-free input gate without spinning or locking.
    void abandonForProcessExit();

    StreamlineStatusSnapshot statusSnapshot() const;

    // Transiently probes Streamline initialization, security signature, Reflex/PCL,
    // and DLSS-G capability on the given adapter without replacing any swapchain.
    static bool probeCapabilities(ID3D12Device* d3d12Device,
                                  StreamlineStatusSnapshot* outSnapshot);

    // Probes Streamline capability for an adapter LUID via slInit + slIsFeatureSupported
    // without creating a D3D12 device or calling slSetD3DDevice.
    static bool probeCapabilitiesForLuid(LUID adapterLuid,
                                         StreamlineStatusSnapshot* outSnapshot);

    static const char* dlssgStatusToString(uint32_t statusMask);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace edpe
