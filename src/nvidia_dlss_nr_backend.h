#pragma once

#include "gbuffer_inputs.h"

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>

struct ID3D12Device;
struct ID3D12CommandQueue;
struct ID3D12GraphicsCommandList;

namespace edpe {

// Phase 18.3: NVIDIA DLSS-NR (DLSS 5 3D-Guided Neural Rendering, sl.dlss_nr / kFeatureDLSS_NR)
// User-Staged Community Runtime Adapter.
//
// Invariants:
// - Zero bundled NR binaries in git or releases; loaded dynamically via LoadLibraryExW only.
// - Zero NVIDIA DLSS-RR / Ray Reconstruction integration (explicitly rejected for Cobra).
// - Zero Streamline/NR header leakage into Cobra hooks or cross-vendor GBufferFrameInputs.
// - Strict fail-open when DLL is missing, ABI mismatches, Wine/Proton lacks support, or G-Buffer is invalid.
// - Never calls mid-session slShutdown(); provides cleanupPartialInit() and abandonForProcessExit().

inline constexpr uint32_t kDlssNrAbiVersion = 1u;
inline constexpr uint32_t kDlssNrFeatureIdPlaceholder = 0x4E52u; // Symbolic sl.dlss_nr feature tag

struct DlssNrRuntimeConfig {
    bool enabled = false;             // [NeuralRendering] Enabled=0 (opt-in fail-open default)
    std::string libraryPath;          // [NeuralRendering] LibraryPath= (empty -> user-staged sl.dlss_nr.dll)
    bool isWineOrProton = false;      // True when running under Wine/Proton
    bool useManualHooking = true;     // Mirrors sl::PreferenceFlags::eUseManualHooking
};

struct DlssNrEvalDesc {
    uint64_t frameIndex = 0;
    uint32_t renderWidth = 0;
    uint32_t renderHeight = 0;
    bool hasCleanHdrColor = false;    // Pre-HUD s_clean_hdr_scene_texture available
    bool hasMotionVectors = false;    // MotionPass OutMotion available
    bool hasDepth = false;            // MotionPass OutDepth available
    bool uiLayerIsolated = true;      // Must be true: UiLayer (HUD/canopy) stays isolated from NR
    GBufferFrameInputs gbuffer{};     // Verified Phase 18.1 G-Buffer inputs
    ID3D12GraphicsCommandList* d3d12CmdList = nullptr;

    bool isValid() const noexcept {
        return renderWidth > 0 &&
               renderHeight > 0 &&
               hasCleanHdrColor &&
               hasMotionVectors &&
               hasDepth &&
               uiLayerIsolated &&
               gbuffer.isValidForFrame(frameIndex, renderWidth, renderHeight);
    }
};

// Dynamic C-ABI / mockable function table for user-staged community sl.dlss_nr libraries.
struct DlssNrOps {
    uint32_t (*getAbiVersion)() = nullptr;
    int32_t (*querySupported)(ID3D12Device* d3d12Device, bool isWineOrProton) = nullptr;
    int32_t (*initFeature)(ID3D12Device* d3d12Device,
                           ID3D12CommandQueue* d3d12Queue,
                           bool useManualHooking,
                           void** outContext) = nullptr;
    int32_t (*allocateResources)(void* context, uint32_t width, uint32_t height) = nullptr;
    int32_t (*evaluate)(void* context, const DlssNrEvalDesc* desc) = nullptr;
    void (*releaseResources)(void* context) = nullptr;
    // Unloads the DLSS-NR feature context only; MUST NOT invoke global mid-session slShutdown().
    void (*unloadFeature)(void* context) = nullptr;

