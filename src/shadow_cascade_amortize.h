#pragma once

#include "shadow_cascade_probe.h"

#include <cmath>
#include <cstdint>

namespace edpe::gpu05 {

struct ShadowCascadeAtlasDesc {
    uint32_t width = 0u;
    uint32_t height = 0u;
    uint32_t dxgiFormat = 0u;
    uint32_t sampleCount = 0u;
    uint32_t mipLevels = 0u;
    uint32_t arraySize = 0u;
    uintptr_t texPtr = 0u;

    constexpr bool isValidHorizontalStrip() const noexcept {
        return width > 0u &&
               height > 0u &&
               width <= 16384u &&
               height <= 16384u &&
               width == 3u * height &&
               dxgiFormat != 0u &&
               sampleCount == 1u &&
               mipLevels == 1u &&
               arraySize == 1u &&
               texPtr != 0u;
    }

    constexpr bool operator==(const ShadowCascadeAtlasDesc& o) const noexcept {
        return width == o.width &&
               height == o.height &&
               dxgiFormat == o.dxgiFormat &&
               sampleCount == o.sampleCount &&
               mipLevels == o.mipLevels &&
               arraySize == o.arraySize &&
               texPtr == o.texPtr;
    }

    constexpr bool operator!=(const ShadowCascadeAtlasDesc& o) const noexcept {
        return !(*this == o);
    }
};

struct CameraMotionSample {
    bool valid = false;
    float rotDeg = 0.0f;
    float moveDist = 0.0f;
    bool sceneCut = false;
    bool teleportHold = false;
    bool originReanchor = false;
    bool cameraFallback = false;
    bool cameraReset = false;
};

enum class C2CadenceTier : uint8_t {
    Full_1of1 = 1u,
    Half_1of2 = 2u,
    Quarter_1of4 = 4u
};

enum class ClearDecision : uint8_t {
    None = 0u,
    RestoreC2FromCache = 1u
};

enum class SaveDecision : uint8_t {
    None = 0u,
    SaveC2ToCache = 1u
};

struct ShadowCascadeAmortizeConfig {
    // Cobra tightly refits Pass 06 Cascade 2's orthographic LightVP_C2 to the
    // camera frustum on every rotation or translation. Reusing a cached C2
    // tile while LightVP_C2 changes causes deferred lighting to sample stale
    // shadow depth with the new frame's matrix (terrain shadow flashing).
    // Gate amortization strictly to near-stationary camera windows plus a
    // calm settle cooldown after any motion.
    float fastRotDeg = 0.008f;
    float fastMoveDist = 0.015f;
    float slowRotDeg = 0.002f;
    float slowMoveDist = 0.003f;
    uint32_t maxStaleCameraFrames = 2u;
    uint32_t settleFramesAfterMotion = 6u;
};

struct ShadowCascadeAmortizeSummary {
    uint32_t totalFrames = 0u;
    uint32_t skippedFrames = 0u;
    uint32_t fullFrames = 0u;
    uint32_t cadenceFullFrames = 0u;
    uint32_t cadenceHalfFrames = 0u;
    uint32_t cadenceQuarterFrames = 0u;
    uint64_t c2DrawsSkipped = 0u;
    uint64_t c2DrawsRendered = 0u;
    uint32_t restores = 0u;
    uint32_t saves = 0u;
    uint32_t invalidations = 0u;
    uint32_t fallbackCount = 0u;
};

// Portable, allocation-free state machine for GPU-05 Phase 2 adaptive
// amortization of Pass 06 (kSunShadow) Cascade 2 (C2).
class ShadowCascadeAmortizeController {
public:
    explicit ShadowCascadeAmortizeController(
        const ShadowCascadeAmortizeConfig& cfg = {}) noexcept
        : config_(cfg) {}

    void setConfig(const ShadowCascadeAmortizeConfig& cfg) noexcept {
        config_ = cfg;
    }

    const ShadowCascadeAmortizeConfig& config() const noexcept {
        return config_;
    }

    void setEnabled(bool enabled) noexcept {
        if (enabled_ && !enabled) {
            invalidateCache();
        }
        enabled_ = enabled;
        if (!enabled_) {
            skipActiveThisFrame_ = false;
            restoreRequestedThisFrame_ = false;
            restoreCompletedThisFrame_ = false;
        }
    }

