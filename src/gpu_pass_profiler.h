#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>

namespace edpe {

enum class Gpu01Bucket : uint8_t {
    DirShadow = 0,     // Pass 06: 3-cascade directional shadow atlas (3:1 depth-only)
    SpotShadow,        // Local spot-shadow atlas (depth-only, non-main DSV)
    ShadowFilter,      // Pass 07-08: shadow filtering compute (3:1 R16G16B16A16 / R16G16 UAV)
    GBuffer,           // Pass 09-10: 3-4 MRT full-scene geometry pass
    Ssao,              // Pass 14-16: SSAO & linear-depth downsample compute
    DeferredLight,     // Pass 23-24: full-scene HDR deferred lighting (RTV or CS)
    Bloom,             // Pass 36-45: half-res and smaller HDR Kawase bloom pyramid
    EnvProbeRadar,     // Pass 25-26 (512x512 radar) & Pass 28-29 (1024x1024 env probe)
    Tonemap,           // Pass 52-53: full-scene/swapchain LDR tonemap & blit
    OtherCompute,      // Other Dispatch / DispatchIndirect calls
    OtherRaster,       // Other raster passes (transparencies, decals, canopy, HUD, UI)
    Count
};

enum class Gpu01PassKind : uint8_t {
    None = 0,
    Rtv = 1,
    Dsv = 2,
    Cs = 3
};

struct SceneSize2D {
    uint32_t width = 0u;
    uint32_t height = 0u;

    constexpr bool operator==(const SceneSize2D& o) const noexcept {
        return width == o.width && height == o.height;
    }
};

constexpr SceneSize2D resolveEffectiveSceneSize(
    uint32_t observedW, uint32_t observedH,
    uint32_t snapshotW, uint32_t snapshotH,
    uint32_t swapW, uint32_t swapH) noexcept {
    if (observedW > 0u && observedH > 0u &&
        (swapW == 0u || swapH == 0u || (observedW <= swapW && observedH <= swapH))) {
        return {observedW, observedH};
    }
    if (snapshotW > 0u && snapshotH > 0u &&
        (swapW == 0u || swapH == 0u || (snapshotW <= swapW && snapshotH <= swapH))) {
        return {snapshotW, snapshotH};
    }
    return {swapW, swapH};
}

struct Gpu01PassSignature {
    Gpu01PassKind kind = Gpu01PassKind::None;
    uint8_t rtvCount = 0u;
    uint16_t width = 0u;
    uint16_t height = 0u;
    uint16_t format = 0u; // DXGI_FORMAT numeric value

