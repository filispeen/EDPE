#pragma once

#include "idle_resource_slot.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>

namespace edpe::mem01 {

enum class StutterCallKind : uint8_t {
    CreateVS = 0,
    CreatePS = 1,
    CreateCS = 2,
    CreateTex2D = 3,
    CreateBuffer = 4,
    MapRead = 5,
    UpdateSubresource = 6,
    CopyStaging = 7,
    Count = 8
};

inline constexpr size_t kStutterCallKindCount =
    static_cast<size_t>(StutterCallKind::Count);

inline const char* stutterCallKindName(StutterCallKind kind) noexcept {
    switch (kind) {
        case StutterCallKind::CreateVS:          return "CreateVS";
        case StutterCallKind::CreatePS:          return "CreatePS";
        case StutterCallKind::CreateCS:          return "CreateCS";
        case StutterCallKind::CreateTex2D:       return "CreateTex2D";
        case StutterCallKind::CreateBuffer:      return "CreateBuffer";
        case StutterCallKind::MapRead:           return "MapRead";
        case StutterCallKind::UpdateSubresource: return "UpdateSub";
        case StutterCallKind::CopyStaging:       return "CopyStaging";
        default:                                 return "Unknown";
    }
}

namespace d3d_flags {

inline constexpr uint32_t kUsageDefault = 0u;
inline constexpr uint32_t kUsageStaging = 3u;

inline constexpr uint32_t kBindStreamOutput    = 0x10u;
inline constexpr uint32_t kBindRenderTarget    = 0x20u;
inline constexpr uint32_t kBindDepthStencil    = 0x40u;
inline constexpr uint32_t kBindUnorderedAccess = 0x80u;

inline constexpr uint32_t kForbiddenGpu04BindMask =
    kBindStreamOutput | kBindRenderTarget | kBindDepthStencil | kBindUnorderedAccess;

inline constexpr uint32_t kMiscBufferAllowRawViews = 0x20u;
inline constexpr uint32_t kMiscBufferStructured    = 0x40u;

inline constexpr uint32_t kAllowedGpu04MiscMask =
    kMiscBufferAllowRawViews | kMiscBufferStructured;

} // namespace d3d_flags

struct SpikeKey {
    StutterCallKind kind = StutterCallKind::CreateVS;
    uint32_t dimA = 0u;       // ByteWidth (buffer/shader) or Width (texture)
    uint32_t dimB = 0u;       // 0 (buffer/shader) or Height (texture)
    uint32_t format = 0u;     // DXGI_FORMAT for textures, 0 otherwise
    uint32_t bindFlags = 0u;
    uint32_t usage = 0u;
    uint32_t miscFlags = 0u;
    bool postSwapChain = false;
    bool renderThread = false;
    bool edpeInternal = false;

    bool operator==(const SpikeKey& other) const noexcept = default;
};

struct SpikeBucket {
    SpikeKey key{};
    uint32_t count = 0u;
    double totalMs = 0.0;
    double maxMs = 0.0;
};

struct Gpu04BufferKey {
    uint32_t byteWidth = 0u;
    uint32_t bindFlags = 0u;
    uint32_t miscFlags = 0u;

    bool operator==(const Gpu04BufferKey& other) const noexcept = default;
};

struct Gpu04BufferBucket {
    Gpu04BufferKey key{};
    uint64_t totalCalls = 0u;
    uint64_t fullBufferCalls = 0u;
    uint64_t partialBoxCalls = 0u;
    uint64_t immediateCalls = 0u;
    uint64_t deferredCalls = 0u;
    uint64_t copyDstHits = 0u;
    bool createdPostSwapChain = false;
    double totalMs = 0.0;
    double maxMs = 0.0;
};

// Pure legality check for GPU-04 USAGE_DEFAULT -> USAGE_DYNAMIC promotion:
// - No forbidden BindFlags (SO, RTV, DSV, UAV).
// - MiscFlags strictly within allowlist (0, BUFFER_ALLOW_RAW_VIEWS, BUFFER_STRUCTURED, or both).
inline bool isGpu04DescriptorLegal(uint32_t bindFlags, uint32_t miscFlags) noexcept {
    return (bindFlags & d3d_flags::kForbiddenGpu04BindMask) == 0u &&
           (miscFlags & ~d3d_flags::kAllowedGpu04MiscMask) == 0u;
}

// Pure eligibility check for GPU-04 Phase 2 promotion gate (all 5 rules from roadmap §4.2).
inline bool isGpu04BucketEligible(const Gpu04BufferBucket& b) noexcept {
    return b.totalCalls > 0u &&
           b.partialBoxCalls == 0u &&
           b.deferredCalls == 0u &&
           b.copyDstHits == 0u &&
           b.createdPostSwapChain &&
           isGpu04DescriptorLegal(b.key.bindFlags, b.key.miscFlags);
}

struct StutterProbeSummary {
    static constexpr size_t kMaxTopEntries = 8u;