    bool isEnabled() const noexcept {
        return enabled_;
    }

    bool isCacheValid() const noexcept {
        return cacheValid_;
    }

    bool isSkipActiveThisFrame() const noexcept {
        return skipActiveThisFrame_ && restoreCompletedThisFrame_;
    }

    uint32_t windowFrameCount() const noexcept {
        return windowTotalFrames_;
    }

    const ShadowCascadeAtlasDesc& currentFrameAtlas() const noexcept {
        return currentFrameAtlas_;
    }

    const ShadowCascadeAtlasDesc& cachedAtlas() const noexcept {
        return cachedAtlas_;
    }

    C2CadenceTier lastTargetCadence() const noexcept {
        return targetCadenceThisFrame_;
    }

    void invalidateCache() noexcept {
        if (cacheValid_) {
            ++windowInvalidations_;
        }
        cacheValid_ = false;
        cachedAtlas_ = {};
        framesSinceFullRender_ = 0u;
    }

    void onCameraSample(const CameraMotionSample& sample) noexcept {
        lastCamera_ = sample;
        cameraSampleReceivedThisFrame_ = true;
        staleCameraFrames_ = 0u;

        const bool badMotion = !sample.valid ||
                               sample.sceneCut ||
                               sample.teleportHold ||
                               sample.originReanchor ||
                               sample.cameraFallback ||
                               sample.cameraReset ||
                               !std::isfinite(sample.rotDeg) ||
                               !std::isfinite(sample.moveDist) ||
                               sample.rotDeg < 0.0f ||
                               sample.moveDist < 0.0f;
        if (badMotion) {
            lastCameraValid_ = false;
            settleCooldownRemaining_ = config_.settleFramesAfterMotion;
            invalidateCache();
        } else {
            lastCameraValid_ = true;
            if (sample.rotDeg >= config_.fastRotDeg ||
                sample.moveDist >= config_.fastMoveDist) {
                settleCooldownRemaining_ = config_.settleFramesAfterMotion;
                invalidateCache();
            } else if (settleCooldownRemaining_ > 0u) {
                --settleCooldownRemaining_;
            }
        }
    }

    uint32_t settleCooldownRemaining() const noexcept {
        return settleCooldownRemaining_;
    }

    C2CadenceTier computeTargetCadence() const noexcept {
        if (!lastCameraValid_ ||
            staleCameraFrames_ >= config_.maxStaleCameraFrames ||
            settleCooldownRemaining_ > 0u) {
            return C2CadenceTier::Full_1of1;
        }
        if (lastCamera_.rotDeg >= config_.fastRotDeg ||
            lastCamera_.moveDist >= config_.fastMoveDist) {
            return C2CadenceTier::Full_1of1;
        }
        if (lastCamera_.rotDeg >= config_.slowRotDeg ||
            lastCamera_.moveDist >= config_.slowMoveDist) {
            return C2CadenceTier::Half_1of2;
        }
        return C2CadenceTier::Quarter_1of4;
    }

    ClearDecision onSunShadowClear(
        const ShadowCascadeAtlasDesc& atlas,
        bool clearHasDepth,
        bool drawHooksArmed,
        bool stationOptSkipping) noexcept {
        skipActiveThisFrame_ = false;
        restoreRequestedThisFrame_ = false;
        restoreCompletedThisFrame_ = false;
        saveCompletedThisFrame_ = false;
        clearSeenThisFrame_ = false;
        c2DrawsThisFrame_ = 0u;
        currentFrameAtlas_ = {};
        sunShadowSeenThisFrame_ = true;

        if (stationOptSkipping) {
            invalidateCache();
            targetCadenceThisFrame_ = C2CadenceTier::Full_1of1;
            return ClearDecision::None;
        }
        if (!enabled_) {
            targetCadenceThisFrame_ = C2CadenceTier::Full_1of1;
            return ClearDecision::None;
        }
        if (!atlas.isValidHorizontalStrip()) {
            invalidateCache();
            targetCadenceThisFrame_ = C2CadenceTier::Full_1of1;
            return ClearDecision::None;
        }
        if (cacheValid_ && atlas != cachedAtlas_) {
            invalidateCache();
        }
        if (!drawHooksArmed) {
            invalidateCache();
            targetCadenceThisFrame_ = C2CadenceTier::Full_1of1;
            return ClearDecision::None;
        }
        if (!clearHasDepth) {
            targetCadenceThisFrame_ = C2CadenceTier::Full_1of1;
            return ClearDecision::None;
        }

        const C2CadenceTier cadence = computeTargetCadence();
        targetCadenceThisFrame_ = cadence;
        currentFrameAtlas_ = atlas;
        clearSeenThisFrame_ = true;

        if (cacheValid_ &&
            atlas == cachedAtlas_ &&
            cadence != C2CadenceTier::Full_1of1 &&
            (framesSinceFullRender_ + 1u) < static_cast<uint32_t>(cadence)) {
            restoreRequestedThisFrame_ = true;
            return ClearDecision::RestoreC2FromCache;
        }

        return ClearDecision::None;
    }