    constexpr bool operator==(const Gpu01PassSignature& o) const noexcept {
        return kind == o.kind && rtvCount == o.rtvCount &&
               width == o.width && height == o.height && format == o.format;
    }
};

namespace detail {

// Standard DXGI_FORMAT integer values (kept header-pure without requiring dxgiformat.h).
constexpr uint16_t kFmtR16G16B16A16Float = 10u;
constexpr uint16_t kFmtR16G16B16A16Unorm = 11u;
constexpr uint16_t kFmtD32FloatS8X24Uint = 20u;
constexpr uint16_t kFmtR32G8X24Typeless = 19u;
constexpr uint16_t kFmtR10G10B10A2Unorm = 24u;
constexpr uint16_t kFmtR11G11B10Float = 26u;
constexpr uint16_t kFmtR8G8B8A8Unorm = 28u;
constexpr uint16_t kFmtR8G8B8A8UnormSrgb = 29u;
constexpr uint16_t kFmtR16G16Float = 34u;
constexpr uint16_t kFmtR16G16Unorm = 35u;
constexpr uint16_t kFmtR32Typeless = 39u;
constexpr uint16_t kFmtD32Float = 40u;
constexpr uint16_t kFmtR32Float = 41u;
constexpr uint16_t kFmtR24G8Typeless = 44u;
constexpr uint16_t kFmtD24UnormS8Uint = 45u;
constexpr uint16_t kFmtR16Typeless = 53u;
constexpr uint16_t kFmtR16Float = 54u;
constexpr uint16_t kFmtD16Unorm = 55u;
constexpr uint16_t kFmtR8Typeless = 60u;
constexpr uint16_t kFmtR8Unorm = 61u;
constexpr uint16_t kFmtB8G8R8A8Unorm = 87u;
constexpr uint16_t kFmtB8G8R8A8UnormSrgb = 91u;

constexpr bool isHdrColorFormat(uint16_t fmt) noexcept {
    return fmt == kFmtR11G11B10Float || fmt == kFmtR16G16B16A16Float;
}

constexpr bool isLdrColorFormat(uint16_t fmt) noexcept {
    return fmt == kFmtR8G8B8A8Unorm || fmt == kFmtR8G8B8A8UnormSrgb ||
           fmt == kFmtR10G10B10A2Unorm || fmt == kFmtB8G8R8A8Unorm ||
           fmt == kFmtB8G8R8A8UnormSrgb;
}

constexpr bool isShadowFilterFormat(uint16_t fmt) noexcept {
    return fmt == kFmtR16G16B16A16Unorm || fmt == kFmtR16G16B16A16Float ||
           fmt == kFmtR16G16Unorm || fmt == kFmtR16G16Float;
}

constexpr bool isMainSceneDepthFormat(uint16_t fmt) noexcept {
    return fmt == kFmtD32FloatS8X24Uint || fmt == kFmtR32G8X24Typeless;
}

constexpr bool isShadowDepthFormat(uint16_t fmt) noexcept {
    return fmt == kFmtD16Unorm || fmt == kFmtR16Typeless ||
           fmt == kFmtD24UnormS8Uint || fmt == kFmtR24G8Typeless ||
           fmt == kFmtD32Float || fmt == kFmtR32Typeless;
}

constexpr bool matchesSceneSize(uint32_t w, uint32_t h, uint32_t sceneW, uint32_t sceneH) noexcept {
    return sceneW > 0u && sceneH > 0u && w == sceneW && h == sceneH;
}

} // namespace detail

inline Gpu01Bucket classifyRasterPass(
    uint32_t rtvCount,
    uint32_t rtv0W, uint32_t rtv0H, uint16_t rtv0Fmt,
    bool hasDsv,
    uint32_t dsvW, uint32_t dsvH, uint16_t dsvFmt,
    uint32_t sceneW, uint32_t sceneH,
    uint32_t swapW, uint32_t swapH) noexcept {
    // 1. Depth-only passes (Pass 06 directional shadows, local spot shadows).
    if (rtvCount == 0u && hasDsv) {
        if (dsvH >= 512u && dsvW == dsvH * 3u && detail::isShadowDepthFormat(dsvFmt)) {
            return Gpu01Bucket::DirShadow;
        }
        const bool isMainSceneDsv =
            detail::matchesSceneSize(dsvW, dsvH, sceneW, sceneH) &&
            detail::isMainSceneDepthFormat(dsvFmt);
        if (!isMainSceneDsv && dsvW >= 256u && dsvH >= 256u &&
            detail::isShadowDepthFormat(dsvFmt)) {
            return Gpu01Bucket::SpotShadow;
        }
        return Gpu01Bucket::OtherRaster;
    }

    if (rtvCount == 0u) {
        return Gpu01Bucket::OtherRaster;
    }

    // 2. Pass 25-26 Cockpit Radar (512x512) & Pass 28-29 Environment Probe (1024x1024 HDR).
    if (rtv0W == 512u && rtv0H == 512u &&
        (rtv0Fmt == detail::kFmtR32Float || rtv0Fmt == detail::kFmtR8Unorm ||
         rtv0Fmt == detail::kFmtR8G8B8A8UnormSrgb || rtv0Fmt == detail::kFmtR8G8B8A8Unorm)) {
        return Gpu01Bucket::EnvProbeRadar;
    }
    if (rtv0W == 1024u && rtv0H == 1024u && detail::isHdrColorFormat(rtv0Fmt)) {
        return Gpu01Bucket::EnvProbeRadar;
    }

    // 3. Pass 09-10 G-Buffer (3-4 MRT at scene resolution).
    if (rtvCount >= 3u && detail::matchesSceneSize(rtv0W, rtv0H, sceneW, sceneH)) {
        return Gpu01Bucket::GBuffer;
    }

    // 4. Pass 36-45 Bloom pyramid (single HDR RTV at <= half scene res, non-square).
    if (rtvCount == 1u && !hasDsv && detail::isHdrColorFormat(rtv0Fmt) &&
        sceneW >= 320u && sceneH >= 180u &&
        rtv0W >= 40u && rtv0H >= 24u &&
        rtv0W <= (sceneW / 2u + 2u) && rtv0H <= (sceneH / 2u + 2u) &&
        rtv0W != rtv0H) {
        return Gpu01Bucket::Bloom;
    }

    // 5. Pass 23-24 Deferred Lighting (1-2 HDR RTVs at full scene resolution).
    if ((rtvCount == 1u || rtvCount == 2u) && detail::isHdrColorFormat(rtv0Fmt) &&
        detail::matchesSceneSize(rtv0W, rtv0H, sceneW, sceneH)) {
        return Gpu01Bucket::DeferredLight;
    }

    // 6. Pass 52-53 Tonemap / Backbuffer Blit (single LDR RTV at scene or swapchain res).
    if (rtvCount == 1u && detail::isLdrColorFormat(rtv0Fmt) &&
        (detail::matchesSceneSize(rtv0W, rtv0H, sceneW, sceneH) ||
         detail::matchesSceneSize(rtv0W, rtv0H, swapW, swapH))) {
        return Gpu01Bucket::Tonemap;
    }

    return Gpu01Bucket::OtherRaster;
}

inline Gpu01Bucket classifyComputePass(
    uint32_t uav0W, uint32_t uav0H, uint16_t uav0Fmt,
    uint32_t sceneW, uint32_t sceneH) noexcept {
    if (uav0W == 0u || uav0H == 0u) {
        return Gpu01Bucket::OtherCompute;
    }

    // 1. Pass 07-08 Shadow Filtering Compute (3:1 aspect, e.g. 1536x512 R16G16B16A16_UNORM).
    if (uav0H >= 256u && uav0W == uav0H * 3u && detail::isShadowFilterFormat(uav0Fmt)) {
        return Gpu01Bucket::ShadowFilter;
    }

    // 2. Pass 14-16 SSAO Compute (R8_UNORM <= 1/2 scene res, or R32_FLOAT <= 1/4 scene res).
    if (sceneW >= 320u && sceneH >= 180u) {
        if ((uav0Fmt == detail::kFmtR8Unorm || uav0Fmt == detail::kFmtR8Typeless) &&
            uav0W >= 64u && uav0H >= 36u &&
            uav0W <= (sceneW / 2u + 2u) && uav0H <= (sceneH / 2u + 2u)) {
            return Gpu01Bucket::Ssao;
        }
        if (uav0Fmt == detail::kFmtR32Float &&
            uav0W >= 64u && uav0H >= 36u &&
            uav0W <= (sceneW / 4u + 2u) && uav0H <= (sceneH / 4u + 2u)) {
            return Gpu01Bucket::Ssao;
        }
    }

    // 3. Full-scene HDR lighting compute (R11G11B10_FLOAT / R16_FLOAT / R16G16B16A16_FLOAT).
    if (detail::matchesSceneSize(uav0W, uav0H, sceneW, sceneH) &&
        (detail::isHdrColorFormat(uav0Fmt) || uav0Fmt == detail::kFmtR16Float)) {
        return Gpu01Bucket::DeferredLight;
    }

    // 4. Compute Bloom pyramid (<= half-scene HDR, non-square).
    if (detail::isHdrColorFormat(uav0Fmt) &&
        sceneW >= 320u && sceneH >= 180u &&
        uav0W >= 40u && uav0H >= 24u &&
        uav0W <= (sceneW / 2u + 2u) && uav0H <= (sceneH / 2u + 2u) &&
        uav0W != uav0H) {
        return Gpu01Bucket::Bloom;
    }

    // 5. Pass 29 Environment Probe cubemap convolution (1024x1024 or 512x512 HDR).
    if ((uav0W == 1024u && uav0H == 1024u) || (uav0W == 512u && uav0H == 512u)) {
        if (detail::isHdrColorFormat(uav0Fmt)) {
            return Gpu01Bucket::EnvProbeRadar;
        }
    }

    return Gpu01Bucket::OtherCompute;
}

struct Gpu01TopSignatureEntry {
    Gpu01PassSignature sig{};
    double avgMs = 0.0;
    double avgSpans = 0.0;
};

struct Gpu01ShaderKey {
    Gpu01Bucket bucket = Gpu01Bucket::OtherRaster;
    Gpu01PassKind kind = Gpu01PassKind::None;
    uint64_t hash = 0u;
    Gpu01PassSignature sig{};