    uint32_t totalFrames = 0u;
    std::array<uint32_t, kStutterCallKindCount> spikeCountsByKind{};
    uint32_t totalSpikes = 0u;
    double maxSpikeMs = 0.0;
    std::array<SpikeBucket, kMaxTopEntries> topSpikes{};
    size_t topSpikeCount = 0u;

    uint64_t mapReadTotal = 0u;
    uint64_t mapReadBlockingTotal = 0u;
    uint64_t copyStagingTotal = 0u;
    uint64_t updDefaultTotal = 0u;
    uint64_t updDefaultFullTotal = 0u;

    std::array<Gpu04BufferBucket, kMaxTopEntries> topGpu04{};
    size_t topGpu04Count = 0u;

    uint32_t overflowSpikes = 0u;
    uint32_t overflowGpu04 = 0u;
    uint32_t suppressedImmediateLogs = 0u;
};

// Fixed-capacity, zero-heap-allocation telemetry aggregator for MEM-01 stutter spikes
// and GPU-04 USAGE_DEFAULT UpdateSubresource zero-collision auditing.
// External synchronization (e.g., std::mutex) is expected from the caller.
class StutterProbeAggregator {
public:
    static constexpr double kDefaultSpikeThresholdMs = 1.0;
    static constexpr size_t kMaxSpikeBuckets = 64u;
    static constexpr size_t kMaxGpu04Buckets = 64u;
    static constexpr size_t kMaxPostScDescs = 128u;
    static constexpr size_t kMaxCopyDstDescs = 128u;
    static constexpr uint32_t kDefaultImmediateLogBurst = 64u;
    static constexpr uint32_t kDefaultImmediateLogRefillPerWindow = 16u;

    explicit StutterProbeAggregator(
        double spikeThresholdMs = kDefaultSpikeThresholdMs,
        uint32_t immediateLogBurst = kDefaultImmediateLogBurst,
        uint32_t immediateLogRefillPerWindow = kDefaultImmediateLogRefillPerWindow) noexcept
        : thresholdMs_(std::isfinite(spikeThresholdMs) && spikeThresholdMs > 0.0
                           ? spikeThresholdMs
                           : kDefaultSpikeThresholdMs),
          immediateLogBurst_(immediateLogBurst),
          immediateLogRefillPerWindow_(immediateLogRefillPerWindow),
          immediateLogTokens_(immediateLogBurst) {}

    void setSpikeThresholdMs(double spikeThresholdMs) noexcept {
        if (std::isfinite(spikeThresholdMs) && spikeThresholdMs > 0.0) {
            thresholdMs_ = spikeThresholdMs;
        }
    }

    double spikeThresholdMs() const noexcept { return thresholdMs_; }

    uint32_t windowFrames() const noexcept { return windowFrames_; }

    void recordPostSwapChainBufferDesc(const Gpu04BufferKey& key) noexcept {
        if (!hasPostSwapChainDesc(key) && postScDescCount_ < kMaxPostScDescs) {
            postScDescs_[postScDescCount_++] = key;
        }
        for (size_t i = 0; i < gpu04BucketCount_; ++i) {
            if (gpu04Buckets_[i].key == key) {
                gpu04Buckets_[i].createdPostSwapChain = true;
                break;
            }
        }
    }

