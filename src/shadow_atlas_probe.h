#pragma once

#include "idle_resource_slot.h"
#include "station_opt_core.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <unordered_set>

namespace edpe::vis02 {

// DXGI_FORMAT & D3D11_BIND_FLAG integer constants kept header-portable so
// classification logic and unit tests compile on both Linux (g++) and Windows (MSVC).
inline constexpr uint32_t kDxgiFormatR16Typeless = 53u;
inline constexpr uint32_t kDxgiFormatD16Unorm = 55u;
inline constexpr uint32_t kBindShaderResource = 0x8u;
inline constexpr uint32_t kBindDepthStencil = 0x40u;

struct Texture2DProbeDesc {
    uint32_t width = 0u;
    uint32_t height = 0u;
    uint32_t mipLevels = 0u;
    uint32_t arraySize = 0u;
    uint32_t format = 0u;
    uint32_t sampleCount = 0u;
    uint32_t usage = 0u;
    uint32_t bindFlags = 0u;
    uint32_t miscFlags = 0u;
};

inline constexpr bool isD16DepthFormat(uint32_t format) noexcept {
    return format == kDxgiFormatR16Typeless || format == kDxgiFormatD16Unorm;
}

// Broad Stage 1 CreateTexture2D capture filter: every D16 depth-stencil texture,
// logged with isSunSize=0|1 so we can empirically check for descriptor collisions.
inline constexpr bool isProbeD16DepthTexture(const Texture2DProbeDesc& desc) noexcept {
    return isD16DepthFormat(desc.format) &&
           ((desc.bindFlags & kBindDepthStencil) != 0u);
}

// Strict Pass 06 directional sun-shadow atlas classifier: D16 depth format,
// non-MSAA (SampleDesc.Count == 1), both DEPTH_STENCIL and SHADER_RESOURCE bind
// flags, and a known Cobra sun-shadow cascade atlas size.
inline constexpr bool isSunShadowAtlasDesc(const Texture2DProbeDesc& desc) noexcept {
    constexpr uint32_t kRequiredBind = kBindDepthStencil | kBindShaderResource;
    return isD16DepthFormat(desc.format) &&
           desc.sampleCount == 1u &&
           ((desc.bindFlags & kRequiredBind) == kRequiredBind) &&
           edpe::station_opt::isSunShadowAtlasSize(desc.width, desc.height);
}

// Thread-safe read-only DEV=1 Capture Gate state for VIS-02 Stage 1.
// Never retains COM references (stores raw address tokens for one-shot logging
// and CreateTexture2D presence checks only; cleared on reset / device teardown).
class ShadowAtlasProbeState {
public:
    static constexpr size_t kMaxCreateTex2DLogs = 32u;
    static constexpr size_t kMaxSunShadowDsvLogs = 8u;
    static constexpr size_t kMaxSunShadowRsLogs = 16u;
    static constexpr size_t kMaxSunShadowCopyLogs = 8u;

    static ShadowAtlasProbeState& instance() noexcept {
        static ShadowAtlasProbeState s_instance;
        return s_instance;
    }

    // Records a D16 depth-stencil CreateTexture2D observation. Returns true if the
    // caller should emit a VIS-02 PROBE CreateTexture2D log line (capped at 32).
    bool recordCreateTexture2D(uintptr_t texPtr, const Texture2DProbeDesc& desc) {
        if (texPtr == 0u || !isProbeD16DepthTexture(desc)) {
            return false;
        }
        std::lock_guard<std::mutex> lock(mutex_);
        seenD16Textures_.insert(texPtr);
        seenD16Count_.store(seenD16Textures_.size(), std::memory_order_release);
        if (isSunShadowAtlasDesc(desc)) {
            knownSunShadowTextures_.insert(texPtr);
            knownSunShadowCount_.store(knownSunShadowTextures_.size(), std::memory_order_release);
        } else if (knownSunShadowTextures_.erase(texPtr) > 0u) {
            knownSunShadowCount_.store(knownSunShadowTextures_.size(), std::memory_order_release);
        }
        if (loggedCreateTex2D_.size() >= kMaxCreateTex2DLogs) {
            return false;
        }
        return loggedCreateTex2D_.insert(texPtr).second;
    }

    // Evicts a recycled address when a non-D16 texture is created at the same pointer.
    void forgetTexture(uintptr_t texPtr) {
        if (texPtr == 0u) return;
        if (seenD16Count_.load(std::memory_order_acquire) == 0u &&
            knownSunShadowCount_.load(std::memory_order_acquire) == 0u) {
            return;
        }
        std::lock_guard<std::mutex> lock(mutex_);
        if (seenD16Textures_.erase(texPtr) > 0u) {
            seenD16Count_.store(seenD16Textures_.size(), std::memory_order_release);
        }
        if (knownSunShadowTextures_.erase(texPtr) > 0u) {
            knownSunShadowCount_.store(knownSunShadowTextures_.size(), std::memory_order_release);
        }
    }

    // Records a kSunShadow DSV bind. Sets outSeenInCreateTex2D=true iff texPtr was
    // observed in observedCreateTexture2D, registers texPtr for Copy* tracking, and
    // returns true if the caller should emit a VIS-02 PROBE SunShadowDSV log line (cap 8).
    bool recordSunShadowDsv(uintptr_t dsvPtr, uintptr_t texPtr, bool& outSeenInCreateTex2D) {
        outSeenInCreateTex2D = false;
        if (dsvPtr == 0u) return false;
        std::lock_guard<std::mutex> lock(mutex_);
        if (texPtr != 0u) {
            outSeenInCreateTex2D = (seenD16Textures_.find(texPtr) != seenD16Textures_.end());
            knownSunShadowTextures_.insert(texPtr);
            knownSunShadowCount_.store(knownSunShadowTextures_.size(), std::memory_order_release);
        }
        if (loggedSunShadowDsvs_.size() >= kMaxSunShadowDsvLogs) {
            return false;
        }
        return loggedSunShadowDsvs_.insert(dsvPtr).second;
    }

