#pragma once

#include <cstdint>

namespace edpe {

inline constexpr uint32_t kIdleThresholdDiagnosticFrames = 120u;
inline constexpr uint32_t kIdleThresholdUiAuxFrames = 300u;
inline constexpr uint32_t kIdleThresholdMapOnlyFrames = 450u;

// Lightweight per-resource idle frame tracker for lazy VRAM release.
// Intended to be ticked strictly on the immediate D3D11 context thread once per frame.
class IdleResourceSlot {
public:
    explicit constexpr IdleResourceSlot(uint32_t maxIdleFrames = kIdleThresholdUiAuxFrames) noexcept
        : maxIdleFrames_(maxIdleFrames) {}

    constexpr void markUsed() noexcept {
        idleFrames_ = 0u;
    }

    // Increments the idle counter when isResident is true.
    // Returns true on the frame the counter reaches maxIdleFrames_ (and resets the counter).
    constexpr bool tickAndShouldRelease(bool isResident = true) noexcept {
        if (!isResident) {
            idleFrames_ = 0u;
            return false;
        }
        if (maxIdleFrames_ == 0u) {
            return false;
        }
        ++idleFrames_;
        if (idleFrames_ >= maxIdleFrames_) {
            idleFrames_ = 0u;
            return true;
        }
        return false;
    }

    constexpr void reset() noexcept {
        idleFrames_ = 0u;
    }

    constexpr uint32_t idleFrames() const noexcept {
        return idleFrames_;
    }

    constexpr uint32_t maxIdleFrames() const noexcept {
        return maxIdleFrames_;
    }

    constexpr void setMaxIdleFrames(uint32_t maxIdleFrames) noexcept {
        maxIdleFrames_ = maxIdleFrames;
        if (maxIdleFrames_ == 0u || idleFrames_ >= maxIdleFrames_) {
            idleFrames_ = 0u;
        }
    }

private:
    uint32_t idleFrames_ = 0u;
    uint32_t maxIdleFrames_ = kIdleThresholdUiAuxFrames;
};

} // namespace edpe