    constexpr bool operator==(const Gpu01ShaderKey& o) const noexcept {
        return bucket == o.bucket && kind == o.kind && hash == o.hash && sig == o.sig;
    }
};

struct Gpu01TopShaderEntry {
    Gpu01ShaderKey key{};
    double avgMs = 0.0;
    double avgSpans = 0.0;
};

constexpr bool shouldTrackGpu01RasterShader(
    Gpu01Bucket bucket, const Gpu01PassSignature& sig) noexcept {
    if (bucket == Gpu01Bucket::DeferredLight) {
        return true;
    }
    return bucket == Gpu01Bucket::OtherRaster &&
           sig.kind == Gpu01PassKind::Rtv &&
           detail::isHdrColorFormat(sig.format);
}

constexpr bool shouldTrackGpu01ShaderBucket(Gpu01Bucket bucket) noexcept {
    return bucket == Gpu01Bucket::DeferredLight ||
           bucket == Gpu01Bucket::Ssao ||
           bucket == Gpu01Bucket::OtherCompute;
}

constexpr bool shouldTrackGpu01Shader(
    Gpu01Bucket bucket, const Gpu01PassSignature& sig) noexcept {
    if (sig.kind == Gpu01PassKind::Cs) {
        return shouldTrackGpu01ShaderBucket(bucket);
    }
    if (sig.kind == Gpu01PassKind::Rtv || sig.kind == Gpu01PassKind::Dsv) {
        return shouldTrackGpu01RasterShader(bucket, sig);
    }
    return false;
}

struct Gpu01WindowSummary {
    static constexpr size_t kBucketCount = static_cast<size_t>(Gpu01Bucket::Count);
    static constexpr size_t kTopCount = 6u;
    static constexpr size_t kTopShaderCount = 16u;

