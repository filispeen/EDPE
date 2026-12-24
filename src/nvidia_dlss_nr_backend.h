#pragma once

#include "dlss_nr_availability_logic.h"
#include "gbuffer_inputs.h"

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>

struct ID3D11Device;
struct ID3D11DeviceContext;
struct ID3D11Texture2D;
struct ID3D11ShaderResourceView;
struct ID3D12Device;
struct ID3D12CommandQueue;
struct ID3D12GraphicsCommandList;
struct ID3D12Resource;

namespace edpe {

// Phase 18.3b: Direct User-Staged NVIDIA DLSS 5 Neural Rendering (nvngx_dlssnr.dll, NGX Feature 18).
//
// Invariants:
// - Zero bundled NR binaries in git or releases; loaded dynamically via LoadLibraryExW only.
// - Zero NVIDIA DLSS-RR / Ray Reconstruction integration (explicitly rejected for Cobra).
// - Zero NGX/Streamline/NR header leakage into Cobra hooks or cross-vendor GBufferFrameInputs.
// - Strict fail-open & zero allocation when disabled, DLL missing, ABI mismatches, Wine/Proton,
//   pause/menu active, or G-Buffer invalid.
// - Never calls mid-session slShutdown(), NVSDK_NGX_D3D12_Shutdown1(), or FreeLibrary();
//   provides cleanupPartialInit() and abandonForProcessExit().

inline constexpr uint32_t kDlssNrAbiVersion = 1u;
inline constexpr uint32_t kDlssNrNgxFeatureId = 18u; // [VERIFIED-IN-SRC] nvngx_dlssnr.dll NGX feature ID
inline constexpr uint32_t kDlssNrNgxSdkVersion = 0x0000015u; // [VERIFIED-IN-SRC] NGX SDK 21

enum class DlssNrHookPoint : uint32_t {
    Render = 0,   // Pre-upscale at render resolution (default; fewer pixels for RTX 20-50, strictly pre-UiLayer)
    Upscaled = 1, // Post-upscale at output resolution (strictly pre-UiLayer)
};

enum class DlssNrDetailStability : uint32_t {
    Off = 0,
    Auto = 1,   // Active on Upscaled hook point; off on Render
    Always = 2, // Always active (recommended under Render hook point)
};

enum class DlssNrStyle : uint32_t {
    Default = 0,   // Standard / strongest local contrast
    Natural = 1,   // Gentler detail & tonal balance
    Cinematic = 2, // Film-like toned highlights
};

struct DlssNrRuntimeConfig {
    bool enabled = false;                                       // [NeuralRendering] Enabled=0 (opt-in fail-open)
    std::string libraryPath;                                    // [NeuralRendering] LibraryPath= (empty -> auto-locate nvngx_dlssnr.dll)
    bool isWineOrProton = false;                                // True when running under Wine/Proton
    bool useManualHooking = true;                               // Mirrors sl::PreferenceFlags::eUseManualHooking
    DlssNrHookPoint hookPoint = DlssNrHookPoint::Render;        // [NeuralRendering] HookPoint=0 (Render) | 1 (Upscaled)
    DlssNrDetailStability detailStability = DlssNrDetailStability::Auto; // [NeuralRendering] DetailStability=0|1|2
    uint32_t passes = 1u;                                       // [NeuralRendering] Passes=1 (clamped to 1)
    DlssNrStyle style = DlssNrStyle::Default;                   // [NeuralRendering] Style=0|1|2
    uint32_t preset = 0u;                                       // [NeuralRendering] Preset=0..3
    float intensity = 1.0f;                                     // [NeuralRendering] Intensity [0.0, 2.0]
    float localStructureStrength = 1.0f;                        // [NeuralRendering] LocalStructure [0.0, 2.0]
    float localToneStrength = 1.0f;                             // [NeuralRendering] LocalTone [0.0, 2.0]
    float skinStructureStrength = -1.0f;                        // [NeuralRendering] SkinStructure [-1.0, 2.0] (-1 = model default)
    bool useAutoMask = true;                                    // Maps to DLSSNR.UseAutoMask