    bool isComplete() const noexcept {
        return getAbiVersion != nullptr &&
               querySupported != nullptr &&
               initFeature != nullptr &&
               allocateResources != nullptr &&
               evaluate != nullptr &&
               releaseResources != nullptr &&
               unloadFeature != nullptr;
    }
};

struct DlssNrStatusSnapshot {
    bool enabled = false;
    bool libraryLoaded = false;
    bool abiCompatible = false;
    bool initialized = false;
    bool faulted = false;
    bool processExiting = false;
    uint32_t detectedAbiVersion = 0;
    uint32_t activeWidth = 0;
    uint32_t activeHeight = 0;
    uint64_t evaluatedFrames = 0;
    uint64_t skippedInvalidFrames = 0;
    uint64_t partialInitCleanups = 0;
    char resolvedPath[260]{};
    char unavailableReason[256]{};
};

class NvidiaDlssNrBackend {
public:
    NvidiaDlssNrBackend() = default;
    ~NvidiaDlssNrBackend();

    NvidiaDlssNrBackend(const NvidiaDlssNrBackend&) = delete;
    NvidiaDlssNrBackend& operator=(const NvidiaDlssNrBackend&) = delete;

    static NvidiaDlssNrBackend& instance();

    // Production entry point: dynamically loads user-staged DLL via LoadLibraryExW on Windows
    // and initializes the NR feature over the shared D3D11D3D12Bridge device/queue.
    bool initialize(ID3D12Device* d3d12Device,
                    ID3D12CommandQueue* d3d12Queue,
                    uint32_t renderWidth,
                    uint32_t renderHeight,
                    const DlssNrRuntimeConfig& config);

    // Deterministic entry point for unit tests and injected runtime adapters.
    bool initializeWithOps(ID3D12Device* d3d12Device,
                           ID3D12CommandQueue* d3d12Queue,
                           uint32_t renderWidth,
                           uint32_t renderHeight,
                           const DlssNrRuntimeConfig& config,
                           const DlssNrOps& ops,
                           const char* libraryLabel = "mock:sl.dlss_nr");

    // Evaluates one frame if initialized and inputs pass strict validation.
    // Returns false (fail-open pass-through) on any missing/stale G-Buffer or runtime error.
    bool evaluate(const DlssNrEvalDesc& desc);

    // Releases feature resources and unloads the NR feature context ONLY.
    // Never calls global mid-session slShutdown() or FreeLibrary() mid-session.
    void shutdown();

    // Lock-free process-exit guard (Issue #54): prevents blocking driver/Streamline teardown.
    void abandonForProcessExit() noexcept;

    bool isInitialized() const noexcept;
    bool isFaulted() const noexcept;
    bool isProcessExiting() const noexcept;
    const char* unavailableReason() const noexcept;
    DlssNrStatusSnapshot statusSnapshot() const;

private:
    void setUnavailableReasonLocked(const char* reason);
    void releaseActiveFeatureLocked();
    void cleanupPartialInitLocked(bool contextCreated, bool resourcesAllocated);
    bool loadUserStagedLibraryLocked(const std::string& requestedPath);
    bool initializeWithLoadedOpsLocked(ID3D12Device* d3d12Device,
                                       ID3D12CommandQueue* d3d12Queue,
                                       uint32_t renderWidth,
                                       uint32_t renderHeight);

    mutable std::mutex mutex_;
    std::atomic<bool> processExiting_{false};
    std::atomic<bool> initialized_{false};
    std::atomic<bool> faulted_{false};

    DlssNrRuntimeConfig config_{};
    DlssNrOps ops_{};
    void* dllHandle_ = nullptr; // HMODULE on Windows; intentionally never FreeLibrary'd mid-session
    void* featureContext_ = nullptr;
    bool libraryLoaded_ = false;
    bool abiCompatible_ = false;
    bool resourcesAllocated_ = false;
    uint32_t detectedAbiVersion_ = 0;
    uint32_t activeWidth_ = 0;
    uint32_t activeHeight_ = 0;
    uint64_t evaluatedFrames_ = 0;
    uint64_t skippedInvalidFrames_ = 0;
    uint64_t partialInitCleanups_ = 0;
    char resolvedPath_[260]{};
    char unavailableReason_[256] = "DLSS-NR disabled (opt-in [NeuralRendering] Enabled=0)";
};

} // namespace edpe