    void confirmRestoreSucceeded() noexcept {
        if (!restoreRequestedThisFrame_ || !enabled_) {
            return;
        }
        skipActiveThisFrame_ = true;
        restoreCompletedThisFrame_ = true;
        ++windowRestores_;
    }

    void onRestoreFailed() noexcept {
        invalidateCache();
        skipActiveThisFrame_ = false;
        restoreRequestedThisFrame_ = false;
        restoreCompletedThisFrame_ = false;
        ++windowFallbackCount_;
    }

    bool shouldSkipDraw(ShadowCascadeBucket bucket) noexcept {
        if (bucket != ShadowCascadeBucket::C2) {
            return false;
        }
        if (skipActiveThisFrame_ && restoreCompletedThisFrame_) {
            ++windowC2DrawsSkipped_;
            return true;
        }
        ++windowC2DrawsRendered_;
        ++c2DrawsThisFrame_;
        return false;
    }

    SaveDecision onLeaveSunShadow() const noexcept {
        if (enabled_ &&
            !skipActiveThisFrame_ &&
            clearSeenThisFrame_ &&
            targetCadenceThisFrame_ != C2CadenceTier::Full_1of1 &&
            c2DrawsThisFrame_ > 0u &&
            currentFrameAtlas_.isValidHorizontalStrip() &&
            !saveCompletedThisFrame_) {
            return SaveDecision::SaveC2ToCache;
        }
        return SaveDecision::None;
    }

    void confirmSaveSucceeded(const ShadowCascadeAtlasDesc& atlas) noexcept {
        if (!enabled_ || !atlas.isValidHorizontalStrip()) {
            return;
        }
        cacheValid_ = true;
        cachedAtlas_ = atlas;
        framesSinceFullRender_ = 0u;
        saveCompletedThisFrame_ = true;
        ++windowSaves_;
    }

    void onSaveFailed() noexcept {
        invalidateCache();
        ++windowFallbackCount_;
    }

    void onFrameEnd() noexcept {
        if (sunShadowSeenThisFrame_) {
            ++windowTotalFrames_;
            if (skipActiveThisFrame_ && restoreCompletedThisFrame_) {
                ++windowSkippedFrames_;
                ++framesSinceFullRender_;
            } else {
                ++windowFullFrames_;
            }
            switch (targetCadenceThisFrame_) {
                case C2CadenceTier::Full_1of1:
                    ++windowCadenceFullFrames_;
                    break;
                case C2CadenceTier::Half_1of2:
                    ++windowCadenceHalfFrames_;
                    break;
                case C2CadenceTier::Quarter_1of4:
                    ++windowCadenceQuarterFrames_;
                    break;
            }
        }

        if (restoreRequestedThisFrame_ && !restoreCompletedThisFrame_ && !saveCompletedThisFrame_) {
            invalidateCache();
        }

        if (!cameraSampleReceivedThisFrame_) {
            ++staleCameraFrames_;
            if (staleCameraFrames_ >= config_.maxStaleCameraFrames) {
                lastCameraValid_ = false;
                settleCooldownRemaining_ = config_.settleFramesAfterMotion;
                invalidateCache();
            }
        }

        sunShadowSeenThisFrame_ = false;
        clearSeenThisFrame_ = false;
        skipActiveThisFrame_ = false;
        restoreRequestedThisFrame_ = false;
        restoreCompletedThisFrame_ = false;
        saveCompletedThisFrame_ = false;
        cameraSampleReceivedThisFrame_ = false;
        c2DrawsThisFrame_ = 0u;
        currentFrameAtlas_ = {};
        targetCadenceThisFrame_ = C2CadenceTier::Full_1of1;
    }