    uint32_t sampleFrames = 0u;
    double frameTotalMs = 0.0;
    double avgSpansPerFrame = 0.0;
    double avgDroppedSpansPerFrame = 0.0;
    std::array<double, kBucketCount> bucketMs{};
    std::array<Gpu01TopSignatureEntry, kTopCount> topSigs{};
    size_t topSigCount = 0u;
    std::array<Gpu01TopShaderEntry, kTopShaderCount> topShaders{};
    size_t topShaderCount = 0u;
};

// Pure-C++ window aggregator for GPU-01 per-pass hardware timestamp spans.
class Gpu01WindowAggregator {
public:
    static constexpr size_t kBucketCount = static_cast<size_t>(Gpu01Bucket::Count);
    static constexpr size_t kMaxSignatures = 48u;
    static constexpr size_t kMaxShaders = 384u;

    struct SigAccum {
        Gpu01PassSignature sig{};
        double sumMs = 0.0;
        uint64_t spans = 0u;
    };

    struct ShaderAccum {
        Gpu01ShaderKey key{};
        double sumMs = 0.0;
        uint64_t spans = 0u;
    };

    void reset() noexcept {
        sampleFrames_ = 0u;
        frameTotalSumMs_ = 0.0;
        totalSpans_ = 0u;
        totalDroppedSpans_ = 0u;
        bucketSumMs_.fill(0.0);
        sigCount_ = 0u;
        sigs_.fill({});
        shaderCount_ = 0u;
        shaders_.fill({});
    }