    bool effectiveDetailStabilityActive() const noexcept {
        if (detailStability == DlssNrDetailStability::Always) return true;
        if (detailStability == DlssNrDetailStability::Off) return false;
        return hookPoint == DlssNrHookPoint::Upscaled;
    }

    // nvngx_dlssnr.dll reads tuning parameters (Intensity, Style, LocalStructure, LocalTone,
    // SkinStructure, UseAutoMask, Preset) once during CreateFeature(18); values written only at
    // EvaluateFeature are ignored. Rebuilding Feature 18 (while keeping D3D12Bridge & NGX Init
    // cached) applies every control cleanly.
    bool requiresReinitFrom(const DlssNrRuntimeConfig& o) const noexcept {
        return hookPoint != o.hookPoint ||
               preset != o.preset ||
               libraryPath != o.libraryPath ||
               detailStability != o.detailStability ||
               style != o.style ||
               intensity != o.intensity ||
               localStructureStrength != o.localStructureStrength ||
               localToneStrength != o.localToneStrength ||
               skinStructureStrength != o.skinStructureStrength ||
               useAutoMask != o.useAutoMask;
    }

    bool tuningDiffersFrom(const DlssNrRuntimeConfig& o) const noexcept {
        return requiresReinitFrom(o);
    }
};

struct DlssNrEvalDesc {
    uint64_t frameIndex = 0;
    uint32_t renderWidth = 0;         // Active NR working width (renderW for Render, outputW for Upscaled)
    uint32_t renderHeight = 0;        // Active NR working height
    uint32_t guideWidth = 0;          // Depth/MVec guide width (0 -> defaults to renderWidth)
    uint32_t guideHeight = 0;         // Depth/MVec guide height (0 -> defaults to renderHeight)
    DlssNrHookPoint hookPoint = DlssNrHookPoint::Render;
    bool hasCleanHdrColor = false;    // Pre-HUD s_clean_hdr_scene_texture available
    bool hasMotionVectors = false;    // MotionPass OutMotion available
    bool hasDepth = false;            // MotionPass OutDepth available
    bool depthInverted = true;        // Cobra reversed-Z depth (DLSSNR.DepthInverted=1)
    bool reset = false;               // History reset on cut/resize/resume
    bool pauseOrMenuActive = false;   // Stand down cleanly on loading screens / pause menus
    bool uiLayerIsolated = true;      // Must be true: UiLayer (HUD/canopy) stays isolated from NR
    float mvScaleX = 1.0f;            // Motion vector scale into NR working pixels
    float mvScaleY = 1.0f;
    GBufferFrameInputs gbuffer{};     // Verified Phase 18.1 G-Buffer inputs
    ID3D12GraphicsCommandList* d3d12CmdList = nullptr;
    ID3D12Resource* colorIn = nullptr;
    ID3D12Resource* colorOut = nullptr;
    ID3D12Resource* depthIn = nullptr;
    ID3D12Resource* motionIn = nullptr;
    ID3D12Resource* unpackedNormalRough = nullptr;
    ID3D12Resource* unpackedAlbedo = nullptr;
    ID3D12Resource* unpackedMaterial = nullptr;

    uint32_t effectiveGuideWidth() const noexcept {
        return guideWidth != 0 ? guideWidth : renderWidth;
    }
    uint32_t effectiveGuideHeight() const noexcept {
        return guideHeight != 0 ? guideHeight : renderHeight;
    }

    bool isValid() const noexcept {
        if (pauseOrMenuActive) return false;
        const uint32_t gw = effectiveGuideWidth();
        const uint32_t gh = effectiveGuideHeight();
        return renderWidth > 0 &&
               renderHeight > 0 &&
               gw > 0 &&
               gh > 0 &&
               hasCleanHdrColor &&
               hasMotionVectors &&
               hasDepth &&
               uiLayerIsolated &&
               gbuffer.isValidForFrame(frameIndex, gw, gh);
    }
};

// Dynamic C-ABI / mockable function table for user-staged nvngx_dlssnr.dll or community adapters.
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
    bool usingDirectNgx = false;
    uint32_t detectedAbiVersion = 0;
    uint32_t activeWidth = 0;
    uint32_t activeHeight = 0;
    DlssNrHookPoint hookPoint = DlssNrHookPoint::Render;
    DlssNrDetailStability detailStability = DlssNrDetailStability::Auto;
    float lastGpuTimeMs = 0.0f;
    uint64_t evaluatedFrames = 0;
    uint64_t skippedInvalidFrames = 0;
    uint64_t partialInitCleanups = 0;
    char detectedDllVersion[64]{};
    char resolvedPath[260]{};
    char unavailableReason[256]{};
};