    ShadowCascadeAmortizeSummary takeSummary() noexcept {
        ShadowCascadeAmortizeSummary out{};
        out.totalFrames = windowTotalFrames_;
        out.skippedFrames = windowSkippedFrames_;
        out.fullFrames = windowFullFrames_;
        out.cadenceFullFrames = windowCadenceFullFrames_;
        out.cadenceHalfFrames = windowCadenceHalfFrames_;
        out.cadenceQuarterFrames = windowCadenceQuarterFrames_;
        out.c2DrawsSkipped = windowC2DrawsSkipped_;
        out.c2DrawsRendered = windowC2DrawsRendered_;
        out.restores = windowRestores_;
        out.saves = windowSaves_;
        out.invalidations = windowInvalidations_;
        out.fallbackCount = windowFallbackCount_;
        clearWindow();
        return out;
    }

    void reset() noexcept {
        clearWindow();
        cacheValid_ = false;
        cachedAtlas_ = {};
        framesSinceFullRender_ = 0u;
        lastCamera_ = {};
        lastCameraValid_ = false;
        staleCameraFrames_ = 0u;
        settleCooldownRemaining_ = 0u;

        sunShadowSeenThisFrame_ = false;
        clearSeenThisFrame_ = false;
        skipActiveThisFrame_ = false;
        restoreRequestedThisFrame_ = false;
        restoreCompletedThisFrame_ = false;
        saveCompletedThisFrame_ = false;
        cameraSampleReceivedThisFrame_ = false;
        c2DrawsThisFrame_ = 0u;
        currentFrameAtlas_ = {};
        targetCadenceThisFrame_ = C2CadenceTier::Full_1of1;
    }

private:
    void clearWindow() noexcept {
        windowTotalFrames_ = 0u;
        windowSkippedFrames_ = 0u;
        windowFullFrames_ = 0u;
        windowCadenceFullFrames_ = 0u;
        windowCadenceHalfFrames_ = 0u;
        windowCadenceQuarterFrames_ = 0u;
        windowC2DrawsSkipped_ = 0u;
        windowC2DrawsRendered_ = 0u;
        windowRestores_ = 0u;
        windowSaves_ = 0u;
        windowInvalidations_ = 0u;
        windowFallbackCount_ = 0u;
    }

    ShadowCascadeAmortizeConfig config_{};
    bool enabled_ = false;

    bool cacheValid_ = false;
    ShadowCascadeAtlasDesc cachedAtlas_{};
    uint32_t framesSinceFullRender_ = 0u;

    CameraMotionSample lastCamera_{};
    bool lastCameraValid_ = false;
    uint32_t staleCameraFrames_ = 0u;
    uint32_t settleCooldownRemaining_ = 0u;

    bool sunShadowSeenThisFrame_ = false;
    bool clearSeenThisFrame_ = false;
    bool skipActiveThisFrame_ = false;
    bool restoreRequestedThisFrame_ = false;
    bool restoreCompletedThisFrame_ = false;
    bool saveCompletedThisFrame_ = false;
    bool cameraSampleReceivedThisFrame_ = false;
    uint32_t c2DrawsThisFrame_ = 0u;
    ShadowCascadeAtlasDesc currentFrameAtlas_{};
    C2CadenceTier targetCadenceThisFrame_ = C2CadenceTier::Full_1of1;

    uint32_t windowTotalFrames_ = 0u;
    uint32_t windowSkippedFrames_ = 0u;
    uint32_t windowFullFrames_ = 0u;
    uint32_t windowCadenceFullFrames_ = 0u;
    uint32_t windowCadenceHalfFrames_ = 0u;
    uint32_t windowCadenceQuarterFrames_ = 0u;
    uint64_t windowC2DrawsSkipped_ = 0u;
    uint64_t windowC2DrawsRendered_ = 0u;
    uint32_t windowRestores_ = 0u;
    uint32_t windowSaves_ = 0u;
    uint32_t windowInvalidations_ = 0u;
    uint32_t windowFallbackCount_ = 0u;
};

} // namespace edpe::gpu05