    // Records a call duration if >= thresholdMs_. Returns true when an immediate
    // spike log line is permitted by the anti-flood token bucket.
    bool recordCallDuration(const SpikeKey& key, double ms) noexcept {
        if (!std::isfinite(ms) || ms < thresholdMs_) {
            return false;
        }
        const size_t kindIdx = static_cast<size_t>(key.kind);
        if (kindIdx >= kStutterCallKindCount) {
            return false;
        }

        ++spikeCountsByKind_[kindIdx];
        ++totalSpikes_;
        if (ms > maxSpikeMs_) {
            maxSpikeMs_ = ms;
        }

        bool found = false;
        for (size_t i = 0; i < spikeBucketCount_; ++i) {
            if (spikeBuckets_[i].key == key) {
                ++spikeBuckets_[i].count;
                spikeBuckets_[i].totalMs += ms;
                if (ms > spikeBuckets_[i].maxMs) {
                    spikeBuckets_[i].maxMs = ms;
                }
                found = true;
                break;
            }
        }
        if (!found) {
            if (spikeBucketCount_ < kMaxSpikeBuckets) {
                SpikeBucket& b = spikeBuckets_[spikeBucketCount_++];
                b.key = key;
                b.count = 1u;
                b.totalMs = ms;
                b.maxMs = ms;
            } else {
                ++overflowSpikes_;
            }
        }

        if (immediateLogTokens_ > 0u) {
            --immediateLogTokens_;
            return true;
        }
        ++suppressedImmediateLogs_;
        return false;
    }

    bool recordMapRead(
        double ms,
        bool doNotWait,
        bool immediateCtx,
        bool edpeInternal,
        uint32_t dimA,
        uint32_t dimB,
        uint32_t format,
        bool postSwapChain = true,
        bool renderThread = true) noexcept {
        ++mapReadTotal_;
        if (!doNotWait) {
            ++mapReadBlockingTotal_;
        }

        SpikeKey key{};
        key.kind = StutterCallKind::MapRead;
        key.dimA = dimA;
        key.dimB = dimB;
        key.format = format;
        key.bindFlags = 0u;
        key.usage = d3d_flags::kUsageStaging;
        key.miscFlags = (doNotWait ? 0x1u : 0x0u) | (immediateCtx ? 0x0u : 0x2u);
        key.postSwapChain = postSwapChain;
        key.renderThread = renderThread;
        key.edpeInternal = edpeInternal;
        return recordCallDuration(key, ms);
    }

    bool recordCopyStaging(
        double ms,
        bool isSubRegion,
        bool immediateCtx,
        bool edpeInternal,
        uint32_t dimA,
        uint32_t dimB,
        uint32_t format,
        bool postSwapChain = true,
        bool renderThread = true) noexcept {
        ++copyStagingTotal_;

        SpikeKey key{};
        key.kind = StutterCallKind::CopyStaging;
        key.dimA = dimA;
        key.dimB = dimB;
        key.format = format;
        key.bindFlags = 0u;
        key.usage = d3d_flags::kUsageStaging;
        key.miscFlags = (isSubRegion ? 0x1u : 0x0u) | (immediateCtx ? 0x0u : 0x2u);
        key.postSwapChain = postSwapChain;
        key.renderThread = renderThread;
        key.edpeInternal = edpeInternal;
        return recordCallDuration(key, ms);
    }

    bool recordUpdateSubresourceDefaultBuffer(
        const Gpu04BufferKey& key,
        bool isFullBox,
        bool immediateCtx,
        double ms,
        bool edpeInternal,
        bool postSwapChain = true,
        bool renderThread = true) noexcept {
        const double validMs = (std::isfinite(ms) && ms >= 0.0) ? ms : 0.0;

        if (!edpeInternal) {
            ++updDefaultTotal_;
            if (isFullBox) {
                ++updDefaultFullTotal_;
            }

            Gpu04BufferBucket* bucket = findOrCreateGpu04Bucket(key);
            if (bucket != nullptr) {
                ++bucket->totalCalls;
                if (isFullBox) {
                    ++bucket->fullBufferCalls;
                } else {
                    ++bucket->partialBoxCalls;
                }
                if (immediateCtx) {
                    ++bucket->immediateCalls;
                } else {
                    ++bucket->deferredCalls;
                }
                bucket->totalMs += validMs;
                if (validMs > bucket->maxMs) {
                    bucket->maxMs = validMs;
                }
            }
        }

        SpikeKey spikeKey{};
        spikeKey.kind = StutterCallKind::UpdateSubresource;
        spikeKey.dimA = key.byteWidth;
        spikeKey.dimB = 0u;
        spikeKey.format = 0u;
        spikeKey.bindFlags = key.bindFlags;
        spikeKey.usage = d3d_flags::kUsageDefault;
        spikeKey.miscFlags = key.miscFlags;
        spikeKey.postSwapChain = postSwapChain;
        spikeKey.renderThread = renderThread;
        spikeKey.edpeInternal = edpeInternal;
        return recordCallDuration(spikeKey, ms);
    }

