#pragma once

#include "dxbc_skin_clone.h"
#include "guarded_call.h"

#include <cstdint>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#ifdef _WIN32
#include <d3d11.h>
#include <wrl/client.h>
#endif

namespace edpe {

// Number of CloneStatus enum values (Ok .. OutputLimitExceeded).
inline constexpr size_t kSkinnedCloneStatusCount =
    static_cast<size_t>(CloneStatus::OutputLimitExceeded) + 1u;
static_assert(kSkinnedCloneStatusCount == 10u,
              "Update SkinnedMotionStats::rejectByCloneStatus size to match CloneStatus enum");

// Pure CPU POD telemetry snapshot for SkinnedMotionTracker (safe to copy to UI without locks).
struct SkinnedMotionStats {
    uint64_t drawsChecked = 0u;
    uint64_t drawsClonedActive = 0u;
    uint64_t ringHits = 0u;
    uint64_t ringMisses = 0u;
    uint32_t vsSupported = 0u;
    uint32_t vsUnsupported = 0u;
    uint32_t rejectNoBytecode = 0u;
    uint32_t rejectNoSignature = 0u;
    uint32_t rejectCloneFailed = 0u;
    uint32_t rejectByCloneStatus[10]{};
    uint32_t rejectCreateVsFailed = 0u;
    uint64_t rejectStrideMismatch = 0u;
    uint64_t rejectPrevSrvMissing = 0u;
    uint64_t ringEvictions = 0u;
    uint64_t gpuBufferAllocs = 0u;
    uint64_t sharedPoolCopies = 0u;
    uint32_t maxPaletteBytes = 0u;
    uint32_t faultCount = 0u;
    bool faultTripped = false;
};

// Formats a compact single-line diagnostic summary ("EDPE: SkinnedMotion ...")
// omitting zero-valued rejection counters and naming non-zero CloneStatus entries via cloneStatusName().
std::string formatSkinnedMotionSummary(const SkinnedMotionStats& stats);

// Stable draw-identity key used to match a skinned draw's bone palette between frame N-1 and N.
struct SkinnedDrawKey {
    uint64_t vsHash = 0u;
    uint64_t vbIbHash = 0u;
    uint32_t indexCount = 0u;
    uint32_t startIndex = 0u;
    int32_t  baseVertex = 0;
    uint32_t instanceCount = 1u;
    uint32_t paletteByteWidth = 0u;
    uint32_t paletteStrideBytes = 0u;

    bool operator==(const SkinnedDrawKey& o) const noexcept {
        return vsHash == o.vsHash &&
               vbIbHash == o.vbIbHash &&
               indexCount == o.indexCount &&
               startIndex == o.startIndex &&
               baseVertex == o.baseVertex &&
               instanceCount == o.instanceCount &&
               paletteByteWidth == o.paletteByteWidth &&
               paletteStrideBytes == o.paletteStrideBytes;
    }
};

struct SkinnedDrawKeyHash {
    size_t operator()(const SkinnedDrawKey& k) const noexcept {
        uint64_t h = k.vsHash ^ (k.vbIbHash * 0x9E3779B97F4A7C15ull);
        h ^= (static_cast<uint64_t>(k.indexCount) << 32u) | k.startIndex;
        h *= 0xBF58476D1CE4E5B9ull;
        h ^= (static_cast<uint64_t>(static_cast<uint32_t>(k.baseVertex)) << 32u) | k.instanceCount;
        h ^= (static_cast<uint64_t>(k.paletteByteWidth) << 16u) ^ k.paletteStrideBytes;
        h ^= h >> 31u;
        return static_cast<size_t>(h);
    }
};

// Pure CPU, GPU-independent bounded ring-cache matching small per-draw bone palettes across consecutive frames.
class PaletteRingCache {
public:
    static constexpr uint32_t kDefaultCapacity = 512u;
    static constexpr size_t   kDefaultMaxPoolBytes = 64u * 1024u * 1024u; // 64 MiB cap

