#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <functional>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace edpe {

#if defined(_WIN32) || defined(_MSC_VER)
#define EDPE_RENDERDOC_CC __cdecl
#else
#define EDPE_RENDERDOC_CC
#endif

inline constexpr int kRenderDocApiVersion160 = 10600; // eRENDERDOC_API_Version_1_6_0

using RenderDocGetApiFn = int(EDPE_RENDERDOC_CC*)(int version, void** outApiPointers);
using RenderDocTriggerMultiFrameCaptureFn = void(EDPE_RENDERDOC_CC*)(uint32_t numFrames);

/// Minimal ABI-compatible prefix of RenderDoc's official RENDERDOC_API_1_6_0 struct
/// up to and including TriggerMultiFrameCapture (slot index 22).
struct RenderDocApi160Prefix {
    void* GetAPIVersion;
    void* SetCaptureOptionU32;
    void* SetCaptureOptionF32;
    void* GetCaptureOptionU32;
    void* GetCaptureOptionF32;
    void* SetFocusToggleKeys;
    void* SetCaptureKeys;
    void* GetOverlayBits;
    void* MaskOverlayBits;
    void* RemoveHooks;
    void* UnloadCrashHandler;
    void* SetCaptureFilePathTemplate;
    void* GetCaptureFilePathTemplate;
    void* GetNumCaptures;
    void* GetCapture;
    void* TriggerCapture;
    void* IsTargetControlConnected;
    void* LaunchReplayUI;
    void* SetActiveWindow;
    void* StartFrameCapture;
    void* IsFrameCapturing;
    void* EndFrameCapture;
    RenderDocTriggerMultiFrameCaptureFn TriggerMultiFrameCapture;
};

static_assert(offsetof(RenderDocApi160Prefix, TriggerMultiFrameCapture) == 22 * sizeof(void*),
              "TriggerMultiFrameCapture must sit at slot 22 in RENDERDOC_API_1_6_0");
static_assert(sizeof(RenderDocApi160Prefix) == 23 * sizeof(void*),
              "RenderDocApi160Prefix must contain exactly 23 pointer slots");

class RenderDocTrap {
public:
    enum class Status {
        Triggered,
        CooldownActive,
        Unavailable,
    };

    using TriggerFn = std::function<void(uint32_t)>;

    static constexpr uint64_t kDefaultCooldownMs = 15000;
    static constexpr uint32_t kMinFrames = 1;
    static constexpr uint32_t kMaxFrames = 3;

    explicit RenderDocTrap(uint64_t cooldownMs = kDefaultCooldownMs) noexcept
        : cooldownMs_(cooldownMs) {}

    /// Test/injection constructor: bypasses Win32 DLL lookup and uses the supplied callback.
    /// Passing an empty callback simulates renderdoc.dll being absent (Unavailable).
    explicit RenderDocTrap(TriggerFn customTrigger, uint64_t cooldownMs = kDefaultCooldownMs)
        : customTrigger_(std::move(customTrigger)),
          cooldownMs_(cooldownMs),
          bound_(true),
          unavailable_(!static_cast<bool>(customTrigger_)) {}

    /// Lazily probes for renderdoc.dll once; permanently marks unavailable on failure.
    bool tryBindOnce() noexcept {
        if (bound_) {
            return !unavailable_;
        }
        bound_ = true;
#if defined(_WIN32)
        const HMODULE mod = GetModuleHandleW(L"renderdoc.dll");
        if (!mod) {
            unavailable_ = true;
            return false;
        }
        const auto getApi = reinterpret_cast<RenderDocGetApiFn>(
            GetProcAddress(mod, "RENDERDOC_GetAPI"));
        if (!getApi) {
            unavailable_ = true;
            return false;
        }
        void* apiPtr = nullptr;
        if (getApi(kRenderDocApiVersion160, &apiPtr) != 1 || !apiPtr) {
            unavailable_ = true;
            return false;
        }
        auto* api = static_cast<RenderDocApi160Prefix*>(apiPtr);
        if (!api->TriggerMultiFrameCapture) {
            unavailable_ = true;
            return false;
        }
        api_ = api;
        unavailable_ = false;
        return true;
#else
        unavailable_ = true;
        return false;
#endif
    }

    bool isUnavailable() const noexcept { return unavailable_; }
    bool isBound() const noexcept { return bound_; }
    uint32_t lastCapturedFrames() const noexcept { return lastCapturedFrames_; }
    uint32_t lastAnomalyMask() const noexcept { return lastAnomalyMask_; }

    Status requestCapture(uint32_t numFrames, uint64_t nowMs, uint32_t anomalyMask) {
        if (!tryBindOnce()) {
            return Status::Unavailable;
        }
        if (hasTriggered_ &&
            (nowMs < lastCaptureMs_ || (nowMs - lastCaptureMs_) < cooldownMs_)) {
            return Status::CooldownActive;
        }

        const uint32_t clamped = std::clamp(numFrames, kMinFrames, kMaxFrames);
        if (customTrigger_) {
            customTrigger_(clamped);
        } else if (api_ && api_->TriggerMultiFrameCapture) {
            api_->TriggerMultiFrameCapture(clamped);
        } else {
            unavailable_ = true;
            return Status::Unavailable;
        }

        lastCaptureMs_ = nowMs;
        hasTriggered_ = true;
        lastCapturedFrames_ = clamped;
        lastAnomalyMask_ = anomalyMask;
        return Status::Triggered;
    }

private:
    RenderDocApi160Prefix* api_ = nullptr;
    TriggerFn customTrigger_{};
    uint64_t cooldownMs_ = kDefaultCooldownMs;
    uint64_t lastCaptureMs_ = 0;
    uint32_t lastCapturedFrames_ = 0;
    uint32_t lastAnomalyMask_ = 0;
    bool bound_ = false;
    bool unavailable_ = false;
    bool hasTriggered_ = false;
};

#undef EDPE_RENDERDOC_CC

} // namespace edpe