    void recordCopyDstDefaultBuffer(const Gpu04BufferKey& key) noexcept {
        if (!hasCopyDstSeenDesc(key) && copyDstDescCount_ < kMaxCopyDstDescs) {
            copyDstDescs_[copyDstDescCount_++] = key;
        }
        for (size_t i = 0; i < gpu04BucketCount_; ++i) {
            if (gpu04Buckets_[i].key == key) {
                ++gpu04Buckets_[i].copyDstHits;
                break;
            }
        }
    }

    void endFrame() noexcept {
        ++windowFrames_;
    }

    // MEM-04: diagnostic staging idle tracking (120-frame threshold).
    void markDiagnosticStagingUsed() noexcept { stagingIdleSlot_.markUsed(); }
    bool tickDiagnosticStagingIdle(bool isResident) noexcept {
        return stagingIdleSlot_.tickAndShouldRelease(isResident);
    }
    void resetDiagnosticStagingIdle() noexcept { stagingIdleSlot_.reset(); }
    uint32_t diagnosticStagingIdleFrames() const noexcept { return stagingIdleSlot_.idleFrames(); }

    // Produces a sorted top-8 summary for the completed window, resets window counters,
    // refills the immediate-log token bucket, and preserves sticky post-swapchain and
    // Copy* destination registries across windows.
    StutterProbeSummary takeSummary() noexcept {
        StutterProbeSummary out{};
        out.totalFrames = windowFrames_;
        out.spikeCountsByKind = spikeCountsByKind_;
        out.totalSpikes = totalSpikes_;
        out.maxSpikeMs = maxSpikeMs_;
        out.mapReadTotal = mapReadTotal_;
        out.mapReadBlockingTotal = mapReadBlockingTotal_;
        out.copyStagingTotal = copyStagingTotal_;
        out.updDefaultTotal = updDefaultTotal_;
        out.updDefaultFullTotal = updDefaultFullTotal_;
        out.overflowSpikes = overflowSpikes_;
        out.overflowGpu04 = overflowGpu04_;
        out.suppressedImmediateLogs = suppressedImmediateLogs_;

        if (spikeBucketCount_ > 0u) {
            std::array<SpikeBucket, kMaxSpikeBuckets> sorted = spikeBuckets_;
            out.topSpikeCount = std::min(spikeBucketCount_, StutterProbeSummary::kMaxTopEntries);
            std::partial_sort(
                sorted.begin(),
                sorted.begin() + static_cast<std::ptrdiff_t>(out.topSpikeCount),
                sorted.begin() + static_cast<std::ptrdiff_t>(spikeBucketCount_),
                [](const SpikeBucket& a, const SpikeBucket& b) noexcept {
                    if (a.totalMs != b.totalMs) return a.totalMs > b.totalMs;
                    if (a.maxMs != b.maxMs) return a.maxMs > b.maxMs;
                    return a.count > b.count;
                });
            for (size_t i = 0; i < out.topSpikeCount; ++i) {
                out.topSpikes[i] = sorted[i];
            }
        }

        if (gpu04BucketCount_ > 0u) {
            std::array<Gpu04BufferBucket, kMaxGpu04Buckets> sorted = gpu04Buckets_;
            out.topGpu04Count = std::min(gpu04BucketCount_, StutterProbeSummary::kMaxTopEntries);
            std::partial_sort(
                sorted.begin(),
                sorted.begin() + static_cast<std::ptrdiff_t>(out.topGpu04Count),
                sorted.begin() + static_cast<std::ptrdiff_t>(gpu04BucketCount_),
                [](const Gpu04BufferBucket& a, const Gpu04BufferBucket& b) noexcept {
                    if (a.totalCalls != b.totalCalls) return a.totalCalls > b.totalCalls;
                    if (a.totalMs != b.totalMs) return a.totalMs > b.totalMs;
                    return a.key.byteWidth > b.key.byteWidth;
                });
            for (size_t i = 0; i < out.topGpu04Count; ++i) {
                out.topGpu04[i] = sorted[i];
            }
        }

        resetWindow();
        if (immediateLogRefillPerWindow_ > 0u && immediateLogTokens_ < immediateLogBurst_) {
            const uint32_t room = immediateLogBurst_ - immediateLogTokens_;
            immediateLogTokens_ += std::min(room, immediateLogRefillPerWindow_);
        }
        return out;
    }

