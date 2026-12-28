#pragma once

#include <cstdint>

namespace edpe::space_dust {

// Verified Elite Dangerous 4.5 (builds 337337/337764) + legacy exact (vsHash, psHash) pairs
// matching src/edhm_hud_compat.h and src/ui_layer.h. Unknown hashes fail open (never skipped).

inline constexpr bool isSupercruiseDustCandidateVs(uint64_t vsHash) noexcept {
    return vsHash == 0x9BFC7FD232328391ull || vsHash == 0x72A645B0F8726E57ull;
}

inline constexpr bool isNormalSpaceDustCandidateVs(uint64_t vsHash) noexcept {
    return vsHash == 0xE904D334BC8B11EAull;
}

inline constexpr bool isSpaceDustCandidateVs(uint64_t vsHash) noexcept {
    return isSupercruiseDustCandidateVs(vsHash) || isNormalSpaceDustCandidateVs(vsHash);
}

inline constexpr bool isSupercruiseDustPair(uint64_t vsHash, uint64_t psHash) noexcept {
    return isSupercruiseDustCandidateVs(vsHash) && psHash == 0xDBF1725726018F52ull;
}

inline constexpr bool isNormalSpaceDustPair(uint64_t vsHash, uint64_t psHash) noexcept {
    return isNormalSpaceDustCandidateVs(vsHash) && psHash == 0x095030F27D2C362Aull;
}

inline constexpr bool shouldSkipSpaceDustDraw(uint64_t vsHash,
                                              uint64_t psHash,
                                              bool disableSupercruiseDust,
                                              bool disableNormalSpaceDust) noexcept {
    if (disableSupercruiseDust && isSupercruiseDustPair(vsHash, psHash)) {
        return true;
    }
    if (disableNormalSpaceDust && isNormalSpaceDustPair(vsHash, psHash)) {
        return true;
    }
    return false;
}

} // namespace edpe::space_dust
