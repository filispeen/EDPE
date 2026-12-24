#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>

namespace edpe::gpu05 {

enum class ShadowCascadeBucket : uint8_t {
    C0 = 0,
    C1 = 1,
    C2 = 2,
    Other = 3,
    Count = 4
};

inline constexpr size_t kShadowCascadeBucketCount =
    static_cast<size_t>(ShadowCascadeBucket::Count);

namespace detail {

inline uint16_t clampU32ToU16(uint32_t v) noexcept {
    return static_cast<uint16_t>(std::min<uint32_t>(v, 65535u));
}

inline uint16_t roundFloatToU16(float v) noexcept {
    if (!std::isfinite(v) || v <= 0.0f) {
        return 0u;
    }
    if (v >= 65535.0f) {
        return 65535u;
    }
    return static_cast<uint16_t>(std::lround(v));
}

} // namespace detail

// Classifies a D3D11 viewport inside Pass 06 (kSunShadow) into C0, C1, C2, or Other.
// Pure, header-only, and safe against zero/negative/NaN/Inf dimensions.
inline ShadowCascadeBucket classifyShadowCascadeViewport(
    uint32_t atlasW,
    uint32_t atlasH,
    float topLeftX,
    float topLeftY,
    float width,
    float height) noexcept {
    if (atlasW == 0u || atlasH == 0u || atlasW > 65536u || atlasH > 65536u) {
        return ShadowCascadeBucket::Other;
    }
    if (!std::isfinite(topLeftX) || !std::isfinite(topLeftY) ||
        !std::isfinite(width) || !std::isfinite(height)) {
        return ShadowCascadeBucket::Other;
    }
    if (width < 1.0f || height < 1.0f || topLeftX < 0.0f || topLeftY < 0.0f) {
        return ShadowCascadeBucket::Other;
    }

    const float fAtlasW = static_cast<float>(atlasW);
    const float fAtlasH = static_cast<float>(atlasH);

    // Full-atlas viewport (e.g. clear/fullscreen blit) is not a single cascade.
    if (width >= fAtlasW - 1.0f && height >= fAtlasH - 1.0f) {
        return ShadowCascadeBucket::Other;
    }

    // Horizontal 3-cascade strip (e.g. 3072x1024, 6144x2048).
    if (atlasW % 3u == 0u && atlasW / 3u == atlasH) {
        const float cell = fAtlasH;
        if (width <= cell + 1.0f && height <= cell + 1.0f &&
            topLeftX < fAtlasW && topLeftY < cell) {
            const int idx = static_cast<int>(std::floor((topLeftX + 0.5f) / cell));
            if (idx == 0) return ShadowCascadeBucket::C0;
            if (idx == 1) return ShadowCascadeBucket::C1;
            if (idx == 2) return ShadowCascadeBucket::C2;
        }
        return ShadowCascadeBucket::Other;
    }

    // Square / grid layout (e.g. 3072x3072, 6144x6144 with 2x2 or 3x3 tiles).
    if (atlasW == atlasH) {
        if (width <= fAtlasW * 0.5f + 1.0f && height <= fAtlasH + 1.0f &&
            topLeftX < fAtlasW && topLeftY < fAtlasH) {
            const int64_t cols = std::max<int64_t>(1, static_cast<int64_t>(std::llround(static_cast<double>(fAtlasW) / static_cast<double>(width))));
            const int64_t col = static_cast<int64_t>(std::floor((static_cast<double>(topLeftX) + 0.5) / static_cast<double>(width)));
            const int64_t row = static_cast<int64_t>(std::floor((static_cast<double>(topLeftY) + 0.5) / static_cast<double>(height)));
            if (col >= 0 && row >= 0 && col < cols) {
                const int64_t idx = row * cols + col;
                if (idx == 0) return ShadowCascadeBucket::C0;
                if (idx == 1) return ShadowCascadeBucket::C1;
                if (idx == 2) return ShadowCascadeBucket::C2;
            }
        }
        return ShadowCascadeBucket::Other;
    }

    // 3x2 planetary cascade grid (e.g. 3072x2048 with 1024x1024 tiles, 6144x4096 with 2048x2048 tiles).
    if (atlasW % 3u == 0u && atlasH % 2u == 0u && atlasW / 3u == atlasH / 2u) {
        const float cell = fAtlasH * 0.5f;
        if (width <= cell + 1.0f && height <= cell + 1.0f &&
            topLeftX < fAtlasW && topLeftY < fAtlasH) {
            const int col = static_cast<int>(std::floor((topLeftX + 0.5f) / cell));
            const int row = static_cast<int>(std::floor((topLeftY + 0.5f) / cell));
            if (col >= 0 && col < 3 && row >= 0 && row < 2) {
                const int idx = row * 3 + col;
                if (idx == 0) return ShadowCascadeBucket::C0;
                if (idx == 1) return ShadowCascadeBucket::C1;
                if (idx == 2) return ShadowCascadeBucket::C2;
            }
        }
        return ShadowCascadeBucket::Other;
    }

    return ShadowCascadeBucket::Other;
}

struct ShadowCascadeViewportKey {
    uint16_t atlasW = 0u;
    uint16_t atlasH = 0u;
    uint16_t x = 0u;
    uint16_t y = 0u;
    uint16_t w = 0u;
    uint16_t h = 0u;

