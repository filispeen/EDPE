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
            contains(line, "prevSrvMissing=") || contains(line, "faults=") ||
            contains(line, "TRIPPED")) {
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

    std::printf("PASS: skinned_motion_tracker_test (all checks passed)\n");
    return 0;
}
