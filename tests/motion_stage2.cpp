#include "weapon_motion.h"
#include "celestial_motion.h"

#include <cmath>
#include <cstdint>
#include <vector>

int main() {
    // 1. WeaponDrawIdentity matching ignores volatile pool-slot byte (0x00FF0000).
    // Existing 4-argument aggregate initializers remain valid with objectKey defaulted to 0.
    edpe::WeaponDrawIdentity wA{128u, 0x12345678u, 1500u, 1u};
    edpe::WeaponDrawIdentity wB{128u, 0x12AB5678u, 1500u, 1u};
    edpe::WeaponDrawIdentity wDiffBone{132u, 0x12345678u, 1500u, 1u};
    edpe::WeaponDrawIdentity wDiffSig{128u, 0x12345679u, 1500u, 1u};
    if (!edpe::sameWeaponIdentity(wA, wB)) return 1;
    if (edpe::sameWeaponIdentity(wA, wDiffBone)) return 2;
    if (edpe::sameWeaponIdentity(wA, wDiffSig)) return 3;
    if (wA.objectKey != 0u || wB.objectKey != 0u) return 27;

    // 1b. objectKey from vb0T33Indices_ distinguishes objects and handles edge cases.
    {
        const uint32_t vb0SingleZero[2] = {0u, UINT32_MAX};
        const uint32_t keyZero = edpe::computeWeaponObjectKey(vb0SingleZero, 2u, 0u, 1u);
        const uint32_t keySentinel = edpe::computeWeaponObjectKey(vb0SingleZero, 2u, 1u, 1u);
        if (keyZero != 1u) return 28;
        if (keySentinel != 0u) return 29;

        edpe::WeaponDrawIdentity wObjZero{128u, 0x12345678u, 1500u, 1u, keyZero};
        edpe::WeaponDrawIdentity wObjNone{128u, 0x12345678u, 1500u, 1u, keySentinel};
        if (edpe::sameWeaponIdentity(wObjZero, wObjNone)) return 30;
        if (!edpe::sameWeaponIdentity(wObjZero, edpe::WeaponDrawIdentity{128u, 0x12FF5678u, 1500u, 1u, 1u})) return 31;

        // Multi-instance composition change [10, 11] -> [10, 12] produces different non-zero objectKeys.
        const uint32_t vb0MultiA[2] = {10u, 11u};
        const uint32_t vb0MultiB[2] = {10u, 12u};
        const uint32_t keyMultiA = edpe::computeWeaponObjectKey(vb0MultiA, 2u, 0u, 2u);
        const uint32_t keyMultiB = edpe::computeWeaponObjectKey(vb0MultiB, 2u, 0u, 2u);
        if (keyMultiA == 0u || keyMultiB == 0u || keyMultiA == keyMultiB) return 32;

        // Out-of-bounds and uint32_t wraparound safety.
        if (edpe::computeWeaponObjectKey(vb0MultiA, 2u, UINT32_MAX, 2u) != 0u) return 33;
        if (edpe::computeWeaponObjectKey(vb0MultiA, 2u, 1u, 2u) != 0u) return 34;
        if (edpe::computeWeaponObjectKey(nullptr, 0u, 0u, 1u) != 0u) return 35;
    }

    // 2. Canonical weapon depth rescaling: 0.0675m -> 0.025m.
    const float rawWeaponDepth = 0.27f; // z = 0.0675 / 0.27 = 0.25m
    const float canonical = edpe::computeCanonicalWeaponDepth(rawWeaponDepth, 0.025f, 0.0675f);
    if (std::fabs(canonical - 0.10f) > 1e-5f) return 4; // 0.025 / 0.25 = 0.10
    if (edpe::computeCanonicalWeaponDepth(0.0f) != 0.0f) return 5;
    if (edpe::computeCanonicalWeaponDepth(NAN) != 0.0f) return 6;

    // 3. Weapon motion jitter phase stripping: mv + (jitterNow - jitterPrev).
    float mvX = 2.0f, mvY = -1.5f;
    edpe::unjitterWeaponMotion(mvX, mvY, 0.25f, -0.125f, -0.25f, 0.375f, true);
    if (std::fabs(mvX - 2.5f) > 1e-5f || std::fabs(mvY - (-2.0f)) > 1e-5f) return 7;
    // NaN safety clamp.
    float nanX = NAN, nanY = 1.0f;
    edpe::unjitterWeaponMotion(nanX, nanY, 0.0f, 0.0f, 0.0f, 0.0f, false);
    if (nanX != 0.0f || nanY != 0.0f) return 8;

    // 4. Status.json Supercruise flag parser (Flags bit 4 = 0x10 = 16).
    bool sc = false;
    if (!edpe::parseStatusJsonSupercruise(R"({"timestamp":"2026-11-21T10:00:00Z","event":"Status","Flags":16842768})", &sc) || !sc)
        return 9; // 16842768 & 16 == 16
    if (!edpe::parseStatusJsonSupercruise(R"({"Flags": 16842752})", &sc) || sc)
        return 10; // docked / normal space (bit 4 clear)
    if (edpe::parseStatusJsonSupercruise(R"({"event":"Status"})", &sc))
        return 11; // missing Flags

    // 5. CelestialRecord builder: [R_rel | t_rel], 3px slack on box & radial shell.
    const float curPose[12] = {
        1.0f, 0.0f, 0.0f, 100.0f,
        0.0f, 1.0f, 0.0f, 0.0f,
        0.0f, 0.0f, 1.0f, 1000.0f
    };
    const float prevPose[12] = {
        1.0f, 0.0f, 0.0f, 110.0f,
        0.0f, 1.0f, 0.0f, -5.0f,
        0.0f, 0.0f, 1.0f, 1020.0f
    };
    const auto rec = edpe::buildCelestialRecord(
        curPose, prevPose,
        400.0f, 200.0f, 800.0f, 600.0f,
        0.0001f, 0.005f,
        600.0f, 400.0f,
        0.0f, 200.0f);
    // For pure translation, t_rel = t_prev - t_cur = (+10, -5, +20).
    if (std::fabs(rec.relRow0[3] - 10.0f) > 1e-4f ||
        std::fabs(rec.relRow1[3] - (-5.0f)) > 1e-4f ||
        std::fabs(rec.relRow2[3] - 20.0f) > 1e-4f) return 12;
    // 3px slack verified.
    if (std::fabs(rec.box[0] - 397.0f) > 1e-4f || std::fabs(rec.box[2] - 803.0f) > 1e-4f) return 13;
    if (std::fabs(rec.span[3] - 203.0f) > 1e-4f || rec.center[2] < 0.5f) return 14;

    // 6. Issue #30: Stream-Output vertex capacity bounds for TRIANGLELIST and TRIANGLESTRIP.
    if (edpe::computeWeaponSoVertexCapacity(false, 0u) != 0u) return 15;
    if (edpe::computeWeaponSoVertexCapacity(false, 2u) != 0u) return 16;
    if (edpe::computeWeaponSoVertexCapacity(false, 3u) != 3u) return 17;
    if (edpe::computeWeaponSoVertexCapacity(false, 250000u) != 250000u) return 18;
    if (edpe::computeWeaponSoVertexCapacity(false, 250001u) != 0u) return 19;
    if (edpe::computeWeaponSoVertexCapacity(true, 0u) != 0u) return 20;
    if (edpe::computeWeaponSoVertexCapacity(true, 2u) != 0u) return 21;
    if (edpe::computeWeaponSoVertexCapacity(true, 3u) != 3u) return 22;
    if (edpe::computeWeaponSoVertexCapacity(true, 4u) != 6u) return 23;
    if (edpe::computeWeaponSoVertexCapacity(true, 100u) != 294u) return 24;
    if (edpe::computeWeaponSoVertexCapacity(true, 83335u) != 249999u) return 25;
    if (edpe::computeWeaponSoVertexCapacity(true, 83336u) != 0u) return 26;

    // 7. CORE-OPT-06: WeaponCaptureOrdinalTable O(1) duplicate counting & masking.
    {
        edpe::WeaponCaptureOrdinalTable ordinals;
        const edpe::WeaponDrawIdentity idA{10u, 0x12345678u, 300u, 0u, 42u};
        const edpe::WeaponDrawIdentity idAMasked{10u, 0x12EE5678u, 300u, 0u, 42u};
        const edpe::WeaponDrawIdentity idDiffBone{11u, 0x12345678u, 300u, 0u, 42u};
        const auto kA = edpe::WeaponCaptureOrdinalTable::makeKey(idA, false, false);
        const auto kAMasked = edpe::WeaponCaptureOrdinalTable::makeKey(idAMasked, false, false);
        const auto kDiffBone = edpe::WeaponCaptureOrdinalTable::makeKey(idDiffBone, false, false);
        const auto kNpc = edpe::WeaponCaptureOrdinalTable::makeKey(idA, true, false);
        const auto kKnownNpc = edpe::WeaponCaptureOrdinalTable::makeKey(idA, true, true);

        if (ordinals.peekNextOrdinal(kA) != 1u) return 40;
        ordinals.record(kA);
        if (ordinals.peekNextOrdinal(kAMasked) != 2u) return 41;
        ordinals.record(kAMasked);
        if (ordinals.peekNextOrdinal(kA) != 3u) return 42;
        if (ordinals.peekNextOrdinal(kDiffBone) != 1u) return 43;
        if (ordinals.peekNextOrdinal(kNpc) != 1u) return 44;
        if (ordinals.peekNextOrdinal(kKnownNpc) != 1u) return 45;
        ordinals.record(kNpc);
        ordinals.record(kKnownNpc);
        if (ordinals.peekNextOrdinal(kNpc) != 2u) return 46;
        if (ordinals.peekNextOrdinal(kKnownNpc) != 2u) return 47;

        // Force table growth (> 64 distinct keys) and verify counts remain exact.
        for (uint32_t i = 0u; i < 120u; ++i) {
            const edpe::WeaponDrawIdentity idG{100u + i, 0xAB001234u | (i << 16), 90u, 0u, i};
            const auto kG = edpe::WeaponCaptureOrdinalTable::makeKey(idG, false, false);
            if (ordinals.peekNextOrdinal(kG) != 1u) return 48;
            ordinals.record(kG);
            if (ordinals.peekNextOrdinal(kG) != 2u) return 49;
        }
        if (ordinals.peekNextOrdinal(kA) != 3u) return 50;

        ordinals.reset();
        if (ordinals.peekNextOrdinal(kA) != 1u) return 51;
    }

    // 8. CORE-OPT-06: WeaponDrawMatcher FIFO ordering, masking, flags, vertexCount, and 600-draw parity.
    {
        edpe::WeaponDrawMatcher matcher;
        std::vector<edpe::WeaponMatchedPair> wp, np;

        // 8a. Strict FIFO order for duplicate identities + volatile byte masking.
        const std::vector<edpe::WeaponCapturedDraw> prevDup = {
            {{12u, 0xAA11BBCCu, 60u, 1u, 7u}, 100u, 60u, false, false},
            {{12u, 0xAA22BBCCu, 60u, 1u, 7u}, 200u, 60u, false, false},
            {{12u, 0xAA33BBCCu, 60u, 1u, 7u}, 300u, 60u, false, false},
            // Same identity but different flags / vertexCount must NOT match weapon draws.
            {{12u, 0xAA44BBCCu, 60u, 1u, 7u}, 400u, 60u, true,  false},
            {{12u, 0xAA55BBCCu, 60u, 1u, 7u}, 500u, 60u, true,  true},
            {{12u, 0xAA66BBCCu, 60u, 1u, 7u}, 600u, 63u, false, false},
        };
        const std::vector<edpe::WeaponCapturedDraw> curDup = {
            {{12u, 0xAA99BBCCu, 60u, 1u, 7u}, 1000u, 60u, false, false},
            {{12u, 0xAA88BBCCu, 60u, 1u, 7u}, 2000u, 60u, false, false},
            {{12u, 0xAA77BBCCu, 60u, 1u, 7u}, 3000u, 60u, true,  true},
            {{12u, 0xAA00BBCCu, 60u, 1u, 7u}, 4000u, 60u, true,  false},
            {{12u, 0xAA01BBCCu, 60u, 1u, 7u}, 5000u, 63u, false, false},
        };
        matcher.match(curDup, prevDup, wp, np);
        if (wp.size() != 3u || np.size() != 2u) return 52;
        if (wp[0].curOffset != 1000u || wp[0].prevOffset != 100u) return 53;
        if (wp[1].curOffset != 2000u || wp[1].prevOffset != 200u) return 54;
        if (wp[2].curOffset != 5000u || wp[2].prevOffset != 600u) return 55;
        if (np[0].curOffset != 3000u || np[0].prevOffset != 500u || !np[0].isKnownSkinnedNpc) return 56;
        if (np[1].curOffset != 4000u || np[1].prevOffset != 400u || np[1].isKnownSkinnedNpc) return 57;

        // 8b. Large-scale 600+ draws verified 100% identical against O(N^2) reference matcher.
        std::vector<edpe::WeaponCapturedDraw> prevLarge;
        std::vector<edpe::WeaponCapturedDraw> curLarge;
        prevLarge.reserve(640u);
        curLarge.reserve(640u);
        for (uint32_t i = 0u; i < 640u; ++i) {
            const uint32_t bucket = i % 160u;
            const bool isNpc = (bucket % 3u) != 0u;
            const bool isKnown = isNpc && ((bucket % 2u) == 0u);
            const uint32_t sig = (0x50000000u | (bucket * 131u)) & edpe::kWeaponSignatureMask;
            const uint32_t vCount = 3u + (bucket % 5u) * 3u;
            prevLarge.push_back({
                {bucket & 0x1Fu, sig | ((i & 0xFFu) << 16), vCount, 1u + (bucket % 4u), bucket / 4u},
                i * 16u, vCount, isNpc, isKnown
            });
        }
        // Reorder curLarge deterministically with different volatile signature bytes and some unmatched draws.
        for (uint32_t i = 0u; i < 660u; ++i) {
            const uint32_t src = (i * 73u) % 640u;
            const auto& base = prevLarge[src];
            const bool unmatched = (i % 19u) == 0u;
            edpe::WeaponCapturedDraw d = base;
            d.identity.signature = (d.identity.signature & edpe::kWeaponSignatureMask) | (((i * 37u) & 0xFFu) << 16);
            if (unmatched) d.identity.boneBase += 999u;
            d.vertexOffsetBytes = 100000u + i * 16u;
            curLarge.push_back(d);
        }

        std::vector<edpe::WeaponMatchedPair> refWp, refNp;
        std::vector<uint8_t> used(prevLarge.size(), 0u);
        for (const auto& cur : curLarge) {
            for (size_t j = 0; j < prevLarge.size(); ++j) {
                if (used[j]) continue;
                const auto& prev = prevLarge[j];
                if (cur.isSkinnedNpc == prev.isSkinnedNpc &&
                    cur.isKnownSkinnedNpc == prev.isKnownSkinnedNpc &&
                    edpe::sameWeaponIdentity(cur.identity, prev.identity) &&
                    cur.vertexCount == prev.vertexCount) {
                    used[j] = 1u;
                    const edpe::WeaponMatchedPair mp{cur.vertexOffsetBytes, prev.vertexOffsetBytes, cur.vertexCount, cur.isSkinnedNpc, cur.isKnownSkinnedNpc};
                    if (cur.isSkinnedNpc) refNp.push_back(mp);
                    else refWp.push_back(mp);
                    break;
                }
            }
        }

        matcher.match(curLarge, prevLarge, wp, np);
        auto samePairs = [](const std::vector<edpe::WeaponMatchedPair>& a,
                            const std::vector<edpe::WeaponMatchedPair>& b) -> bool {
            if (a.size() != b.size()) return false;
            for (size_t i = 0; i < a.size(); ++i) {
                if (a[i].curOffset != b[i].curOffset ||
                    a[i].prevOffset != b[i].prevOffset ||
                    a[i].vertexCount != b[i].vertexCount ||
                    a[i].isSkinnedNpc != b[i].isSkinnedNpc ||
                    a[i].isKnownSkinnedNpc != b[i].isKnownSkinnedNpc) {
                    return false;
                }
            }
            return true;
        };
        if (!samePairs(wp, refWp) || !samePairs(np, refNp)) return 58;
        if (wp.empty() || np.empty()) return 59;
    }

    return 0;
}
