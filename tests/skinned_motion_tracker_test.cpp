#include "skinned_motion_tracker.h"

#include <cstdio>
#include <iterator>
#include <string>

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

edpe::SharedPoolKey makeSharedKey(uintptr_t ptr, uint32_t byteWidth = 8388624u, uint32_t stride = 48u) {
    edpe::SharedPoolKey k{};
    k.bufferId = ptr;
    k.byteWidth = byteWidth;
    k.strideBytes = stride;
    return k;
}

bool contains(const std::string& haystack, const char* needle) {
    return haystack.find(needle) != std::string::npos;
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

    // 5. formatSkinnedMotionSummary: empty stats emit compact header with zero rejection noise
    {
        const edpe::SkinnedMotionStats empty{};
        const std::string line = edpe::formatSkinnedMotionSummary(empty);
        if (!contains(line, "EDPE: SkinnedMotion ") ||
            !contains(line, "draws=0") ||
            !contains(line, "active=0") ||
            !contains(line, "hits=0") ||
            !contains(line, "misses=0") ||
            !contains(line, "vs_ok=0") ||
            !contains(line, "vs_rej=0")) {
            std::fprintf(stderr, "FAIL: empty summary missing core counters: %s\n", line.c_str());
            return 17;
        }
        if (contains(line, "noBytecode=") || contains(line, "noSig=") ||
            contains(line, "cloneFail=") || contains(line, "UnsupportedOpcode=") ||
            contains(line, "CreateVsFailed=") || contains(line, "strideMismatch=") ||
            contains(line, "prevSrvMissing=") || contains(line, "sharedCopies=") ||
            contains(line, "faults=") || contains(line, "TRIPPED")) {
            std::fprintf(stderr, "FAIL: empty summary leaked zero-valued rejection fields: %s\n", line.c_str());
            return 18;
        }
    }

    // 6. formatSkinnedMotionSummary: active hits/misses and non-zero failure breakdown
    {
        edpe::SkinnedMotionStats st{};
        st.drawsChecked = 240u;
        st.drawsClonedActive = 180u;
        st.ringHits = 185u;
        st.ringMisses = 55u;
        st.vsSupported = 4u;
        st.vsUnsupported = 7u;
        st.rejectNoSignature = 2u;
        st.rejectCloneFailed = 4u;
        st.rejectByCloneStatus[static_cast<size_t>(edpe::CloneStatus::UnsupportedOpcode)] = 2u;
        st.rejectByCloneStatus[static_cast<size_t>(edpe::CloneStatus::SliceNotFound)] = 1u;
        st.rejectByCloneStatus[static_cast<size_t>(edpe::CloneStatus::SlotConflict)] = 1u;
        st.rejectCreateVsFailed = 1u;
        st.rejectStrideMismatch = 3u;
        st.sharedPoolCopies = 12u;
        st.faultCount = 4u;
        st.faultTripped = true;

        const std::string line = edpe::formatSkinnedMotionSummary(st);
        if (!contains(line, "draws=240") ||
            !contains(line, "active=180") ||
            !contains(line, "hits=185") ||
            !contains(line, "misses=55") ||
            !contains(line, "vs_ok=4") ||
            !contains(line, "vs_rej=7") ||
            !contains(line, "noSig=2") ||
            !contains(line, "cloneFail=4") ||
            !contains(line, "UnsupportedOpcode=2") ||
            !contains(line, "SliceNotFound=1") ||
            !contains(line, "SlotConflict=1") ||
            !contains(line, "CreateVsFailed=1") ||
            !contains(line, "strideMismatch=3") ||
            !contains(line, "sharedCopies=12") ||
            !contains(line, "faults=4 [TRIPPED]")) {
            std::fprintf(stderr, "FAIL: populated summary missing expected tokens: %s\n", line.c_str());
            return 19;
        }
        // Zero-valued fields must stay omitted.
        if (contains(line, "noBytecode=") || contains(line, "prevSrvMissing=") ||
            contains(line, "TempLimitExceeded=") || contains(line, "OutputLimitExceeded=") ||
            contains(line, "Ok=")) {
            std::fprintf(stderr, "FAIL: populated summary leaked zero-valued fields: %s\n", line.c_str());
            return 20;
        }
    }

    // 7. rejectByCloneStatus bounds cover every CloneStatus enum value cleanly
    {
        constexpr edpe::CloneStatus kAllStatuses[] = {
            edpe::CloneStatus::Ok,
            edpe::CloneStatus::MalformedDxbc,
            edpe::CloneStatus::UnsupportedShaderStage,
            edpe::CloneStatus::NoSkinningPalette,
            edpe::CloneStatus::NoSvPosition,
            edpe::CloneStatus::UnsupportedOpcode,
            edpe::CloneStatus::SliceNotFound,
            edpe::CloneStatus::SlotConflict,
            edpe::CloneStatus::TempLimitExceeded,
            edpe::CloneStatus::OutputLimitExceeded,
        };
        edpe::SkinnedMotionStats st{};
        if (std::size(kAllStatuses) != std::size(st.rejectByCloneStatus) ||
            std::size(st.rejectByCloneStatus) != edpe::kSkinnedCloneStatusCount) {
            std::fprintf(stderr, "FAIL: rejectByCloneStatus array size mismatch (%zu vs %zu)\n",
                         std::size(st.rejectByCloneStatus), std::size(kAllStatuses));
            return 21;
        }
        for (const auto s : kAllStatuses) {
            const size_t idx = static_cast<size_t>(s);
            if (idx >= std::size(st.rejectByCloneStatus)) {
                std::fprintf(stderr, "FAIL: CloneStatus index %zu out of bounds\n", idx);
                return 22;
            }
            st.rejectByCloneStatus[idx] = static_cast<uint32_t>(idx + 1u);
        }
        const std::string line = edpe::formatSkinnedMotionSummary(st);
        // Ok (index 0) is not a rejection reason; every error status (1..9) must appear with its cloneStatusName.
        if (contains(line, "Ok=")) {
            std::fprintf(stderr, "FAIL: CloneStatus::Ok must not be emitted as a rejection reason: %s\n",
                         line.c_str());
            return 23;
        }
        for (size_t i = 1u; i < std::size(kAllStatuses); ++i) {
            const std::string expected =
                std::string(edpe::cloneStatusName(kAllStatuses[i])) + "=" + std::to_string(i + 1u);
            if (!contains(line, expected.c_str())) {
                std::fprintf(stderr, "FAIL: missing '%s' in summary: %s\n", expected.c_str(), line.c_str());
                return 24;
            }
        }
    }

    // 8. Default capacity (512) handles >64 skinned draws/frame (e.g. 150) with 0 evictions & 100% frame-2 hits
    {
        edpe::PaletteRingCache cache;
        if (cache.capacity() < 256u) {
            std::fprintf(stderr, "FAIL: default capacity too small for Concourse (%u)\n", cache.capacity());
            return 25;
        }
        cache.beginFrame(10u);
        for (uint32_t i = 0u; i < 150u; ++i) {
            const auto m = cache.recordAndMatch(makeKey(500u + i));
            if (m.hit || m.evicted) {
                std::fprintf(stderr, "FAIL: frame 10 draw %u expected miss without eviction\n", i);
                return 26;
            }
        }
        cache.beginFrame(11u);
        for (uint32_t i = 0u; i < 150u; ++i) {
            const auto m = cache.recordAndMatch(makeKey(500u + i));
            if (!m.hit || m.evicted) {
                std::fprintf(stderr, "FAIL: frame 11 draw %u expected hit without eviction\n", i);
                return 27;
            }
        }
        if (cache.totalEvictions() != 0u || cache.frameHits() != 150u || cache.frameMisses() != 0u) {
            std::fprintf(stderr, "FAIL: unexpected counters for 150-draw frame\n");
            return 28;
        }
    }

    // 9. SharedPalettePoolCache: 8 MiB shared pool copies ONCE per frame across 200 draws and hits on frame 2..3
    {
        edpe::SharedPalettePoolCache spCache;
        const auto pool = makeSharedKey(0xCAFE0000u, 8388624u, 48u);

        spCache.beginFrame(100u);
        for (uint32_t d = 0u; d < 200u; ++d) {
            const auto m = spCache.recordAndMatch(pool);
            if (!m.valid || m.hit || m.slotIndex != 0u || m.curBufIdx != 0u) {
                std::fprintf(stderr, "FAIL: shared pool frame 100 draw %u expected valid miss on slot 0\n", d);
                return 29;
            }
            if ((d == 0u && !m.needsCopy) || (d > 0u && m.needsCopy)) {
                std::fprintf(stderr, "FAIL: shared pool frame 100 draw %u unexpected needsCopy=%d\n",
                             d, m.needsCopy ? 1 : 0);
                return 30;
            }
        }
        if (spCache.frameCopies() != 1u || spCache.frameMisses() != 200u || spCache.frameHits() != 0u) {
            std::fprintf(stderr, "FAIL: shared pool frame 100 counters wrong (copies=%u hits=%u misses=%u)\n",
                         spCache.frameCopies(), spCache.frameHits(), spCache.frameMisses());
            return 31;
        }

        // Frame 101: 1 copy on draw 0, all 200 draws hit using prevBufIdx=0 (frame 100 snapshot).
        spCache.beginFrame(101u);
        for (uint32_t d = 0u; d < 200u; ++d) {
            const auto m = spCache.recordAndMatch(pool);
            if (!m.valid || !m.hit || m.slotIndex != 0u || m.prevBufIdx != 0u || m.curBufIdx != 1u) {
                std::fprintf(stderr, "FAIL: shared pool frame 101 draw %u expected hit prev=0 cur=1\n", d);
                return 32;
            }
            if ((d == 0u && !m.needsCopy) || (d > 0u && m.needsCopy)) {
                std::fprintf(stderr, "FAIL: shared pool frame 101 draw %u unexpected needsCopy=%d\n",
                             d, m.needsCopy ? 1 : 0);
                return 33;
            }
        }
        if (spCache.frameCopies() != 1u || spCache.frameHits() != 200u || spCache.frameMisses() != 0u ||
            spCache.activeSlots() != 1u || spCache.trackedBytes() != 8388624ull * 2ull) {
            std::fprintf(stderr, "FAIL: shared pool frame 101 counters/bytes mismatch\n");
            return 34;
        }
    }

    // 10. SharedPalettePoolCache: engine-rotated double-buffered ID3D11Buffer* still hits across frames
    {
        edpe::SharedPalettePoolCache spCache;
        const auto bufA = makeSharedKey(0xAAAA0000u, 8388624u, 48u);
        const auto bufB = makeSharedKey(0xBBBB0000u, 8388624u, 48u);

        spCache.beginFrame(1u);
        const auto f1d0 = spCache.recordAndMatch(bufA);
        if (!f1d0.valid || f1d0.hit || !f1d0.needsCopy) {
            std::fprintf(stderr, "FAIL: rotated pool frame 1 expected miss+copy\n");
            return 35;
        }

        spCache.beginFrame(2u);
        const auto f2d0 = spCache.recordAndMatch(bufB);
        const auto f2d1 = spCache.recordAndMatch(bufB);
        if (!f2d0.valid || !f2d0.hit || !f2d0.needsCopy || f2d0.slotIndex != f1d0.slotIndex ||
            f2d0.prevBufIdx != f1d0.curBufIdx) {
            std::fprintf(stderr, "FAIL: rotated pool frame 2 draw 0 expected hit on same slot\n");
            return 36;
        }
        if (!f2d1.valid || !f2d1.hit || f2d1.needsCopy || f2d1.slotIndex != f1d0.slotIndex) {
            std::fprintf(stderr, "FAIL: rotated pool frame 2 draw 1 expected hit without copy\n");
            return 37;
        }
        if (spCache.activeSlots() != 1u) {
            std::fprintf(stderr, "FAIL: rotated pool should reuse 1 slot, got %u\n", spCache.activeSlots());
            return 38;
        }
    }

    // 11. SharedPalettePoolCache: scene jump, invalidateSlot rollback, and capacity LRU eviction
    {
        edpe::SharedPalettePoolCache spCache(2u, 64u * 1024u * 1024u);
        const auto p1 = makeSharedKey(0x1001u, 1024u * 48u, 48u);
        const auto p2 = makeSharedKey(0x1002u, 2048u * 48u, 48u);
        const auto p3 = makeSharedKey(0x1003u, 4096u * 48u, 48u);

        spCache.beginFrame(5u);
        const auto m1 = spCache.recordAndMatch(p1);
        spCache.invalidateSlot(m1.slotIndex); // simulate GPU allocation failure
        if (spCache.activeSlots() != 0u || spCache.trackedBytes() != 0u) {
            std::fprintf(stderr, "FAIL: invalidateSlot did not release slot/bytes\n");
            return 39;
        }

        // Frame 6 must NOT falsely hit after frame 5 rollback.
        spCache.beginFrame(6u);
        if (spCache.recordAndMatch(p1).hit) {
            std::fprintf(stderr, "FAIL: invalidated slot must miss on next frame\n");
            return 40;
        }
        spCache.recordAndMatch(p2);
        const auto m3 = spCache.recordAndMatch(p3);
        if (!m3.valid || !m3.evicted || spCache.activeSlots() != 2u || spCache.totalEvictions() != 1u) {
            std::fprintf(stderr, "FAIL: shared pool LRU eviction failed\n");
            return 41;
        }

        // Scene jump (frame 6 -> frame 30) resets all slots.
        spCache.beginFrame(30u);
        if (spCache.activeSlots() != 0u || spCache.trackedBytes() != 0u || spCache.recordAndMatch(p3).hit) {
            std::fprintf(stderr, "FAIL: shared pool scene jump did not reset\n");
            return 42;
        }
    }

    // 12. SharedPalettePoolCache: stale exact-pointer slot must not shadow active N-1 rotated pool
    {
        edpe::SharedPalettePoolCache spCache;
        const auto bufA = makeSharedKey(0xAAAA0000u, 8388624u, 48u);
        const auto bufB = makeSharedKey(0xBBBB0000u, 8388624u, 48u);

        // Frame 1: both bufA and bufB appear in the same frame -> populates slot 0 and slot 1.
        spCache.beginFrame(1u);
        spCache.recordAndMatch(bufA);
        spCache.recordAndMatch(bufB);
        if (spCache.activeSlots() != 2u) {
            std::fprintf(stderr, "FAIL: test 12 expected 2 active slots on frame 1\n");
            return 43;
        }

        // Loading gap (frames 2..50 with no skinned draws, beginFrame called every frame).
        for (uint64_t f = 2u; f <= 50u; ++f) {
            spCache.beginFrame(f);
        }

        // Frame 50: bufA only -> miss + copy (reuses stale slot 0).
        const auto f50 = spCache.recordAndMatch(bufA);
        if (!f50.valid || f50.hit || !f50.needsCopy) {
            std::fprintf(stderr, "FAIL: test 12 frame 50 expected miss+copy\n");
            return 44;
        }

        // Frame 51: bufB only -> MUST hit via frame 50's active slot (not shadowed by stale slot 1!).
        spCache.beginFrame(51u);
        const auto f51d0 = spCache.recordAndMatch(bufB);
        const auto f51d1 = spCache.recordAndMatch(bufB);
        if (!f51d0.valid || !f51d0.hit || !f51d0.needsCopy || f51d0.slotIndex != f50.slotIndex) {
            std::fprintf(stderr, "FAIL: test 12 frame 51 draw 0 shadowed by stale slot!\n");
            return 45;
        }
        if (!f51d1.valid || !f51d1.hit || f51d1.needsCopy || f51d1.slotIndex != f50.slotIndex) {
            std::fprintf(stderr, "FAIL: test 12 frame 51 draw 1 expected hit without copy\n");
            return 46;
        }

        // Frame 52: bufA only -> MUST hit via frame 51's active slot!
        spCache.beginFrame(52u);
        const auto f52d0 = spCache.recordAndMatch(bufA);
        if (!f52d0.valid || !f52d0.hit || !f52d0.needsCopy || f52d0.slotIndex != f50.slotIndex) {
            std::fprintf(stderr, "FAIL: test 12 frame 52 expected hit on rotated bufA\n");
            return 47;
        }
    }

    std::printf("PASS: skinned_motion_tracker_test (all checks passed)\n");
    return 0;
}
