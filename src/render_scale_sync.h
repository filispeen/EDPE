#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace edpe {

// ============================================================================
// Pure Render-Scale Math & Bidirectional Synchronization State Machine
// Zero <windows.h> / D3D dependencies for full cross-platform unit testing.
//
// Invariants (verified against EliteDangerous64.exe build 337764 via REA):
// 1. Single source of truth for sizing is game_window / swapchain (windowW x windowH),
//    NEVER previous internal render resolution. Double-scaling
//    (game_window * SSAA) * EDPE_R_SCALE is architecturally impossible.
// 2. Cobra's exact internal resolution formula (RVA 0x28D71E7..0x28D722A):
//      renderW = static_cast<uint32_t>(static_cast<float>(windowW) * scale) // cvttss2si
//      renderH = static_cast<uint32_t>(static_cast<float>(windowH) * scale) // cvttss2si
//    No power-of-2/4/8/16 alignment is performed by Cobra.
// 3. Echo suppression prevents feedback loops when EDPE writes a new scale to Cobra
//    and subsequently observes it back in RenderFrame.
// ============================================================================

inline constexpr float    kRenderScaleMin             = 0.333333f;
inline constexpr float    kRenderScaleMax             = 2.000000f;
inline constexpr float    kSupersamplingGuardrailMin  = 0.500000f;
inline constexpr float    kSupersamplingGuardrailMax  = 2.000000f;
inline constexpr float    kSupersamplingAnisoEpsilon  = 0.020000f;
inline constexpr float    kRenderScaleEpsilon         = 1.0e-4f;
inline constexpr float    kRenderScalePresetTolerance = 0.015f;
inline constexpr uint32_t kRenderMinWidth             = 256u;
inline constexpr uint32_t kRenderMinHeight            = 144u;

enum class RenderScaleSource : uint8_t {
    kNone     = 0,
    kGameMenu = 1,
    kEdpeUi   = 2,
    kDrs      = 3,
};

inline constexpr const char* renderScaleSourceName(RenderScaleSource s) noexcept {
    switch (s) {
    case RenderScaleSource::kGameMenu: return "game_menu";
    case RenderScaleSource::kEdpeUi:   return "edpe_ui";
    case RenderScaleSource::kDrs:      return "drs";
    default:                           return "none";
    }
}

enum class RenderScalePreset : uint8_t {
    kCustom           = 0,
    kNativeAA         = 1,
    kQuality          = 2,
    kBalanced         = 3,
    kPerformance      = 4,
    kUltraPerformance = 5,
};

inline constexpr const char* renderScalePresetName(RenderScalePreset p) noexcept {
    switch (p) {
    case RenderScalePreset::kNativeAA:         return "Native AA";
    case RenderScalePreset::kQuality:          return "Quality";
    case RenderScalePreset::kBalanced:         return "Balanced";
    case RenderScalePreset::kPerformance:      return "Performance";
    case RenderScalePreset::kUltraPerformance: return "Ultra Performance";
    default:                                   return "Custom";
    }
}

struct RenderSize {
    uint32_t width  = 0u;
    uint32_t height = 0u;

    constexpr bool operator==(const RenderSize& rhs) const noexcept {
        return width == rhs.width && height == rhs.height;
    }

    constexpr bool operator!=(const RenderSize& rhs) const noexcept {
        return !(*this == rhs);
    }
};

inline float presetToRenderScale(RenderScalePreset preset) noexcept {
    switch (preset) {
    case RenderScalePreset::kQuality:          return 0.666667f;
    case RenderScalePreset::kBalanced:         return 0.580000f;
    case RenderScalePreset::kPerformance:      return 0.500000f;
    case RenderScalePreset::kUltraPerformance: return 0.333333f;
    case RenderScalePreset::kNativeAA:
    case RenderScalePreset::kCustom:
    default:                                   return 1.000000f;
    }
}

inline RenderScalePreset classifyRenderScalePreset(float scale) noexcept {
    if (!std::isfinite(scale) || scale <= 0.0f) {
        return RenderScalePreset::kCustom;
    }
    struct Entry {
        RenderScalePreset preset;
        float scale;
    };
    static constexpr Entry kEntries[] = {
        { RenderScalePreset::kNativeAA,         1.000000f },
        { RenderScalePreset::kQuality,          0.666667f },
        { RenderScalePreset::kBalanced,         0.580000f },
        { RenderScalePreset::kPerformance,      0.500000f },
        { RenderScalePreset::kUltraPerformance, 0.333333f },
    };
    for (const auto& e : kEntries) {
        if (std::fabs(scale - e.scale) <= kRenderScalePresetTolerance) {
            return e.preset;
        }
    }
    return RenderScalePreset::kCustom;
}

