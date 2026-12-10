#pragma once

#include "fg_backend.h"

#include <cfloat>
#include <cstdint>
#include <memory>
#include <type_traits>

namespace edpe {

inline bool shouldMarkSlMotionVectorsDilated(const FrameGenerationInputs& inputs) noexcept {
    return inputs.motionVectorsDilated;
}

// In-memory DEV diagnostic toggles for NVIDIA Streamline DLSS-G A/B testing (Issue #51).
// Never serialized to edpe.ini; defaults match production behavior.
enum class DlssgDepthSepPreset : uint32_t {
    SdkDefault40 = 0,
    Sep5 = 1,
    Sep0_5 = 2,
    Sep0_05 = 3,
    Sep0_005 = 4
};

enum class DlssgCameraMatrixMode : uint32_t {
    Full = 0,
    IdentityClipToPrev = 1
};

enum class DlssgTagLifecycle : uint32_t {
    ValidUntilPresent = 0,
    OnlyValidNow = 1
};

enum class DlssgMvecScaleMode : uint32_t {
    DefaultInvSize = 0,
    NegatedInvSize = 1,
    Ndc2xInvSize = 2,
    Zero = 3,
    FlipYInvSize = 4,
    FlipXInvSize = 5,
    HalfInvSize = 6,
    NegHalfInvSize = 7,
    RawOne = 8
};

enum class DlssgProjMatrixMode : uint32_t {
    Normal = 0,
    Transposed = 1
};

struct DlssgDiagOptions {
    DlssgDepthSepPreset depthSeparationPreset = DlssgDepthSepPreset::SdkDefault40;
    DlssgCameraMatrixMode cameraMatrixMode = DlssgCameraMatrixMode::Full;
    DlssgTagLifecycle tagLifecycle = DlssgTagLifecycle::ValidUntilPresent;
    bool tagHudless = true;
    bool useInfiniteCameraFar = false;
    DlssgMvecScaleMode mvecScaleMode = DlssgMvecScaleMode::DefaultInvSize;
    DlssgProjMatrixMode projMatrixMode = DlssgProjMatrixMode::Normal;
    bool tagDepth = true;
    bool immediateFenceWait = false;
    bool cameraMotionIncluded = true;
    bool explicitD3D12Barriers = false;
    bool motionVectorsJittered = false;