    static ShadowCascadeViewportKey fromRaw(
        uint32_t rawAtlasW,
        uint32_t rawAtlasH,
        float topLeftX,
        float topLeftY,
        float width,
        float height) noexcept {
        ShadowCascadeViewportKey k{};
        k.atlasW = detail::clampU32ToU16(rawAtlasW);
        k.atlasH = detail::clampU32ToU16(rawAtlasH);
        k.x = detail::roundFloatToU16(topLeftX);
        k.y = detail::roundFloatToU16(topLeftY);
        k.w = detail::roundFloatToU16(width);
        k.h = detail::roundFloatToU16(height);
        return k;
    }

    constexpr bool operator==(const ShadowCascadeViewportKey& o) const noexcept {
        return atlasW == o.atlasW && atlasH == o.atlasH &&
               x == o.x && y == o.y && w == o.w && h == o.h;
    }
};

struct ShadowCascadeViewportEntry {
    ShadowCascadeViewportKey key{};
    uint64_t draws = 0u;
};

struct ShadowCascadeProbeSummary {
    static constexpr size_t kMaxUniqueViewports = 16u;

    uint32_t totalFrames = 0u;
    uint32_t gpuSamples = 0u;
    uint32_t drawHooksArmedFrames = 0u;

    std::array<double, kShadowCascadeBucketCount> avgDrawsPerFrame{};
    double c2DrawSharePct = 0.0;

    std::array<double, kShadowCascadeBucketCount> avgGpuMs{};
    double c2GpuSharePct = 0.0;

    double clearsPerFrame = 0.0;
    uint64_t totalClears = 0u;
    uint64_t totalDraws = 0u;
    uint32_t lastClearFlags = 0u;
    float lastClearDepth = 0.0f;

    uint32_t texPtrChanges = 0u;
    uint32_t uniqueTexCount = 0u;

    std::array<ShadowCascadeViewportEntry, kMaxUniqueViewports> uniqueViewports{};
    size_t uniqueViewportCount = 0u;
};

// Fixed-capacity, allocation-free 300-frame window aggregator for the GPU-05
// read-only Pass 06 (kSunShadow) cascade probe.
class ShadowCascadeProbeAggregator {
public:
    static constexpr size_t kMaxUniqueViewports = ShadowCascadeProbeSummary::kMaxUniqueViewports;
    static constexpr size_t kMaxUniqueTexPtrs = 8u;

    void recordClear(uintptr_t texPtr, uint32_t clearFlags, float depth) noexcept {
        ++windowClears_;
        lastClearFlags_ = clearFlags;
        lastClearDepth_ = depth;

        if (texPtr != 0u) {
            if (lastTexPtr_ != 0u && lastTexPtr_ != texPtr) {
                ++texPtrChanges_;
            }
            lastTexPtr_ = texPtr;

            bool seen = false;
            for (size_t i = 0u; i < uniqueTexCount_; ++i) {
                if (uniqueTexPtrs_[i] == texPtr) {
                    seen = true;
                    break;
                }
            }
            if (!seen && uniqueTexCount_ < kMaxUniqueTexPtrs) {
                uniqueTexPtrs_[uniqueTexCount_++] = texPtr;
            }
        }
    }

    ShadowCascadeBucket recordDraw(
        uint32_t atlasW,
        uint32_t atlasH,
        float x,
        float y,
        float w,
        float h) noexcept {
        const ShadowCascadeBucket bucket =
            classifyShadowCascadeViewport(atlasW, atlasH, x, y, w, h);
        ++windowDraws_[static_cast<size_t>(bucket)];

        const ShadowCascadeViewportKey key =
            ShadowCascadeViewportKey::fromRaw(atlasW, atlasH, x, y, w, h);
        for (size_t i = 0u; i < uniqueViewportCount_; ++i) {
            if (uniqueViewports_[i].key == key) {
                ++uniqueViewports_[i].draws;
                return bucket;
            }
        }
        if (uniqueViewportCount_ < kMaxUniqueViewports) {
            uniqueViewports_[uniqueViewportCount_++] = ShadowCascadeViewportEntry{key, 1u};
        }
        return bucket;
    }