// D3D11-side inputs for executing DLSS 5 NR through the isolated D3D11<->D3D12 bridge.
struct DlssNrD3D11PassInputs {
    ID3D11Device* device = nullptr;
    ID3D11DeviceContext* context = nullptr;
    ID3D11Texture2D* colorIn = nullptr;
    ID3D11Texture2D* depthIn = nullptr;
    ID3D11Texture2D* motionIn = nullptr;
    uint64_t frameIndex = 0;
    uint32_t workWidth = 0;
    uint32_t workHeight = 0;
    uint32_t guideWidth = 0;
    uint32_t guideHeight = 0;
    float mvScaleX = 1.0f;
    float mvScaleY = 1.0f;
    bool depthInverted = true;
    bool reset = false;
    bool pauseOrMenuActive = false;
    bool uiLayerIsolated = true;
    float worldFromView[12] = {
        1.0f, 0.0f, 0.0f, 0.0f,
        0.0f, 1.0f, 0.0f, 0.0f,
        0.0f, 0.0f, 1.0f, 0.0f,
    };
    GBufferFrameInputs gbuffer{};
};

class NvidiaDlssNrBackend {
public:
    NvidiaDlssNrBackend();
    ~NvidiaDlssNrBackend();

    NvidiaDlssNrBackend(const NvidiaDlssNrBackend&) = delete;
    NvidiaDlssNrBackend& operator=(const NvidiaDlssNrBackend&) = delete;

    static NvidiaDlssNrBackend& instance();

    // Production entry point: dynamically loads user-staged nvngx_dlssnr.dll (or custom adapter)
    // via LoadLibraryExW on Windows and initializes NGX Feature 18 over D3D12.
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
                           const char* libraryLabel = "mock:nvngx_dlssnr");

    // Evaluates one frame if initialized and inputs pass strict validation.
    // Returns false (fail-open pass-through) on any missing/stale G-Buffer, menu stand-down, or runtime error.
    bool evaluate(const DlssNrEvalDesc& desc);

    // High-level D3D11 entry point called from UpscalerManager (Render or Upscaled hook point,
    // strictly before UiLayer). Lazily allocates bridge/unpack resources ONLY when config.enabled == true.
    // On success, populates outColorTex / outColorSrv with the NR-enhanced D3D11 texture.
    bool executeD3D11Pass(const DlssNrD3D11PassInputs& inputs,
                          const DlssNrRuntimeConfig& config,
                          ID3D11Texture2D** outColorTex,
                          ID3D11ShaderResourceView** outColorSrv);

    // Resets temporal history and releases resolution-dependent feature resources on resize.
    void onResize();

    // Requests a history reset on the next evaluated frame (e.g. camera cut or menu resume).
    void requestReset() noexcept;

    // Clears a prior session fault so the user can retry after staging nvngx_dlssnr.dll or changing settings.
    void clearFaultAndRetry();

    // Probes whether user-staged nvngx_dlssnr.dll is discoverable on disk (read-only, no D3D12 init).
    // Performs filesystem I/O; NEVER call per-frame in the render loop (use ensureAvailabilityCached / cachedAvailability).
    bool probeUserStagedLibrary(const std::string& requestedPath,
                                std::string* outResolvedPath = nullptr,
                                std::string* outVersion = nullptr) const;

    // One-time thread-safe cached availability check (zero filesystem I/O after first call).
    // Uses the exact same nvngx_dlssnr.dll search paths as the runtime and logs at most once if missing.
    DlssNrAvailabilityInfo ensureAvailabilityCached(const std::string& requestedPath,
                                                    bool isWineOrProton) const;

    // Explicit re-probe (e.g. triggered by a user-initiated Retry button; never called per-frame).
    DlssNrAvailabilityInfo refreshAvailabilityCache(const std::string& requestedPath,
                                                    bool isWineOrProton) const;

    // Pure read-only accessors for cached nvngx_dlssnr.dll availability (zero I/O, safe per-frame).
    DlssNrAvailabilityInfo cachedAvailability() const;
    bool isAvailabilityCached() const noexcept;
    bool isLibraryAvailableFast() const noexcept;

    // Deterministic test hook to inject cached availability without touching the filesystem.
    void setCachedAvailabilityForTesting(const DlssNrAvailabilityInfo& info);

    // Releases only the active NGX Feature 18 handle while keeping D3D11D3D12Bridge and global
    // NGX device init alive so mid-session UI toggles never destroy/recreate ID3D12Device.
    void deactivateFeature();

    // Releases feature resources and unloads the NR feature context ONLY.
    // Never calls global mid-session slShutdown(), NVSDK_NGX_D3D12_Shutdown1(), or FreeLibrary().
    void shutdown();

    // Lock-free process-exit guard (Issue #54): prevents blocking driver/Streamline teardown.
    void abandonForProcessExit() noexcept;

    bool isInitialized() const noexcept;
    bool isFaulted() const noexcept;
    bool isProcessExiting() const noexcept;
    const char* unavailableReason() const noexcept;
    DlssNrStatusSnapshot statusSnapshot() const;