    void beginFrameSample(double frameTotalMs, uint32_t spanCount, uint32_t droppedSpans = 0u) noexcept {
        ++sampleFrames_;
        frameTotalSumMs_ += frameTotalMs;
        totalSpans_ += spanCount;
        totalDroppedSpans_ += droppedSpans;
    }

    void addSpan(Gpu01Bucket bucket, const Gpu01PassSignature& sig, double ms,
                 uint64_t shaderHash = 0u) noexcept {
        const size_t bi = static_cast<size_t>(bucket);
        if (bi < kBucketCount) {
            bucketSumMs_[bi] += ms;
        }
        if (sig.kind != Gpu01PassKind::None) {
            bool foundSig = false;
            for (size_t i = 0; i < sigCount_; ++i) {
                if (sigs_[i].sig == sig) {
                    sigs_[i].sumMs += ms;
                    ++sigs_[i].spans;
                    foundSig = true;
                    break;
                }
            }
            if (!foundSig && sigCount_ < kMaxSignatures) {
                sigs_[sigCount_++] = {sig, ms, 1u};
            }
        }
        if (shaderHash != 0u && sig.kind != Gpu01PassKind::None &&
            shouldTrackGpu01Shader(bucket, sig)) {
            const Gpu01ShaderKey key{bucket, sig.kind, shaderHash, sig};
            bool foundShader = false;
            for (size_t i = 0; i < shaderCount_; ++i) {
                if (shaders_[i].key == key) {
                    shaders_[i].sumMs += ms;
                    ++shaders_[i].spans;
                    foundShader = true;
                    break;
                }
            }
            if (!foundShader && shaderCount_ < kMaxShaders) {
                shaders_[shaderCount_++] = {key, ms, 1u};
            }
        }
    }

    uint32_t sampleFrames() const noexcept { return sampleFrames_; }