inline float clampRenderScale(float scale, uint32_t windowW = 0u, uint32_t windowH = 0u) noexcept {
    if (!std::isfinite(scale) || scale <= 0.0f) {
        return 1.0f;
    }
    float s = std::clamp(scale, kRenderScaleMin, kRenderScaleMax);
    if (windowW >= kRenderMinWidth && windowH >= kRenderMinHeight) {
        const float minScaleW = (static_cast<float>(kRenderMinWidth) + 0.5f) / static_cast<float>(windowW);
        const float minScaleH = (static_cast<float>(kRenderMinHeight) + 0.5f) / static_cast<float>(windowH);
        const float floorScale = std::min(1.0f, std::max(minScaleW, minScaleH));
        if (s < floorScale) {
            s = floorScale;
        }
    }
    return s;
}

// Matches Cobra's exact cvttss2si truncation toward zero from window/swapchain size.
inline RenderSize computeCobraRenderSize(uint32_t windowW, uint32_t windowH, float effectiveScale) noexcept {
    if (windowW == 0u || windowH == 0u) {
        return { 0u, 0u };
    }
    const float clamped = clampRenderScale(effectiveScale, windowW, windowH);
    const float rawW = static_cast<float>(windowW) * clamped;
    const float rawH = static_cast<float>(windowH) * clamped;
    const uint32_t rw = (std::isfinite(rawW) && rawW >= 1.0f) ? static_cast<uint32_t>(rawW) : 1u;
    const uint32_t rh = (std::isfinite(rawH) && rawH >= 1.0f) ? static_cast<uint32_t>(rawH) : 1u;
    return { rw, rh };
}

// Shared validation used by context_census.cpp::isMainSceneMrtDepth and unit tests.
// Accepts 0.333333f with Cobra's cvttss2si 1px truncation (639x359@1080p, 853x479@1440p,
// 1279x719@4K) while still rejecting 25% quarter-res reflection/probe buffers.
inline bool isMainSceneDepthSizeValid(uint32_t depthW, uint32_t depthH, uint32_t outW, uint32_t outH) noexcept {
    if (depthW == 0u || depthH == 0u) return false;
    if (outW == 0u || outH == 0u) return true;
    if (depthW > outW || depthH > outH) return false;
    if (outW > outH && depthW == depthH) return false;
    const float dsvAspect = static_cast<float>(depthW) / static_cast<float>(depthH);
    const float outAspect = static_cast<float>(outW) / static_cast<float>(outH);
    if (std::fabs(dsvAspect - outAspect) > 0.05f) return false;
    if (outW >= 640u) {
        if (depthW < kRenderMinWidth || depthH < kRenderMinHeight) return false;
        if (static_cast<uint64_t>(depthW) * 100ull < static_cast<uint64_t>(outW) * 32ull) return false;
        if (static_cast<uint64_t>(depthH) * 100ull < static_cast<uint64_t>(outH) * 32ull) return false;
    }
    return true;
}

enum class SupersamplingGuardrailReason : uint8_t {
    kOk               = 0,
    kInvalidInput     = 1,
    kClampedBelowMin  = 2,
    kClampedAboveMax  = 3,
    kAnisotropicRatio = 4,
};

struct SupersamplingGuardrailResult {
    float safeScale = 1.0f;
    float observedScaleX = 1.0f;
    float observedScaleY = 1.0f;
    bool clamped = false;
    bool failOpen = false;
    SupersamplingGuardrailReason reason = SupersamplingGuardrailReason::kOk;
};

