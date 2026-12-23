#include "skinned_motion_tracker.h"

#include <cstdio>

namespace {

edpe::SkinnedDrawKey makeKey(uint64_t id, uint32_t byteWidth = 48u * 64u, uint32_t stride = 48u) {
    edpe::SkinnedDrawKey k{};
    k.vsHash = 0x1000ull + id;
    k.vbIbHash = 0x2000ull + id * 31ull;
    k.indexCount = 3600u;
    k.startIndex = 0u;
    k.baseVertex = 0;
    k.instanceCount = 1u;
    k.paletteByteWidth = byteWidth;
    k.paletteStrideBytes = stride;
    return k;
}

} // namespace

int main() {
    // 1. Consecutive frame matching: frame 1 miss -> frame 2 hit with exact prevBufIdx -> frame 3 hit
    {
        edpe::PaletteRingCache cache(8u);
        const auto k1 = makeKey(1u);

        cache.beginFrame(1u);
        const auto m1 = cache.recordAndMatch(k1);
        if (m1.hit || m1.slotIndex >= cache.capacity() || m1.curBufIdx != 1u || cache.activeSlots() != 1u) {
            std::fprintf(stderr, "FAIL: frame 1 expected miss and curBufIdx=1\n");
            return 1;
        }

        cache.beginFrame(2u);
        const auto m2 = cache.recordAndMatch(k1);
        if (!m2.hit || m2.slotIndex != m1.slotIndex || m2.prevBufIdx != m1.curBufIdx || m2.curBufIdx != 0u) {
            std::fprintf(stderr, "FAIL: frame 2 expected hit with prevBufIdx=%u\n", m1.curBufIdx);
            return 2;
        }

        cache.beginFrame(3u);
        const auto m3 = cache.recordAndMatch(k1);
        if (!m3.hit || m3.slotIndex != m1.slotIndex || m3.prevBufIdx != m2.curBufIdx || m3.curBufIdx != 1u) {
            std::fprintf(stderr, "FAIL: frame 3 expected hit with prevBufIdx=%u\n", m2.curBufIdx);
            return 3;
        }
        if (cache.frameHits() != 1u || cache.frameMisses() != 0u) {
            std::fprintf(stderr, "FAIL: unexpected frame hit/miss counters\n");
            return 4;
        }
    }

    // 2. Scene jump (>2 frame gap) and explicit reset() invalidate all slots without leaks
    {
        edpe::PaletteRingCache cache(8u);
        const auto k1 = makeKey(10u);

        cache.beginFrame(5u);
        cache.recordAndMatch(k1);
        cache.beginFrame(6u);
        if (!cache.recordAndMatch(k1).hit) {
            std::fprintf(stderr, "FAIL: frame 6 expected hit\n");
            return 5;
        }

        // Scene jump (frame 6 -> frame 20)
        cache.beginFrame(20u);
        if (cache.activeSlots() != 0u || cache.trackedBytes() != 0u) {
            std::fprintf(stderr, "FAIL: scene jump did not clear active slots\n");
            return 6;
        }
        const auto mJump = cache.recordAndMatch(k1);
        if (mJump.hit) {
            std::fprintf(stderr, "FAIL: first draw after scene jump must fail-open (miss)\n");
            return 7;
        }

        // Explicit reset
        cache.reset();
        if (cache.activeSlots() != 0u || cache.trackedBytes() != 0u) {
            std::fprintf(stderr, "FAIL: reset() left leaked slots or bytes\n");
            return 8;
        }
        cache.beginFrame(21u);
        if (cache.recordAndMatch(k1).hit) {
            std::fprintf(stderr, "FAIL: first draw after reset() must miss\n");
            return 9;
        }
    }

    // 3. Capacity cap and LRU eviction without out-of-bounds slot index
    {
        constexpr uint32_t kCap = 4u;
        edpe::PaletteRingCache cache(kCap);
        cache.beginFrame(1u);
        for (uint32_t i = 0u; i < 6u; ++i) {
            const auto m = cache.recordAndMatch(makeKey(100u + i));
            if (m.slotIndex >= kCap) {
                std::fprintf(stderr, "FAIL: slotIndex %u out of bounds (cap=%u)\n", m.slotIndex, kCap);
                return 10;
            }
            if (i < kCap && m.evicted) {
                std::fprintf(stderr, "FAIL: unexpected eviction before reaching capacity\n");
                return 11;
            }
            if (i >= kCap && !m.evicted) {
                std::fprintf(stderr, "FAIL: expected eviction once capacity exceeded\n");
                return 12;
            }
        }
        if (cache.activeSlots() != kCap || cache.totalEvictions() != 2u) {
            std::fprintf(stderr, "FAIL: expected activeSlots=%u evictions=2, got %u / %llu\n",
                         kCap, cache.activeSlots(), static_cast<unsigned long long>(cache.totalEvictions()));
            return 13;
        }

        // Most recent 4 keys (102..105) must hit on frame 2; evicted keys (100, 101) must miss.
        cache.beginFrame(2u);
        for (uint32_t i = 2u; i < 6u; ++i) {
            if (!cache.recordAndMatch(makeKey(100u + i)).hit) {
                std::fprintf(stderr, "FAIL: retained key %u should hit on frame 2\n", 100u + i);
                return 14;
            }
        }
        if (cache.recordAndMatch(makeKey(100u)).hit) {
            std::fprintf(stderr, "FAIL: evicted key 100 should miss on frame 2\n");
            return 15;
        }
    }

    // 4. Invalid stride & oversized palette rejected cleanly (fail-open)
    {
        edpe::PaletteRingCache cache(4u, 4096u);
        cache.beginFrame(1u);
        const auto badStride = cache.recordAndMatch(makeKey(1u, 1024u, 32u));
        const auto tooLarge = cache.recordAndMatch(makeKey(2u, 4096u, 64u));
        if (badStride.hit || tooLarge.hit || cache.activeSlots() != 0u) {
            std::fprintf(stderr, "FAIL: invalid stride or oversized palette should not allocate slots\n");
            return 16;
        }
    }

    std::printf("PASS: skinned_motion_tracker_test (all checks passed)\n");
    return 0;
}