    struct MatchResult {
        bool hit = false;            // true iff frame N-1 palette is valid and matches
        uint32_t slotIndex = 0u;     // index in [0 .. capacity - 1]
        uint32_t prevBufIdx = 0u;    // ping-pong buffer index holding N-1 palette (0 or 1)
        uint32_t curBufIdx = 0u;     // ping-pong buffer index to write frame N palette into (0 or 1)
        bool evicted = false;        // true if an older slot was evicted to satisfy capacity
    };

    explicit PaletteRingCache(uint32_t capacity = kDefaultCapacity,
                              size_t maxPoolBytes = kDefaultMaxPoolBytes)
        : capacity_(capacity == 0u ? 1u : capacity),
          maxPoolBytes_(maxPoolBytes) {
        slots_.resize(capacity_);
        keyToSlot_.reserve(capacity_);
    }

    void beginFrame(uint64_t frameIndex) noexcept {
        if (hasFrame_ && (frameIndex == 0u || frameIndex < currentFrame_ || frameIndex > currentFrame_ + 2u)) {
            reset();
        }
        currentFrame_ = frameIndex;
        hasFrame_ = true;
        frameHits_ = 0u;
        frameMisses_ = 0u;
    }

    MatchResult recordAndMatch(const SkinnedDrawKey& key) {
        MatchResult res{};
        if (!hasFrame_ || key.paletteByteWidth == 0u ||
            (key.paletteStrideBytes != 48u && key.paletteStrideBytes != 64u)) {
            ++frameMisses_;
            return res;
        }
        // Reject single palettes exceeding half the pool cap (each slot holds 2 ping-pong buffers).
        if (static_cast<size_t>(key.paletteByteWidth) * 2u > maxPoolBytes_) {
            ++frameMisses_;
            return res;
        }

        const uint32_t curBuf = static_cast<uint32_t>(currentFrame_ & 1ull);
        const uint32_t prevBuf = curBuf ^ 1u;

        // 1. Existing slot match (O(1) hash lookup)
        if (const auto it = keyToSlot_.find(key); it != keyToSlot_.end()) {
            const uint32_t idx = it->second;
            auto& s = slots_[idx];
            const bool consecutive = (currentFrame_ > 0u && s.lastFrame == currentFrame_ - 1ull);
            s.lastFrame = currentFrame_;
            s.lastUseSeq = ++useSeq_;
            res.slotIndex = idx;
            res.curBufIdx = curBuf;
            res.prevBufIdx = prevBuf;
            res.hit = consecutive;
            if (res.hit) {
                ++frameHits_;
            } else {
                ++frameMisses_;
            }
            return res;
        }

        // 2. Allocate free slot or evict least-recently-used slot
        uint32_t chosen = 0u;
        if (activeSlots_ < capacity_) {
            chosen = activeSlots_;
            ++activeSlots_;
        } else {
            uint64_t oldestSeq = ~0ull;
            for (uint32_t i = 0u; i < capacity_; ++i) {
                if (slots_[i].lastUseSeq < oldestSeq) {
                    oldestSeq = slots_[i].lastUseSeq;
                    chosen = i;
                }
            }
            keyToSlot_.erase(slots_[chosen].key);
            res.evicted = true;
            ++totalEvictions_;
            if (trackedBytes_ >= static_cast<size_t>(slots_[chosen].key.paletteByteWidth) * 2u) {
                trackedBytes_ -= static_cast<size_t>(slots_[chosen].key.paletteByteWidth) * 2u;
            }
        }

        auto& s = slots_[chosen];
        s.occupied = true;
        s.key = key;
        s.lastFrame = currentFrame_;
        s.lastUseSeq = ++useSeq_;
        keyToSlot_[key] = chosen;
        trackedBytes_ += static_cast<size_t>(key.paletteByteWidth) * 2u;

        res.hit = false;
        res.slotIndex = chosen;
        res.curBufIdx = curBuf;
        res.prevBufIdx = prevBuf;
        ++frameMisses_;
        return res;
    }

    void reset() noexcept {
        for (auto& s : slots_) {
            s = Slot{};
        }
        keyToSlot_.clear();
        activeSlots_ = 0u;
        trackedBytes_ = 0u;
        frameHits_ = 0u;
        frameMisses_ = 0u;
        hasFrame_ = false;
        currentFrame_ = 0u;
    }