    bool operator==(const DlssgDiagOptions&) const = default;
};

inline float resolveDlssgDepthSeparation(DlssgDepthSepPreset preset) noexcept {
    switch (preset) {
    case DlssgDepthSepPreset::SdkDefault40: return 40.0f;
    case DlssgDepthSepPreset::Sep5: return 5.0f;
    case DlssgDepthSepPreset::Sep0_5: return 0.5f;
    case DlssgDepthSepPreset::Sep0_05: return 0.05f;
    case DlssgDepthSepPreset::Sep0_005: return 0.005f;
    default: return 40.0f;
    }
}

inline float resolveDlssgCameraFar(bool useInfiniteCameraFar) noexcept {
    return useInfiniteCameraFar ? FLT_MAX : 1.0e6f;
}

inline bool shouldTagSlHudless(bool effectiveEnable,
                               const FrameGenerationInputs& inputs,
                               const DlssgDiagOptions& opts) noexcept {
    return effectiveEnable && (inputs.hudlessColor != nullptr) && opts.tagHudless;
}

inline const char* dlssgCameraMatrixModeToString(DlssgCameraMatrixMode mode) noexcept {
    switch (mode) {
    case DlssgCameraMatrixMode::Full: return "Full";
    case DlssgCameraMatrixMode::IdentityClipToPrev: return "IdentityClipToPrev";
    default: return "Full";
    }
}

inline const char* dlssgTagLifecycleToString(DlssgTagLifecycle lifecycle) noexcept {
    switch (lifecycle) {
    case DlssgTagLifecycle::ValidUntilPresent: return "ValidUntilPresent";
    case DlssgTagLifecycle::OnlyValidNow: return "OnlyValidNow";
    default: return "ValidUntilPresent";
    }
}

inline bool isDlssgMvecScaleRaw(DlssgMvecScaleMode mode) noexcept {
    return mode == DlssgMvecScaleMode::RawOne;
}

inline float resolveDlssgMvecScaleMultiplierX(DlssgMvecScaleMode mode) noexcept {
    switch (mode) {
    case DlssgMvecScaleMode::DefaultInvSize: return 1.0f;
    case DlssgMvecScaleMode::NegatedInvSize: return -1.0f;
    case DlssgMvecScaleMode::Ndc2xInvSize: return 2.0f;
    case DlssgMvecScaleMode::Zero: return 0.0f;
    case DlssgMvecScaleMode::FlipYInvSize: return 1.0f;
    case DlssgMvecScaleMode::FlipXInvSize: return -1.0f;
    case DlssgMvecScaleMode::HalfInvSize: return 0.5f;
    case DlssgMvecScaleMode::NegHalfInvSize: return -0.5f;
    case DlssgMvecScaleMode::RawOne: return 1.0f;
    default: return 1.0f;
    }
}

inline float resolveDlssgMvecScaleMultiplierY(DlssgMvecScaleMode mode) noexcept {
    switch (mode) {
    case DlssgMvecScaleMode::DefaultInvSize: return 1.0f;
    case DlssgMvecScaleMode::NegatedInvSize: return -1.0f;
    case DlssgMvecScaleMode::Ndc2xInvSize: return 2.0f;
    case DlssgMvecScaleMode::Zero: return 0.0f;
    case DlssgMvecScaleMode::FlipYInvSize: return -1.0f;
    case DlssgMvecScaleMode::FlipXInvSize: return 1.0f;
    case DlssgMvecScaleMode::HalfInvSize: return 0.5f;
    case DlssgMvecScaleMode::NegHalfInvSize: return -0.5f;
    case DlssgMvecScaleMode::RawOne: return 1.0f;
    default: return 1.0f;
    }
}

inline bool shouldTagSlDepth(bool effectiveEnable,
                             const FrameGenerationInputs& inputs,
                             const DlssgDiagOptions& opts) noexcept {
    return effectiveEnable && (inputs.depth != nullptr) && opts.tagDepth;
}

inline const char* dlssgMvecScaleModeToString(DlssgMvecScaleMode mode) noexcept {
    switch (mode) {
    case DlssgMvecScaleMode::DefaultInvSize: return "1/W";
    case DlssgMvecScaleMode::NegatedInvSize: return "-1/W";
    case DlssgMvecScaleMode::Ndc2xInvSize: return "2/W";
    case DlssgMvecScaleMode::Zero: return "0";
    case DlssgMvecScaleMode::FlipYInvSize: return "1/W,-1/H";
    case DlssgMvecScaleMode::FlipXInvSize: return "-1/W,1/H";
    case DlssgMvecScaleMode::HalfInvSize: return "0.5/W";
    case DlssgMvecScaleMode::NegHalfInvSize: return "-0.5/W";
    case DlssgMvecScaleMode::RawOne: return "1.0";
    default: return "1/W";
    }
}

inline const char* dlssgProjMatrixModeToString(DlssgProjMatrixMode mode) noexcept {
    switch (mode) {
    case DlssgProjMatrixMode::Normal: return "Normal";
    case DlssgProjMatrixMode::Transposed: return "Transposed";
    default: return "Normal";
    }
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

constexpr bool shouldTransposeSlReprojMatrices(const DlssgDiagOptions& diag) noexcept {
    return diag.projMatrixMode == DlssgProjMatrixMode::Transposed &&
           diag.cameraMatrixMode == DlssgCameraMatrixMode::Full;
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
    bool cameraFarAutoReverted = false;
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

    // Reflex Boost (eLowLatency vs eLowLatencyWithBoost) and Dynamic MFG controls.
    void setLowLatencyBoost(bool boost);
    bool isLowLatencyBoost() const;

    void setDynamicMfgMode(bool enableDynamic, float targetFps = 0.0f);
    bool isDynamicMfgEnabled() const;

    void setDebugView(bool enabled) override;
    bool isDebugViewEnabled() const override;
    bool presentsRealFrame() const override;

    // In-memory DEV diagnostic controls (Issue #51).
    void setDiagOptions(const DlssgDiagOptions& opts);
    DlssgDiagOptions diagOptions() const;
    bool wasCameraFarAutoReverted() const;

    // Invokes slReflexSleep for the current frame token when Reflex is active.
    bool reflexSleepCurrentFrame();

    // Configures Reflex frame-rate cap (microseconds) via sl::ReflexOptions::frameLimitUs.
    void setFrameLimitFps(float fps);
    bool isReflexFrameLimiterActive() const;

    // Emits early eSimulationEnd + eRenderSubmitStart PCL markers for the in-flight frame token.
    void markRenderSubmitStart();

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