    void recordFrameGpuMs(
        const std::array<double, kShadowCascadeBucketCount>& cascadeMs,
        bool validSample) noexcept {
        if (!validSample) {
            return;
        }
        for (double v : cascadeMs) {
            if (!std::isfinite(v) || v < 0.0) {
                return;
            }
        }
        for (size_t i = 0u; i < kShadowCascadeBucketCount; ++i) {
            windowGpuMs_[i] += cascadeMs[i];
        }
        ++windowGpuSamples_;
    }

    void endFrame(bool drawHooksArmed) noexcept {
        ++windowFrames_;
        if (drawHooksArmed) {
            ++windowDrawHooksArmedFrames_;
        }
    }

    uint32_t frameCount() const noexcept {
        return windowFrames_;
    }

    ShadowCascadeProbeSummary takeSummary() noexcept {
        ShadowCascadeProbeSummary out{};
        out.totalFrames = windowFrames_;
        out.gpuSamples = windowGpuSamples_;
        out.drawHooksArmedFrames = windowDrawHooksArmedFrames_;
        out.totalClears = windowClears_;
        out.lastClearFlags = lastClearFlags_;
        out.lastClearDepth = lastClearDepth_;
        out.texPtrChanges = texPtrChanges_;
        out.uniqueTexCount = static_cast<uint32_t>(uniqueTexCount_);

        uint64_t sumDraws = 0u;
        for (size_t i = 0u; i < kShadowCascadeBucketCount; ++i) {
            sumDraws += windowDraws_[i];
        }
        out.totalDraws = sumDraws;

        if (windowFrames_ > 0u) {
            const double invFrames = 1.0 / static_cast<double>(windowFrames_);
            for (size_t i = 0u; i < kShadowCascadeBucketCount; ++i) {
                out.avgDrawsPerFrame[i] = static_cast<double>(windowDraws_[i]) * invFrames;
            }
            out.clearsPerFrame = static_cast<double>(windowClears_) * invFrames;
        }
        if (sumDraws > 0u) {
            out.c2DrawSharePct =
                (100.0 * static_cast<double>(windowDraws_[static_cast<size_t>(ShadowCascadeBucket::C2)])) /
                static_cast<double>(sumDraws);
        }

        if (windowGpuSamples_ > 0u) {
            const double invSamples = 1.0 / static_cast<double>(windowGpuSamples_);
            double sumGpuMs = 0.0;
            for (size_t i = 0u; i < kShadowCascadeBucketCount; ++i) {
                out.avgGpuMs[i] = windowGpuMs_[i] * invSamples;
                sumGpuMs += windowGpuMs_[i];
            }
            if (sumGpuMs > 0.0) {
                out.c2GpuSharePct =
                    (100.0 * windowGpuMs_[static_cast<size_t>(ShadowCascadeBucket::C2)]) / sumGpuMs;
            }
        }

        out.uniqueViewportCount = uniqueViewportCount_;
        for (size_t i = 0u; i < uniqueViewportCount_; ++i) {
            out.uniqueViewports[i] = uniqueViewports_[i];
        }

        clearWindow();
        return out;
    }

    void reset() noexcept {
        clearWindow();
        lastTexPtr_ = 0u;
    }

private:
    void clearWindow() noexcept {
        windowFrames_ = 0u;
        windowGpuSamples_ = 0u;
        windowDrawHooksArmedFrames_ = 0u;
        windowClears_ = 0u;
        lastClearFlags_ = 0u;
        lastClearDepth_ = 0.0f;
        texPtrChanges_ = 0u;
        uniqueTexPtrs_.fill(0u);
        uniqueTexCount_ = 0u;
        windowDraws_.fill(0u);
        windowGpuMs_.fill(0.0);
        uniqueViewports_.fill(ShadowCascadeViewportEntry{});
        uniqueViewportCount_ = 0u;
    }

    uint32_t windowFrames_ = 0u;
    uint32_t windowGpuSamples_ = 0u;
    uint32_t windowDrawHooksArmedFrames_ = 0u;
    uint64_t windowClears_ = 0u;
    uint32_t lastClearFlags_ = 0u;
    float lastClearDepth_ = 0.0f;

    uintptr_t lastTexPtr_ = 0u;
    uint32_t texPtrChanges_ = 0u;
    std::array<uintptr_t, kMaxUniqueTexPtrs> uniqueTexPtrs_{};
    size_t uniqueTexCount_ = 0u;

    std::array<uint64_t, kShadowCascadeBucketCount> windowDraws_{};
    std::array<double, kShadowCascadeBucketCount> windowGpuMs_{};

    std::array<ShadowCascadeViewportEntry, kMaxUniqueViewports> uniqueViewports_{};
    size_t uniqueViewportCount_ = 0u;
};

} // namespace edpe::gpu05