// Guards against NaN/Inf/zero, extreme (< 0.5 or > 2.0), or anisotropic (|scaleX - scaleY| > eps)
// supersampling ratios. Invalid inputs always fail open to 1.0 even when guardrailsEnabled is false.
inline SupersamplingGuardrailResult evaluateSupersamplingGuardrail(
    float scaleX,
    float scaleY,
    uint32_t outputW = 0u,
    uint32_t outputH = 0u,
    bool guardrailsEnabled = true) noexcept {
    SupersamplingGuardrailResult res{};
    if (!std::isfinite(scaleX) || !std::isfinite(scaleY) || scaleX <= 0.0f || scaleY <= 0.0f) {
        res.safeScale = 1.0f;
        res.clamped = true;
        res.failOpen = true;
        res.reason = SupersamplingGuardrailReason::kInvalidInput;
        return res;
    }
    res.observedScaleX = scaleX;
    res.observedScaleY = scaleY;
    if (!guardrailsEnabled) {
        res.safeScale = clampRenderScale(scaleX, outputW, outputH);
        res.clamped = false;
        res.failOpen = false;
        res.reason = SupersamplingGuardrailReason::kOk;
        return res;
    }
    if (std::fabs(scaleX - scaleY) > kSupersamplingAnisoEpsilon) {
        res.safeScale = 1.0f;
        res.clamped = true;
        res.failOpen = true;
        res.reason = SupersamplingGuardrailReason::kAnisotropicRatio;
        return res;
    }
    const float avg = 0.5f * (scaleX + scaleY);
    if (avg < kSupersamplingGuardrailMin) {
        res.safeScale = clampRenderScale(kSupersamplingGuardrailMin, outputW, outputH);
        res.clamped = true;
        res.failOpen = false;
        res.reason = SupersamplingGuardrailReason::kClampedBelowMin;
        return res;
    }
    if (avg > kSupersamplingGuardrailMax) {
        res.safeScale = kSupersamplingGuardrailMax;
        res.clamped = true;
        res.failOpen = false;
        res.reason = SupersamplingGuardrailReason::kClampedAboveMax;
        return res;
    }
    res.safeScale = clampRenderScale(avg, outputW, outputH);
    res.clamped = (std::fabs(res.safeScale - avg) > kRenderScaleEpsilon);
    res.failOpen = false;
    res.reason = SupersamplingGuardrailReason::kOk;
    return res;
}

inline SupersamplingGuardrailResult evaluateSupersamplingRatioFromSizes(
    uint32_t renderW,
    uint32_t renderH,
    uint32_t outputW,
    uint32_t outputH,
    bool guardrailsEnabled = true) noexcept {
    if (renderW == 0u || renderH == 0u || outputW == 0u || outputH == 0u) {
        SupersamplingGuardrailResult res{};
        res.safeScale = 1.0f;
        res.clamped = true;
        res.failOpen = true;
        res.reason = SupersamplingGuardrailReason::kInvalidInput;
        return res;
    }
    const float scaleX = static_cast<float>(renderW) / static_cast<float>(outputW);
    const float scaleY = static_cast<float>(renderH) / static_cast<float>(outputH);
    return evaluateSupersamplingGuardrail(scaleX, scaleY, outputW, outputH, guardrailsEnabled);
}

class RenderScaleSync {
public:
    struct TransitionEvent {
        bool changed = false;
        bool needsTemporalReset = false;
        RenderScaleSource source = RenderScaleSource::kNone;
        float prevScale = 1.0f;
        float nextScale = 1.0f;
        RenderSize renderSize{};
        RenderScalePreset preset = RenderScalePreset::kNativeAA;
    };

    void reset() noexcept {
        initialized_ = false;
        windowW_ = 0u;
        windowH_ = 0u;
        activeScale_ = 1.0f;
        lastObservedGameScale_ = 1.0f;
        lastRender_ = {};
        lastSource_ = RenderScaleSource::kNone;
        syncedPreset_ = RenderScalePreset::kNativeAA;
        hasPendingApply_ = false;
        pendingScale_ = 1.0f;
        pendingSource_ = RenderScaleSource::kNone;
        echoSuppressActive_ = false;
        echoExpectedScale_ = 1.0f;
    }

    TransitionEvent onGameObserved(
        uint32_t windowW,
        uint32_t windowH,
        float gameRequestedScale,
        float gameActiveScale) noexcept {
        TransitionEvent ev{};
        windowW_ = windowW;
        windowH_ = windowH;

        if (!std::isfinite(gameRequestedScale) || gameRequestedScale <= 0.0f) {
            return ev;
        }
        const float req = std::clamp(gameRequestedScale, kRenderScaleMin, kRenderScaleMax);
        const float act = (std::isfinite(gameActiveScale) && gameActiveScale > 0.0f)
            ? std::clamp(gameActiveScale, kRenderScaleMin, kRenderScaleMax)
            : req;

        if (!initialized_) {
            initialized_ = true;
            activeScale_ = req;
            lastObservedGameScale_ = req;
            lastRender_ = computeCobraRenderSize(windowW, windowH, req);
            syncedPreset_ = classifyRenderScalePreset(req);
            lastSource_ = RenderScaleSource::kGameMenu;
            return ev;
        }

        if (echoSuppressActive_) {
            if (std::fabs(req - echoExpectedScale_) <= kRenderScaleEpsilon) {
                if (std::fabs(act - echoExpectedScale_) <= kRenderScaleEpsilon) {
                    echoSuppressActive_ = false;
                }
                return ev;
            }
            // User changed scale in the game menu to a value different from our staged write.
            echoSuppressActive_ = false;
        }

        if (std::fabs(req - lastObservedGameScale_) > kRenderScaleEpsilon) {
            const float prev = activeScale_;
            const RenderSize prevRender = lastRender_;
            activeScale_ = req;
            lastObservedGameScale_ = req;
            syncedPreset_ = classifyRenderScalePreset(req);
            lastSource_ = RenderScaleSource::kGameMenu;
            hasPendingApply_ = false;
            pendingSource_ = RenderScaleSource::kNone;
            const RenderSize nextRender = computeCobraRenderSize(windowW, windowH, req);
            lastRender_ = nextRender;

            ev.changed = true;
            ev.needsTemporalReset = (nextRender != prevRender) || (std::fabs(req - prev) > kRenderScaleEpsilon);
            ev.source = RenderScaleSource::kGameMenu;
            ev.prevScale = prev;
            ev.nextScale = req;
            ev.renderSize = nextRender;
            ev.preset = syncedPreset_;
        }
        return ev;
    }