    uint32_t capacity() const noexcept { return capacity_; }
    uint32_t activeSlots() const noexcept { return activeSlots_; }
    size_t   trackedBytes() const noexcept { return trackedBytes_; }
    uint32_t frameHits() const noexcept { return frameHits_; }
    uint32_t frameMisses() const noexcept { return frameMisses_; }
    uint64_t totalEvictions() const noexcept { return totalEvictions_; }

private:
    struct Slot {
        bool occupied = false;
        SkinnedDrawKey key{};
        uint64_t lastFrame = 0u;
        uint64_t lastUseSeq = 0u;
    };

    uint32_t capacity_ = kDefaultCapacity;
    size_t maxPoolBytes_ = kDefaultMaxPoolBytes;
    std::vector<Slot> slots_;
    std::unordered_map<SkinnedDrawKey, uint32_t, SkinnedDrawKeyHash> keyToSlot_;
    uint32_t activeSlots_ = 0u;
    size_t trackedBytes_ = 0u;
    uint32_t frameHits_ = 0u;
    uint32_t frameMisses_ = 0u;
    uint64_t totalEvictions_ = 0u;
    uint64_t currentFrame_ = 0u;
    uint64_t useSeq_ = 0u;
    bool hasFrame_ = false;
};

// Key identifying a large shared bone-palette StructuredBuffer (e.g. Cobra's 8 MiB t38 pool).
struct SharedPoolKey {
    uintptr_t bufferId = 0u;
    uint32_t byteWidth = 0u;
    uint32_t strideBytes = 0u;
};

// Pure CPU ping-pong snapshot tracker for large shared bone-palette buffers (>= 64 KiB).
// Snapshots each shared pool at most once per frame (needsCopy == true only on the first draw
// referencing that pool in frame N), and reuses the frame N-1 snapshot across all draws in frame N.
// Supports both single-buffer WRITE_DISCARD pools (same bufferId every frame) and engine-rotated
// double/triple-buffered pools (matching byteWidth + strideBytes from frame N-1).
class SharedPalettePoolCache {
public:
    static constexpr uint32_t kDefaultCapacity = 8u;
    static constexpr uint32_t kMinSharedByteWidth = 65536u;                // 64 KiB threshold
    static constexpr size_t   kDefaultMaxPoolBytes = 64u * 1024u * 1024u;  // 64 MiB cap

    struct MatchResult {
        bool valid = false;        // true iff key passed validation and maps to a slot
        bool hit = false;          // true iff prevBufIdx holds a valid frame N-1 snapshot
        bool needsCopy = false;    // true only on the first draw in frame N for this pool
        uint32_t slotIndex = 0u;   // index in [0 .. capacity - 1]
        uint32_t prevBufIdx = 0u;  // ping-pong buffer index holding N-1 snapshot (0 or 1)
        uint32_t curBufIdx = 0u;   // ping-pong buffer index for frame N snapshot (0 or 1)
        bool evicted = false;      // true if an older slot was evicted to satisfy capacity
    };

    explicit SharedPalettePoolCache(uint32_t capacity = kDefaultCapacity,
                                    size_t maxPoolBytes = kDefaultMaxPoolBytes)
        : capacity_(capacity == 0u ? 1u : capacity),
          maxPoolBytes_(maxPoolBytes) {
        slots_.resize(capacity_);
    }

    void beginFrame(uint64_t frameIndex) noexcept {
        if (hasFrame_ && (frameIndex == 0u || frameIndex < currentFrame_ || frameIndex > currentFrame_ + 2u)) {
            reset();
        }
        currentFrame_ = frameIndex;
        hasFrame_ = true;
        frameHits_ = 0u;
        frameMisses_ = 0u;
        frameCopies_ = 0u;
    }