private:
    struct D3D11BridgeHost;

    void setUnavailableReasonLocked(const char* reason);
    void updateCachedAvailabilityLocked(const DlssNrAvailabilityInfo& info) const;
    DlssNrAvailabilityInfo probeAndStoreAvailabilityLocked(const std::string& requestedPath,
                                                           bool isWineOrProton,
                                                           bool allowInfoLog) const;
    void releaseActiveFeatureLocked();
    void cleanupPartialInitLocked(bool contextCreated, bool resourcesAllocated);
    bool loadUserStagedLibraryLocked(const std::string& requestedPath);
    bool initializeWithLoadedOpsLocked(ID3D12Device* d3d12Device,
                                       ID3D12CommandQueue* d3d12Queue,
                                       uint32_t renderWidth,
                                       uint32_t renderHeight);

    mutable std::mutex mutex_;
    mutable std::mutex availabilityMutex_;
    std::atomic<bool> processExiting_{false};
    std::atomic<bool> initialized_{false};
    std::atomic<bool> faulted_{false};
    std::atomic<bool> pendingReset_{true};
    mutable std::atomic<bool> availabilityCached_{false};
    mutable std::atomic<bool> libraryAvailableCached_{false};
    mutable DlssNrAvailabilityInfo cachedAvailability_{
        makeDlssNrAvailabilityInfo(DlssNrAvailabilityStatus::MissingDll)
    };
    mutable bool loggedAvailabilityOnce_{false};

    DlssNrRuntimeConfig config_{};
    DlssNrOps ops_{};
    void* dllHandle_ = nullptr; // HMODULE on Windows; intentionally never FreeLibrary'd mid-session
    void* featureContext_ = nullptr;
    bool libraryLoaded_ = false;
    bool abiCompatible_ = false;
    bool usingDirectNgx_ = false;
    bool resourcesAllocated_ = false;
    uint32_t detectedAbiVersion_ = 0;
    uint32_t activeWidth_ = 0;
    uint32_t activeHeight_ = 0;
    float lastGpuTimeMs_ = 0.0f;
    uint64_t evaluatedFrames_ = 0;
    uint64_t skippedInvalidFrames_ = 0;
    uint64_t partialInitCleanups_ = 0;
    char detectedDllVersion_[64]{};
    char resolvedPath_[260]{};
    char unavailableReason_[256] = "DLSS-NR disabled (opt-in [NeuralRendering] Enabled=0)";

    std::unique_ptr<D3D11BridgeHost> d3d11Host_;
};

} // namespace edpe