    Gpu01WindowSummary takeSummary() noexcept {
        Gpu01WindowSummary out{};
        out.sampleFrames = sampleFrames_;
        if (sampleFrames_ > 0u) {
            const double inv = 1.0 / static_cast<double>(sampleFrames_);
            out.frameTotalMs = frameTotalSumMs_ * inv;
            out.avgSpansPerFrame = static_cast<double>(totalSpans_) * inv;
            out.avgDroppedSpansPerFrame = static_cast<double>(totalDroppedSpans_) * inv;
            for (size_t i = 0; i < kBucketCount; ++i) {
                out.bucketMs[i] = bucketSumMs_[i] * inv;
            }
            // Select top-K heaviest signatures by sumMs.
            std::array<size_t, kMaxSignatures> order{};
            for (size_t i = 0; i < sigCount_; ++i) order[i] = i;
            const size_t k = std::min(sigCount_, Gpu01WindowSummary::kTopCount);
            std::partial_sort(
                order.begin(),
                order.begin() + static_cast<std::ptrdiff_t>(k),
                order.begin() + static_cast<std::ptrdiff_t>(sigCount_),
                [&](size_t a, size_t b) { return sigs_[a].sumMs > sigs_[b].sumMs; });
            out.topSigCount = k;
            for (size_t i = 0; i < k; ++i) {
                const auto& entry = sigs_[order[i]];
                out.topSigs[i] = {
                    entry.sig,
                    entry.sumMs * inv,
                    static_cast<double>(entry.spans) * inv
                };
            }
            // Select top-K heaviest target-bucket shaders by sumMs.
            std::array<size_t, kMaxShaders> shOrder{};
            for (size_t i = 0; i < shaderCount_; ++i) shOrder[i] = i;
            const size_t sk = std::min(shaderCount_, Gpu01WindowSummary::kTopShaderCount);
            std::partial_sort(
                shOrder.begin(),
                shOrder.begin() + static_cast<std::ptrdiff_t>(sk),
                shOrder.begin() + static_cast<std::ptrdiff_t>(shaderCount_),
                [&](size_t a, size_t b) { return shaders_[a].sumMs > shaders_[b].sumMs; });
            out.topShaderCount = sk;
            for (size_t i = 0; i < sk; ++i) {
                const auto& entry = shaders_[shOrder[i]];
                out.topShaders[i] = {
                    entry.key,
                    entry.sumMs * inv,
                    static_cast<double>(entry.spans) * inv
                };
            }
        }
        reset();
        return out;
    }

private:
    uint32_t sampleFrames_ = 0u;
    double frameTotalSumMs_ = 0.0;
    uint64_t totalSpans_ = 0u;
    uint64_t totalDroppedSpans_ = 0u;
    std::array<double, kBucketCount> bucketSumMs_{};
    std::array<SigAccum, kMaxSignatures> sigs_{};
    size_t sigCount_ = 0u;
    std::array<ShaderAccum, kMaxShaders> shaders_{};
    size_t shaderCount_ = 0u;
};

// GPU-09: Sub-sampling gate for GPU timestamp timers.
// DEV=1 benchmark mode always samples at full 1/1 rate; always-on overlay metrics
// sample 1-in-16 frames ((frameSeq & 15u) == 0u).
inline constexpr bool shouldSampleGpuTimersThisFrame(
    uint64_t frameSeq,
    bool devBenchmarkMode,
    bool overlayMetricsActive) noexcept {
    if (devBenchmarkMode) return true;
    if (!overlayMetricsActive) return false;
    return (frameSeq & 15u) == 0u;
}

inline constexpr uint8_t kGpuTimerConsumerPass  = 1u << 0;
inline constexpr uint8_t kGpuTimerConsumerGpu01 = 1u << 1;
inline constexpr uint8_t kGpuTimerConsumerGpu05 = 1u << 2;

enum class DisjointPollState : uint8_t {
    kPending = 0,
    kValid = 1,
    kDisjoint = 2,
};

// Pure-C++ ring state machine coordinating multiple GPU timestamp consumers over a
// single per-frame D3D11_QUERY_TIMESTAMP_DISJOINT clock domain (GPU-09).
template <uint32_t kRingSize = 4u>
class DisjointClockRing {
public:
    static_assert(kRingSize >= 2u, "DisjointClockRing requires at least 2 slots");

    struct Slot {
        uint64_t token = 0u;
        uint8_t consumerMask = 0u;
        bool open = false;
        bool submitted = false;
        bool resolved = false;
        bool disjoint = false;
        uint64_t frequency = 0u;
    };

    void reset() noexcept {
        for (auto& s : slots_) {
            s = {};
        }
        openSlot_ = 0u;
        writeIdx_ = 0u;
        readIdx_ = 0u;
        inFlight_ = 0u;
        hasOpen_ = false;
        nextToken_ = 1u;
    }

    bool hasOpenFrame() const noexcept { return hasOpen_; }
    uint32_t inFlightCount() const noexcept { return inFlight_; }
    uint32_t openSlotIndex() const noexcept { return openSlot_; }

    // Opens a shared disjoint slot (setting outNeedBeginQuery=true only for the first
    // consumer this frame) or joins the already-open frame slot.
    bool ensureOpen(uint8_t consumerBit, uint32_t& outSlotIdx, uint64_t& outToken,
                    bool& outNeedBeginQuery) noexcept {
        outNeedBeginQuery = false;
        if (consumerBit == 0u) return false;
        if (hasOpen_) {
            auto& slot = slots_[openSlot_];
            slot.consumerMask = static_cast<uint8_t>(slot.consumerMask | consumerBit);
            outSlotIdx = openSlot_;
            outToken = slot.token;
            return true;
        }
        if (inFlight_ >= kRingSize) {
            return false;
        }
        auto& slot = slots_[writeIdx_];
        if (slot.submitted || slot.open || slot.consumerMask != 0u) {
            return false;
        }
        slot = {};
        slot.token = nextToken_++;
        if (slot.token == 0u) slot.token = nextToken_++;
        slot.consumerMask = consumerBit;
        slot.open = true;
        openSlot_ = writeIdx_;
        hasOpen_ = true;
        outSlotIdx = openSlot_;
        outToken = slot.token;
        outNeedBeginQuery = true;
        return true;
    }