    MatchResult recordAndMatch(const SharedPoolKey& key) noexcept {
        MatchResult res{};
        if (!hasFrame_ || key.bufferId == 0u || key.byteWidth == 0u ||
            (key.strideBytes != 48u && key.strideBytes != 64u) ||
            (key.byteWidth % key.strideBytes) != 0u ||
            static_cast<size_t>(key.byteWidth) * 2u > maxPoolBytes_) {
            ++frameMisses_;
            return res;
        }

        const uint32_t curBuf = static_cast<uint32_t>(currentFrame_ & 1ull);
        const uint32_t prevBuf = curBuf ^ 1u;

        // 1. Active exact bufferId + geometry match (same frame or consecutive frame N-1).
        //    Stale exact-pointer slots (lastFrame < currentFrame_ - 1) are intentionally skipped
        //    here so they cannot shadow an active frame N-1 rotated pool in step 2.
        for (uint32_t i = 0u; i < capacity_; ++i) {
            auto& s = slots_[i];
            if (!s.occupied || s.lastBufferId != key.bufferId ||
                s.byteWidth != key.byteWidth || s.strideBytes != key.strideBytes) {
                continue;
            }
            const bool sameFrame = (s.lastFrame == currentFrame_);
            const bool consecutive = (currentFrame_ > 0u && s.lastFrame == currentFrame_ - 1ull);
            if (!sameFrame && !consecutive) {
                continue;
            }
            s.lastUseSeq = ++useSeq_;
            res.valid = true;
            res.slotIndex = i;
            res.curBufIdx = curBuf;
            res.prevBufIdx = prevBuf;
            if (sameFrame) {
                res.needsCopy = false;
                res.hit = s.hasValidPrev;
            } else {
                s.hasValidPrev = true;
                s.lastFrame = currentFrame_;
                res.needsCopy = true;
                res.hit = true;
                ++frameCopies_;
            }
            if (res.hit) {
                ++frameHits_;
            } else {
                ++frameMisses_;
            }
            return res;
        }

        // 2. Engine-rotated double/triple-buffered pool match: unclaimed slot from frame N-1
        //    with identical byteWidth and strideBytes.
        if (currentFrame_ > 0u) {
            for (uint32_t i = 0u; i < capacity_; ++i) {
                auto& s = slots_[i];
                if (!s.occupied || s.lastFrame != currentFrame_ - 1ull ||
                    s.byteWidth != key.byteWidth || s.strideBytes != key.strideBytes) {
                    continue;
                }
                s.lastBufferId = key.bufferId;
                s.hasValidPrev = true;
                s.lastFrame = currentFrame_;
                s.lastUseSeq = ++useSeq_;
                res.valid = true;
                res.slotIndex = i;
                res.curBufIdx = curBuf;
                res.prevBufIdx = prevBuf;
                res.needsCopy = true;
                res.hit = true;
                ++frameCopies_;
                ++frameHits_;
                return res;
            }
        }

        // 3. Stale exact bufferId + geometry reuse (e.g. first frame back after loading screen)
        //    so we reuse the already-allocated GPU slot instead of allocating a new one.
        for (uint32_t i = 0u; i < capacity_; ++i) {
            auto& s = slots_[i];
            if (!s.occupied || s.lastBufferId != key.bufferId ||
                s.byteWidth != key.byteWidth || s.strideBytes != key.strideBytes) {
                continue;
            }
            s.hasValidPrev = false;
            s.lastFrame = currentFrame_;
            s.lastUseSeq = ++useSeq_;
            res.valid = true;
            res.slotIndex = i;
            res.curBufIdx = curBuf;
            res.prevBufIdx = prevBuf;
            res.needsCopy = true;
            res.hit = false;
            ++frameCopies_;
            ++frameMisses_;
            return res;
        }

        // 3. Allocate a free slot or evict least-recently-used slot.
        uint32_t chosen = capacity_;
        for (uint32_t i = 0u; i < capacity_; ++i) {
            if (!slots_[i].occupied) {
                chosen = i;
                break;
            }
        }
        if (chosen < capacity_) {
            ++activeSlots_;
        } else {
            uint64_t oldestSeq = ~0ull;
            chosen = 0u;
            for (uint32_t i = 0u; i < capacity_; ++i) {
                if (slots_[i].lastUseSeq < oldestSeq) {
                    oldestSeq = slots_[i].lastUseSeq;
                    chosen = i;
                }
            }
            res.evicted = true;
            ++totalEvictions_;
            const size_t evictedBytes = static_cast<size_t>(slots_[chosen].byteWidth) * 2u;
            if (trackedBytes_ >= evictedBytes) {
                trackedBytes_ -= evictedBytes;
            } else {
                trackedBytes_ = 0u;
            }
        }

        auto& s = slots_[chosen];
        s.occupied = true;
        s.lastBufferId = key.bufferId;
        s.byteWidth = key.byteWidth;
        s.strideBytes = key.strideBytes;
        s.lastFrame = currentFrame_;
        s.lastUseSeq = ++useSeq_;
        s.hasValidPrev = false;
        trackedBytes_ += static_cast<size_t>(key.byteWidth) * 2u;

        res.valid = true;
        res.hit = false;
        res.needsCopy = true;
        res.slotIndex = chosen;
        res.curBufIdx = curBuf;
        res.prevBufIdx = prevBuf;
        ++frameCopies_;
        ++frameMisses_;
        return res;
    }