    // Requests a single effective scale relative to windowW x windowH (never multiplied by activeScale_).
    bool requestScale(
        uint32_t windowW,
        uint32_t windowH,
        float targetScale,
        RenderScaleSource source) noexcept {
        if (source != RenderScaleSource::kEdpeUi && source != RenderScaleSource::kDrs) {
            return false;
        }
        if (windowW > 0u && windowH > 0u) {
            windowW_ = windowW;
            windowH_ = windowH;
        }
        const uint32_t effW = (windowW > 0u) ? windowW : windowW_;
        const uint32_t effH = (windowH > 0u) ? windowH : windowH_;
        const float clamped = clampRenderScale(targetScale, effW, effH);
        if (!hasPendingApply_ && std::fabs(clamped - activeScale_) <= kRenderScaleEpsilon) {
            return false;
        }
        hasPendingApply_ = true;
        pendingScale_ = clamped;
        pendingSource_ = source;
        return true;
    }

    bool consumePendingApply(
        uint32_t windowW,
        uint32_t windowH,
        float* outScaleToWrite,
        TransitionEvent* outEvent) noexcept {
        if (!hasPendingApply_) {
            return false;
        }
        if (windowW > 0u && windowH > 0u) {
            windowW_ = windowW;
            windowH_ = windowH;
        }
        const uint32_t effW = (windowW > 0u) ? windowW : windowW_;
        const uint32_t effH = (windowH > 0u) ? windowH : windowH_;
        const float clamped = clampRenderScale(pendingScale_, effW, effH);
        const RenderScaleSource src = pendingSource_;
        hasPendingApply_ = false;
        pendingSource_ = RenderScaleSource::kNone;

        const float prev = activeScale_;
        const RenderSize nextRender = computeCobraRenderSize(effW, effH, clamped);

        initialized_ = true;
        activeScale_ = clamped;
        lastObservedGameScale_ = clamped;
        lastRender_ = nextRender;
        lastSource_ = src;
        syncedPreset_ = classifyRenderScalePreset(clamped);
        echoSuppressActive_ = true;
        echoExpectedScale_ = clamped;

        if (outScaleToWrite) {
            *outScaleToWrite = clamped;
        }
        if (outEvent) {
            outEvent->changed = true;
            outEvent->needsTemporalReset = true;
            outEvent->source = src;
            outEvent->prevScale = prev;
            outEvent->nextScale = clamped;
            outEvent->renderSize = nextRender;
            outEvent->preset = syncedPreset_;
        }
        return true;
    }

    bool initialized() const noexcept { return initialized_; }
    float activeScale() const noexcept { return activeScale_; }
    RenderScalePreset syncedPreset() const noexcept { return syncedPreset_; }
    RenderScaleSource lastSource() const noexcept { return lastSource_; }
    RenderSize renderSize() const noexcept { return lastRender_; }
    bool hasPendingApply() const noexcept { return hasPendingApply_; }
    bool echoSuppressActive() const noexcept { return echoSuppressActive_; }
    uint32_t windowWidth() const noexcept { return windowW_; }
    uint32_t windowHeight() const noexcept { return windowH_; }

private:
    bool initialized_ = false;
    uint32_t windowW_ = 0u;
    uint32_t windowH_ = 0u;
    float activeScale_ = 1.0f;
    float lastObservedGameScale_ = 1.0f;
    RenderSize lastRender_{};
    RenderScaleSource lastSource_ = RenderScaleSource::kNone;
    RenderScalePreset syncedPreset_ = RenderScalePreset::kNativeAA;
    bool hasPendingApply_ = false;
    float pendingScale_ = 1.0f;
    RenderScaleSource pendingSource_ = RenderScaleSource::kNone;
    bool echoSuppressActive_ = false;
    float echoExpectedScale_ = 1.0f;
};

} // namespace edpe