    // Records a rasterizer state observed while kSunShadow is bound.
    // rsPtr == 0 represents D3D11 default rasterizer state (RSSetState(nullptr)).
    // Returns true if the caller should emit a VIS-02 PROBE SunShadowRS log line (cap 16).
    bool recordSunShadowRs(uintptr_t rsPtr) {
        if (loggedSunShadowRsCount_.load(std::memory_order_acquire) >= kMaxSunShadowRsLogs) {
            return false;
        }
        std::lock_guard<std::mutex> lock(mutex_);
        if (loggedSunShadowRs_.size() >= kMaxSunShadowRsLogs) {
            return false;
        }
        const bool inserted = loggedSunShadowRs_.insert(rsPtr).second;
        if (inserted) {
            loggedSunShadowRsCount_.store(loggedSunShadowRs_.size(), std::memory_order_release);
        }
        return inserted;
    }

    bool canLogMoreRs() const noexcept {
        return loggedSunShadowRsCount_.load(std::memory_order_acquire) < kMaxSunShadowRsLogs;
    }

    bool hasKnownSunShadowTextures() const noexcept {
        return knownSunShadowCount_.load(std::memory_order_acquire) > 0u;
    }

    // Returns true if either dstPtr or srcPtr is a known sun-shadow atlas texture
    // and this (dst, src, isSubresourceRegion) copy has not yet been logged (cap 8).
    bool recordSunShadowCopyIfRelevant(uintptr_t dstPtr, uintptr_t srcPtr, bool isSubresourceRegion) {
        if (knownSunShadowCount_.load(std::memory_order_acquire) == 0u) {
            return false;
        }
        if (dstPtr == 0u && srcPtr == 0u) {
            return false;
        }
        std::lock_guard<std::mutex> lock(mutex_);
        const bool touchesSun =
            (dstPtr != 0u && knownSunShadowTextures_.find(dstPtr) != knownSunShadowTextures_.end()) ||
            (srcPtr != 0u && knownSunShadowTextures_.find(srcPtr) != knownSunShadowTextures_.end());
        if (!touchesSun) {
            return false;
        }
        if (loggedSunShadowCopies_.size() >= kMaxSunShadowCopyLogs) {
            return false;
        }
        const uint64_t key = hashCopyTuple(dstPtr, srcPtr, isSubresourceRegion);
        return loggedSunShadowCopies_.insert(key).second;
    }

    // MEM-04: diagnostic staging idle tracking (120-frame threshold).
    void markDiagnosticStagingUsed() {
        std::lock_guard<std::mutex> lock(mutex_);
        stagingIdleSlot_.markUsed();
    }
    bool tickDiagnosticStagingIdle(bool isResident) {
        std::lock_guard<std::mutex> lock(mutex_);
        return stagingIdleSlot_.tickAndShouldRelease(isResident);
    }
    void resetDiagnosticStagingIdle() {
        std::lock_guard<std::mutex> lock(mutex_);
        stagingIdleSlot_.reset();
    }
    uint32_t diagnosticStagingIdleFrames() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return stagingIdleSlot_.idleFrames();
    }

    void reset() {
        std::lock_guard<std::mutex> lock(mutex_);
        seenD16Textures_.clear();
        knownSunShadowTextures_.clear();
        loggedCreateTex2D_.clear();
        loggedSunShadowDsvs_.clear();
        loggedSunShadowRs_.clear();
        loggedSunShadowCopies_.clear();
        seenD16Count_.store(0u, std::memory_order_release);
        knownSunShadowCount_.store(0u, std::memory_order_release);
        loggedSunShadowRsCount_.store(0u, std::memory_order_release);
        stagingIdleSlot_.reset();
    }

private:
    static uint64_t hashCopyTuple(uintptr_t dstPtr, uintptr_t srcPtr, bool isSubresourceRegion) noexcept {
        uint64_t h = static_cast<uint64_t>(dstPtr) * 0x9E3779B97F4A7C15ULL;
        h ^= static_cast<uint64_t>(srcPtr) + 0x9E3779B97F4A7C15ULL + (h << 6) + (h >> 2);
        h ^= static_cast<uint64_t>(isSubresourceRegion ? 1u : 0u) * 0xBF58476D1CE4E5B9ULL;
        return h;
    }

    mutable std::mutex mutex_;
    std::unordered_set<uintptr_t> seenD16Textures_;
    std::unordered_set<uintptr_t> knownSunShadowTextures_;
    std::unordered_set<uintptr_t> loggedCreateTex2D_;
    std::unordered_set<uintptr_t> loggedSunShadowDsvs_;
    std::unordered_set<uintptr_t> loggedSunShadowRs_;
    std::unordered_set<uint64_t> loggedSunShadowCopies_;
    std::atomic<size_t> seenD16Count_{0u};
    std::atomic<size_t> knownSunShadowCount_{0u};
    std::atomic<size_t> loggedSunShadowRsCount_{0u};
    edpe::IdleResourceSlot stagingIdleSlot_{edpe::kIdleThresholdDiagnosticFrames};
};

} // namespace edpe::vis02