    // Rolls back a slot when GPU allocation fails so frame N+1 does not assume a valid snapshot exists.
    void invalidateSlot(uint32_t slotIndex) noexcept {
        if (slotIndex >= capacity_) return;
        auto& s = slots_[slotIndex];
        if (!s.occupied) return;
        const size_t bytes = static_cast<size_t>(s.byteWidth) * 2u;
        if (trackedBytes_ >= bytes) {
            trackedBytes_ -= bytes;
        } else {
            trackedBytes_ = 0u;
        }
        s = Slot{};
        if (activeSlots_ > 0u) {
            --activeSlots_;
        }
    }

    void reset() noexcept {
        for (auto& s : slots_) {
            s = Slot{};
        }
        activeSlots_ = 0u;
        trackedBytes_ = 0u;
        frameHits_ = 0u;
        frameMisses_ = 0u;
        frameCopies_ = 0u;
        hasFrame_ = false;
        currentFrame_ = 0u;
    }

    uint32_t capacity() const noexcept { return capacity_; }
    uint32_t activeSlots() const noexcept { return activeSlots_; }
    size_t   trackedBytes() const noexcept { return trackedBytes_; }
    uint32_t frameHits() const noexcept { return frameHits_; }
    uint32_t frameMisses() const noexcept { return frameMisses_; }
    uint32_t frameCopies() const noexcept { return frameCopies_; }
    uint64_t totalEvictions() const noexcept { return totalEvictions_; }

private:
    struct Slot {
        bool occupied = false;
        uintptr_t lastBufferId = 0u;
        uint32_t byteWidth = 0u;
        uint32_t strideBytes = 0u;
        uint64_t lastFrame = 0u;
        uint64_t lastUseSeq = 0u;
        bool hasValidPrev = false;
    };

    uint32_t capacity_ = kDefaultCapacity;
    size_t maxPoolBytes_ = kDefaultMaxPoolBytes;
    std::vector<Slot> slots_;
    uint32_t activeSlots_ = 0u;
    size_t trackedBytes_ = 0u;
    uint32_t frameHits_ = 0u;
    uint32_t frameMisses_ = 0u;
    uint32_t frameCopies_ = 0u;
    uint64_t totalEvictions_ = 0u;
    uint64_t currentFrame_ = 0u;
    uint64_t useSeq_ = 0u;
    bool hasFrame_ = false;
};

#ifdef _WIN32

extern FaultBudget g_skinCloneFaultBudget;

// Runtime tracker for DXBC-cloned skinned vertex shaders and previous-frame bone palettes.
// Strictly fail-open: any unsupported shader, first-frame miss, or SEH fault falls back
// transparently to the original vertex shader and residual_flow_pass.
class SkinnedMotionTracker {
public:
    static constexpr uint32_t kCurPaletteSlot        = 38u;
    static constexpr uint32_t kPrevPaletteSlot       = 108u;
    static constexpr uint64_t kSummaryIntervalFrames = 600u;
    static constexpr size_t   kMaxLoggedRejectVs     = 8u;