    // Closes the open frame slot; returns true if the caller must call End(disjoint[outSlotIdx]).
    bool closeFrame(uint32_t& outSlotIdx) noexcept {
        if (!hasOpen_) return false;
        auto& slot = slots_[openSlot_];
        slot.open = false;
        slot.submitted = true;
        outSlotIdx = openSlot_;
        hasOpen_ = false;
        writeIdx_ = (writeIdx_ + 1u) % kRingSize;
        ++inFlight_;
        return true;
    }

    // Finds the oldest submitted slot whose D3D11_QUERY_TIMESTAMP_DISJOINT result is pending.
    bool peekPendingResolve(uint32_t& outSlotIdx) const noexcept {
        for (uint32_t i = 0u; i < inFlight_; ++i) {
            const uint32_t idx = (readIdx_ + i) % kRingSize;
            const auto& slot = slots_[idx];
            if (slot.submitted && !slot.resolved) {
                outSlotIdx = idx;
                return true;
            }
        }
        return false;
    }

    void markResolved(uint32_t slotIdx, bool isDisjoint, uint64_t frequency) noexcept {
        if (slotIdx >= kRingSize) return;
        auto& slot = slots_[slotIdx];
        if (!slot.submitted) return;
        slot.resolved = true;
        slot.disjoint = isDisjoint || (frequency == 0u);
        slot.frequency = slot.disjoint ? 0u : frequency;
        retireReady();
    }

    DisjointPollState querySlot(uint32_t slotIdx, uint64_t expectedToken,
                                uint64_t& outFrequency) const noexcept {
        outFrequency = 0u;
        if (slotIdx >= kRingSize || expectedToken == 0u) return DisjointPollState::kDisjoint;
        const auto& slot = slots_[slotIdx];
        if (slot.token != expectedToken) return DisjointPollState::kDisjoint;
        if (!slot.resolved) return DisjointPollState::kPending;
        if (slot.disjoint || slot.frequency == 0u) return DisjointPollState::kDisjoint;
        outFrequency = slot.frequency;
        return DisjointPollState::kValid;
    }

    void releaseConsumer(uint32_t slotIdx, uint64_t expectedToken, uint8_t consumerBit) noexcept {
        if (slotIdx < kRingSize && expectedToken != 0u && slots_[slotIdx].token == expectedToken) {
            slots_[slotIdx].consumerMask = static_cast<uint8_t>(slots_[slotIdx].consumerMask & ~consumerBit);
            retireReady();
        }
    }

    void releaseAllForConsumer(uint8_t consumerBit) noexcept {
        for (auto& slot : slots_) {
            slot.consumerMask = static_cast<uint8_t>(slot.consumerMask & ~consumerBit);
        }
        retireReady();
    }

private:
    void retireReady() noexcept {
        while (inFlight_ > 0u) {
            auto& slot = slots_[readIdx_];
            if (!slot.submitted || !slot.resolved || slot.consumerMask != 0u) {
                break;
            }
            slot = {};
            readIdx_ = (readIdx_ + 1u) % kRingSize;
            --inFlight_;
        }
    }

    std::array<Slot, kRingSize> slots_{};
    uint32_t openSlot_ = 0u;
    uint32_t writeIdx_ = 0u;
    uint32_t readIdx_ = 0u;
    uint32_t inFlight_ = 0u;
    bool hasOpen_ = false;
    uint64_t nextToken_ = 1u;
};

} // namespace edpe