    void reset() noexcept {
        resetWindow();
        postScDescCount_ = 0u;
        copyDstDescCount_ = 0u;
        immediateLogTokens_ = immediateLogBurst_;
        stagingIdleSlot_.reset();
    }

private:
    bool hasPostSwapChainDesc(const Gpu04BufferKey& key) const noexcept {
        for (size_t i = 0; i < postScDescCount_; ++i) {
            if (postScDescs_[i] == key) {
                return true;
            }
        }
        return false;
    }

    bool hasCopyDstSeenDesc(const Gpu04BufferKey& key) const noexcept {
        for (size_t i = 0; i < copyDstDescCount_; ++i) {
            if (copyDstDescs_[i] == key) {
                return true;
            }
        }
        return false;
    }

    Gpu04BufferBucket* findOrCreateGpu04Bucket(const Gpu04BufferKey& key) noexcept {
        for (size_t i = 0; i < gpu04BucketCount_; ++i) {
            if (gpu04Buckets_[i].key == key) {
                return &gpu04Buckets_[i];
            }
        }
        if (gpu04BucketCount_ >= kMaxGpu04Buckets) {
            ++overflowGpu04_;
            return nullptr;
        }
        Gpu04BufferBucket& b = gpu04Buckets_[gpu04BucketCount_++];
        b = Gpu04BufferBucket{};
        b.key = key;
        b.createdPostSwapChain = hasPostSwapChainDesc(key);
        b.copyDstHits = hasCopyDstSeenDesc(key) ? 1u : 0u;
        return &b;
    }

    void resetWindow() noexcept {
        windowFrames_ = 0u;
        spikeCountsByKind_.fill(0u);
        totalSpikes_ = 0u;
        maxSpikeMs_ = 0.0;
        spikeBucketCount_ = 0u;
        gpu04BucketCount_ = 0u;
        mapReadTotal_ = 0u;
        mapReadBlockingTotal_ = 0u;
        copyStagingTotal_ = 0u;
        updDefaultTotal_ = 0u;
        updDefaultFullTotal_ = 0u;
        overflowSpikes_ = 0u;
        overflowGpu04_ = 0u;
        suppressedImmediateLogs_ = 0u;
    }

    double thresholdMs_ = kDefaultSpikeThresholdMs;
    uint32_t immediateLogBurst_ = kDefaultImmediateLogBurst;
    uint32_t immediateLogRefillPerWindow_ = kDefaultImmediateLogRefillPerWindow;
    uint32_t immediateLogTokens_ = kDefaultImmediateLogBurst;

    uint32_t windowFrames_ = 0u;
    std::array<uint32_t, kStutterCallKindCount> spikeCountsByKind_{};
    uint32_t totalSpikes_ = 0u;
    double maxSpikeMs_ = 0.0;

    std::array<SpikeBucket, kMaxSpikeBuckets> spikeBuckets_{};
    size_t spikeBucketCount_ = 0u;

    std::array<Gpu04BufferBucket, kMaxGpu04Buckets> gpu04Buckets_{};
    size_t gpu04BucketCount_ = 0u;

    std::array<Gpu04BufferKey, kMaxPostScDescs> postScDescs_{};
    size_t postScDescCount_ = 0u;

    std::array<Gpu04BufferKey, kMaxCopyDstDescs> copyDstDescs_{};
    size_t copyDstDescCount_ = 0u;

    uint64_t mapReadTotal_ = 0u;
    uint64_t mapReadBlockingTotal_ = 0u;
    uint64_t copyStagingTotal_ = 0u;
    uint64_t updDefaultTotal_ = 0u;
    uint64_t updDefaultFullTotal_ = 0u;

    uint32_t overflowSpikes_ = 0u;
    uint32_t overflowGpu04_ = 0u;
    uint32_t suppressedImmediateLogs_ = 0u;

    edpe::IdleResourceSlot stagingIdleSlot_{edpe::kIdleThresholdDiagnosticFrames};
};

} // namespace edpe::mem01