    struct ActiveOverride {
        bool active = false;
        ID3D11DeviceContext* context = nullptr;
        Microsoft::WRL::ComPtr<ID3D11VertexShader> originalVs;
        Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> originalPrevSrv;

        void restore() noexcept {
            if (!active || !context) return;
            context->VSSetShader(originalVs.Get(), nullptr, 0u);
            ID3D11ShaderResourceView* restoreSrv = originalPrevSrv.Get();
            context->VSSetShaderResources(kPrevPaletteSlot, 1u, &restoreSrv);
            originalVs.Reset();
            originalPrevSrv.Reset();
            context = nullptr;
            active = false;
        }
        ~ActiveOverride() { restore(); }
    };

    void beginFrame(uint64_t frameIndex);
    void notifyVertexShaderCreated();
    void reset();
    void shutdown();

    // Prepares a skinned draw call if SkinnedMotionClone is enabled, the bound VS has a valid
    // cloned counterpart, and a consecutive previous-frame palette exists in the ring or shared pool cache.
    // On miss or failure, leaves device state untouched (fail-open).
    bool tryBeginSkinnedDraw(ID3D11DeviceContext* context,
                             uint32_t indexCount,
                             uint32_t instanceCount,
                             uint32_t startIndex,
                             int32_t baseVertex,
                             ActiveOverride& outOverride);

    SkinnedMotionStats getStats() const;

    uint32_t frameHits() const noexcept { return ringCache_.frameHits() + sharedPoolCache_.frameHits(); }
    uint32_t frameMisses() const noexcept { return ringCache_.frameMisses() + sharedPoolCache_.frameMisses(); }

private:
    enum class ShaderCacheState : uint8_t {
        Unsupported = 0,
        Supported = 1,
    };

    struct ClonedShaderEntry {
        ShaderCacheState state = ShaderCacheState::Unsupported;
        Microsoft::WRL::ComPtr<ID3D11VertexShader> clonedVs;
        uint32_t paletteStrideBytes = 0u;
        uint32_t outputRegister = 0u;
        uint64_t vsHash = 0u;
    };

    struct GpuPaletteSlot {
        Microsoft::WRL::ComPtr<ID3D11Buffer> buf[2];
        Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> srv[2];
        uint32_t capacityBytes[2]{};
        uint32_t byteWidth[2]{};
        uint32_t strideBytes[2]{};
    };

    const ClonedShaderEntry* lookupOrCloneVs(ID3D11Device* device,
                                             ID3D11VertexShader* vs,
                                             std::string* outLogLine);
    bool ensureGpuSlotBuffer(ID3D11Device* device,
                             std::vector<GpuPaletteSlot>& slots,
                             size_t& poolBytes,
                             size_t maxPoolBytes,
                             uint32_t slotIndex,
                             uint32_t bufIdx,
                             uint32_t byteWidth,
                             uint32_t strideBytes);
    bool tryBeginSkinnedDrawImpl(ID3D11DeviceContext* context,
                                 uint32_t indexCount,
                                 uint32_t instanceCount,
                                 uint32_t startIndex,
                                 int32_t baseVertex,
                                 ActiveOverride& outOverride);

    mutable std::mutex mutex_;
    PaletteRingCache ringCache_;
    std::vector<GpuPaletteSlot> gpuSlots_{PaletteRingCache::kDefaultCapacity};
    size_t totalGpuPoolBytes_ = 0u;
    SharedPalettePoolCache sharedPoolCache_;
    std::vector<GpuPaletteSlot> sharedGpuSlots_{SharedPalettePoolCache::kDefaultCapacity};
    size_t totalSharedGpuPoolBytes_ = 0u;
    std::unordered_map<ID3D11VertexShader*, ClonedShaderEntry> vsCache_;
    uint64_t vsGeneration_ = 0u;
    SkinnedMotionStats stats_{};
    bool wasEnabled_ = false;
    bool loggedFirstClone_ = false;
    bool hasSummaryFrame_ = false;
    uint64_t lastSummaryFrame_ = 0u;
    uint64_t lastLoggedDrawsChecked_ = 0u;
    std::vector<uint64_t> loggedRejectHashes_;
};

#endif // _WIN32

} // namespace edpe
