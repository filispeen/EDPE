#pragma once

#include "rva_resolver.h"
#include "station_opt_core.h"
#include "station_opt_pad_core.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace edpe::station_opt {

// ============================================================================
// Elite Dangerous 4.5.x Engine RVAs & Prologue/Witness Pins
// ============================================================================

struct EngineRvaProfile {
    uint32_t buildNumber;
    uintptr_t storeHookRva;
    std::array<uintptr_t, 4> padReaderRvas;
    uintptr_t rigVetoHookRva;
    std::array<uintptr_t, 2> producerBVetoRvas;
};

// Ordered newest-first; installHooks() selects the first profile whose
// prologue and witness pins verify cleanly against the live executable.
inline constexpr std::array<EngineRvaProfile, 3> kBuildProfiles = {{
    {
        337764u,
        0x439FEA0ull,
        { 0x12F0900ull, 0x12F7D90ull, 0x12F7BF0ull, 0x12F8130ull },
        0x43A8E80ull,
        { 0x43A0C60ull, 0x370ED20ull },
    },
    {
        337574u,
        0x439FB40ull,
        { 0x12F0820ull, 0x12F7CF0ull, 0x12F7B50ull, 0x12F8090ull },
        0x43A8B20ull,
        { 0x43A0900ull, 0x370EA20ull },
    },
    {
        337337u,
        0x439F860ull,
        { 0x12F0520ull, 0x12F79F0ull, 0x12F7850ull, 0x12F7D90ull },
        0x43A8840ull,
        { 0x43A0620ull, 0x370D280ull },
    },
}};

inline constexpr uintptr_t kStoreHookRva = kBuildProfiles[0].storeHookRva;
inline constexpr std::array<uint8_t, 16> kStoreProloguePin = {
    0x40, 0x55, 0x53, 0x56, 0x57, 0x41, 0x56, 0x41,
    0x57, 0x48, 0x8D, 0xAC, 0x24, 0x68, 0xFE, 0xFF
};

inline constexpr size_t kStoreWitnessArg5Off        = 0x029u;
inline constexpr size_t kStoreWitnessNode18Off      = 0x05Du;
inline constexpr size_t kStoreWitnessAdmitted234Off = 0x5C7u;
inline constexpr size_t kStoreWitnessViewMask208Off = 0x5DDu;
inline constexpr size_t kStoreMinVerifySpan         = kStoreWitnessViewMask208Off + 12u;

inline constexpr std::array<uintptr_t, 4> kPadReaderRvas = kBuildProfiles[0].padReaderRvas;
inline constexpr std::array<uint8_t, 6> kPadProloguePin = {
    0x40, 0x53, 0x48, 0x83, 0xEC, 0x20
};

inline constexpr uintptr_t kRigVetoHookRva = kBuildProfiles[0].rigVetoHookRva;
inline constexpr std::array<uintptr_t, 2> kProducerBVetoRvas = kBuildProfiles[0].producerBVetoRvas;

// Internal Cobra struct offsets (verified on 4.5.x builds 337337 / 337574 / 337764)
inline constexpr size_t kNodeNameOffset          = 0x00u;  // *(node + 0x00) -> const char* name
inline constexpr size_t kNodeMeshDescOffset      = 0x08u;  // *(node + 0x08) -> mesh/bounds descriptor
inline constexpr size_t kMeshDescLocalSphereOff  = 0x20u;  // *(meshDesc + 0x20) -> float[4] (lx, ly, lz, r)
inline constexpr size_t kRecordNodeOffset        = 0x18u;  // *(record + 0x18) -> node
inline constexpr size_t kRecordLocalXformOffset  = 0x190u; // *(record + 0x190) -> local 4x4 + parentPtr@+0x50
inline constexpr size_t kLocalXformParentPtrOff  = 0x50u;  // *(localXform + 0x50) -> parent 4x4 matrix
inline constexpr size_t kRecordViewMaskOffset    = 0x208u; // *(record + 0x208) -> uint64_t viewMask
inline constexpr size_t kRecordAdmittedOffset    = 0x234u; // *(record + 0x234) -> uint8_t admitted
inline constexpr size_t kRecordGroupCenterOffset = 0x240u; // *(record + 0x240) -> float[3] world center (group)
inline constexpr size_t kRecordGroupRadiusOffset = 0x280u; // *(record + 0x280) -> float world radius (group)
inline constexpr size_t kRecordAuxChildCountOff  = 0x290u; // *(record + 0x290) -> uint64_t aux child count
inline constexpr size_t kRecordChildCountOff     = 0x2B0u; // *(record + 0x2B0) -> uint64_t child count
inline constexpr size_t kRigOffscreenStateOff    = 0x3A8u; // *(rig + 0x3A8) == 4 when active
inline constexpr size_t kRigDataPtrOffset        = 0x370u; // *(rig + 0x370) -> rig data block
inline constexpr size_t kRigDataVisibleFlagOff   = 0x629u; // *(rigData + 0x629) = 0 on off-screen branch
inline constexpr size_t kTraversalRenderCtxOff   = 0x00u;  // *(a1 + 0x00) -> RenderCtx*
inline constexpr size_t kRenderCtxView0OriginOff = 0x00u;  // *(RenderCtx + 0x00) -> float[3] view-0 cam origin

enum class HookInstallVerdict : uint8_t {
    kOk = 0,
    kUnreadable = 1,
    kPrologueMismatch = 2,
    kWitnessMismatch = 3,
    kAllocFailed = 4,
    kPatchFailed = 5,
};

struct StoreInstallResult {
    HookInstallVerdict verdict = HookInstallVerdict::kUnreadable;
    uint32_t failedWitnessMask = 0u; // bit 0: arg5, bit 1: node+0x18, bit 2: admitted+0x234, bit 3: viewMask+0x208
};

namespace detail {

inline bool containsBytes(const uint8_t* buf, size_t len, const uint8_t* pat, size_t patLen) noexcept {
    if (!buf || !pat || patLen == 0 || len < patLen) return false;
    for (size_t i = 0; i + patLen <= len; ++i) {
        if (std::memcmp(buf + i, pat, patLen) == 0) return true;
    }
    return false;
}

} // namespace detail

// Pure fail-closed verifier for Admission Store Hook (0x439F860).
inline StoreInstallResult verifyStoreInstall(const uint8_t* fnBytes, size_t fnLen) noexcept {
    StoreInstallResult res{};
    if (!fnBytes || fnLen < kStoreMinVerifySpan) {
        res.verdict = HookInstallVerdict::kUnreadable;
        return res;
    }
    if (std::memcmp(fnBytes, kStoreProloguePin.data(), kStoreProloguePin.size()) != 0) {
        res.verdict = HookInstallVerdict::kPrologueMismatch;
        return res;
    }

    uint32_t failedMask = 0u;
    // Witness 0 (0x439F889): 5th-arg stack load via RSP/RBP SIB/ModRM (non-padding opcode)
    {
        const uint8_t* w = fnBytes + kStoreWitnessArg5Off;
        const bool looksValid = (w[0] != 0x00u && w[0] != 0xCCu) &&
                                (w[0] == 0x48u || w[0] == 0x4Cu || w[0] == 0x8Bu || w[0] == 0x8Du ||
                                 w[0] == 0x44u || w[0] == 0x41u || w[0] == 0x0Fu);
        if (!looksValid) failedMask |= (1u << 0);
    }
    // Witness 1 (0x439F8BD): node +0x18 displacement in instruction window
    {
        const uint8_t disp18[1] = {0x18u};
        if (!detail::containsBytes(fnBytes + kStoreWitnessNode18Off, 10u, disp18, 1u)) {
            failedMask |= (1u << 1);
        }
    }
    // Witness 2 (0x439FE27): admitted byte +0x234 little-endian disp32
    {
        const uint8_t disp234[4] = {0x34u, 0x02u, 0x00u, 0x00u};
        if (!detail::containsBytes(fnBytes + kStoreWitnessAdmitted234Off, 12u, disp234, 4u)) {
            failedMask |= (1u << 2);
        }
    }
    // Witness 3 (0x439FE3D): viewMask +0x208 little-endian disp32
    {
        const uint8_t disp208[4] = {0x08u, 0x02u, 0x00u, 0x00u};
        if (!detail::containsBytes(fnBytes + kStoreWitnessViewMask208Off, 12u, disp208, 4u)) {
            failedMask |= (1u << 3);
        }
    }

    res.failedWitnessMask = failedMask;
    res.verdict = (failedMask == 0u) ? HookInstallVerdict::kOk : HookInstallVerdict::kWitnessMismatch;
    return res;
}

// Pure fail-closed verifier for Docking-State Reader Hooks (r0..r3).
inline HookInstallVerdict verifyPadInstall(const uint8_t* fnBytes, size_t fnLen) noexcept {
    if (!fnBytes || fnLen < kPadProloguePin.size()) {
        return HookInstallVerdict::kUnreadable;
    }
    if (std::memcmp(fnBytes, kPadProloguePin.data(), kPadProloguePin.size()) != 0) {
        return HookInstallVerdict::kPrologueMismatch;
    }
    return HookInstallVerdict::kOk;
}

// Pure fail-closed body witness verifier for RigVeto (+0x3A8 / +0x370 / +0x629).
inline bool verifyRigVetoWitnesses(const uint8_t* fnBytes, size_t fnLen) noexcept {
    if (!fnBytes || fnLen < 0x222u) return false;
    const size_t scanLen = (fnLen < 1024u) ? fnLen : 1024u;
    const uint8_t w3A8[4] = { 0xA8u, 0x03u, 0x00u, 0x00u };
    const uint8_t w370[4] = { 0x70u, 0x03u, 0x00u, 0x00u };
    const uint8_t w629[4] = { 0x29u, 0x06u, 0x00u, 0x00u };
    return detail::containsBytes(fnBytes, scanLen, w3A8, 4u) &&
           detail::containsBytes(fnBytes, scanLen, w370, 4u) &&
           detail::containsBytes(fnBytes, scanLen, w629, 4u);
}

// ============================================================================
// Verified Masked Signatures (Build 337764, matches == 1 across all 256,286 .pdata entries)
// Generated by tools/extract_hook_signatures.py
// ============================================================================

// AdmissionStore (RVA 0x439FEA0, span 0x63D, 7 chunk(s), 59B, matches=1)
inline constexpr std::array<uint8_t, 59> kAdmissionStoreBytes = {
    0x40, 0x55, 0x53, 0x56, 0x57, 0x41, 0x56, 0x41, 0x57, 0x48, 0x8D, 0xAC,
    0x24, 0x68, 0xFE, 0xFF, 0xFF, 0x48, 0x81, 0xEC, 0x98, 0x02, 0x00, 0x00,
    0x48, 0x8B, 0x05, 0x69, 0xF1, 0xBC, 0x01, 0x48, 0x33, 0xC4, 0x48, 0x89,
    0x85, 0x10, 0x01, 0x00, 0x00, 0x48, 0x8B, 0xBD, 0xF0, 0x01, 0x00, 0x00,
    0x45, 0x8B, 0xF1, 0x48, 0x89, 0x54, 0x24, 0x38, 0x48, 0x8B, 0xDA,
};
inline constexpr std::array<uint8_t, 59> kAdmissionStoreMask = {
    0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
    0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
    0xFF, 0xFF, 0xFF, 0x00, 0x00, 0x00, 0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
    0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
    0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
};
inline constexpr edpe::rva_resolver::MaskedPattern kAdmissionStorePattern = {
    kAdmissionStoreBytes.data(),
    kAdmissionStoreMask.data(),
    static_cast<uint16_t>(kAdmissionStoreBytes.size()),
    0x05E9u,
    0x1000u,
};

// RigVeto (RVA 0x43A8E80, span 0x2BB, 7 chunk(s), 64B, matches=1)
inline constexpr std::array<uint8_t, 64> kRigVetoBytes = {
    0x4C, 0x8B, 0xDC, 0x55, 0x57, 0x48, 0x81, 0xEC, 0xA8, 0x00, 0x00, 0x00,
    0x83, 0xB9, 0xA8, 0x03, 0x00, 0x00, 0x04, 0x48, 0x8B, 0xEA, 0x48, 0x8B,
    0xF9, 0x0F, 0x85, 0x90, 0x02, 0x00, 0x00, 0x49, 0x89, 0x5B, 0x08, 0x49,
    0x89, 0x73, 0x10, 0x4D, 0x89, 0x63, 0x18, 0x44, 0x0F, 0xB6, 0xA1, 0xF1,
    0x03, 0x00, 0x00, 0x4D, 0x89, 0x6B, 0xE8, 0x45, 0x33, 0xED, 0x41, 0x8B,
    0xF5, 0x45, 0x84, 0xE4,
};
inline constexpr std::array<uint8_t, 64> kRigVetoMask = {
    0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
    0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
    0xFF, 0xFF, 0xFF, 0x00, 0x00, 0x00, 0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
    0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
    0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
    0xFF, 0xFF, 0xFF, 0xFF,
};
inline constexpr edpe::rva_resolver::MaskedPattern kRigVetoPattern = {
    kRigVetoBytes.data(),
    kRigVetoMask.data(),
    static_cast<uint16_t>(kRigVetoBytes.size()),
    0x0222u,
    0x1000u,
};

// ProducerB0 (RVA 0x43A0C60, span 0x3D9, 3 chunk(s), 60B, matches=1)
inline constexpr std::array<uint8_t, 60> kProducerB0Bytes = {
    0x40, 0x55, 0x53, 0x56, 0x57, 0x41, 0x54, 0x41, 0x55, 0x48, 0x8D, 0xAC,
    0x24, 0x38, 0xFF, 0xFF, 0xFF, 0x48, 0x81, 0xEC, 0xC8, 0x01, 0x00, 0x00,
    0x48, 0x8B, 0x05, 0xA9, 0xE3, 0xBC, 0x01, 0x48, 0x33, 0xC4, 0x48, 0x89,
    0x85, 0xB0, 0x00, 0x00, 0x00, 0x4C, 0x8B, 0xEA, 0x4C, 0x8B, 0xE1, 0x33,
    0xD2, 0x48, 0x8D, 0x4C, 0x24, 0x60, 0x49, 0x8B, 0xF9, 0x49, 0x8B, 0xD8,
};
inline constexpr std::array<uint8_t, 60> kProducerB0Mask = {
    0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
    0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
    0xFF, 0xFF, 0xFF, 0x00, 0x00, 0x00, 0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
    0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
    0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
};
inline constexpr edpe::rva_resolver::MaskedPattern kProducerB0Pattern = {
    kProducerB0Bytes.data(),
    kProducerB0Mask.data(),
    static_cast<uint16_t>(kProducerB0Bytes.size()),
    0x0100u,
    0x1000u,
};

// ProducerB1 (RVA 0x370ED20, span 0x630, 5 chunk(s), 64B, matches=1)
inline constexpr std::array<uint8_t, 64> kProducerB1Bytes = {
    0x4C, 0x8B, 0xDC, 0x55, 0x57, 0x49, 0x8D, 0xAB, 0xC8, 0xFE, 0xFF, 0xFF,
    0x48, 0x81, 0xEC, 0x28, 0x02, 0x00, 0x00, 0x48, 0x8B, 0x05, 0xEE, 0x02,
    0x86, 0x02, 0x48, 0x33, 0xC4, 0x48, 0x89, 0x85, 0xA0, 0x00, 0x00, 0x00,
    0x48, 0x83, 0x79, 0x18, 0x00, 0x48, 0x8D, 0x41, 0x10, 0x49, 0x89, 0x73,
    0x20, 0x48, 0x8B, 0xF1, 0x48, 0x0F, 0x44, 0xC1, 0x4D, 0x89, 0x63, 0xE8,
    0x4D, 0x89, 0x73, 0xE0,
};
inline constexpr std::array<uint8_t, 64> kProducerB1Mask = {
    0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
    0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x00, 0x00,
    0x00, 0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
    0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
    0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
    0xFF, 0xFF, 0xFF, 0xFF,
};
inline constexpr edpe::rva_resolver::MaskedPattern kProducerB1Pattern = {
    kProducerB1Bytes.data(),
    kProducerB1Mask.data(),
    static_cast<uint16_t>(kProducerB1Bytes.size()),
    0x0100u,
    0x1000u,
};

// PadReader0 (RVA 0x12F0900, span 0x97, 1 chunk(s), 62B, matches=1)
inline constexpr std::array<uint8_t, 62> kPadReader0Bytes = {
    0x40, 0x53, 0x48, 0x83, 0xEC, 0x20, 0x48, 0x8B, 0x01, 0x48, 0x8B, 0xD9,
    0xFF, 0x90, 0x88, 0x00, 0x00, 0x00, 0x84, 0xC0, 0x75, 0x21, 0x48, 0x8B,
    0x43, 0xF8, 0x80, 0x78, 0x2C, 0x00, 0x75, 0x17, 0x80, 0x78, 0x2F, 0x00,
    0x75, 0x11, 0x80, 0xBB, 0xC8, 0x03, 0x00, 0x00, 0x02, 0x75, 0x22, 0xB0,
    0x02, 0x48, 0x83, 0xC4, 0x20, 0x5B, 0xC3, 0x48, 0x8B, 0x15, 0x6A, 0x07,
    0xC5, 0x04,
};
inline constexpr std::array<uint8_t, 62> kPadReader0Mask = {
    0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
    0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
    0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
    0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
    0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x00, 0x00,
    0x00, 0x00,
};
inline constexpr edpe::rva_resolver::MaskedPattern kPadReader0Pattern = {
    kPadReader0Bytes.data(),
    kPadReader0Mask.data(),
    static_cast<uint16_t>(kPadReader0Bytes.size()),
    0x0040u,
    0x0200u,
};

// PadReader1 (RVA 0x12F7D90, span 0x4D, 1 chunk(s), 63B, matches=1)
inline constexpr std::array<uint8_t, 63> kPadReader1Bytes = {
    0x40, 0x53, 0x48, 0x83, 0xEC, 0x20, 0x48, 0x8B, 0x01, 0x48, 0x8B, 0xD9,
    0xFF, 0x90, 0x88, 0x00, 0x00, 0x00, 0x84, 0xC0, 0x74, 0x2F, 0x48, 0x8B,
    0x15, 0x03, 0x93, 0xC4, 0x04, 0x48, 0x8D, 0x8B, 0x40, 0x03, 0x00, 0x00,
    0xE8, 0x67, 0xCA, 0x72, 0xFF, 0x84, 0xC0, 0x74, 0x18, 0x48, 0x8D, 0x8B,
    0x40, 0x03, 0x00, 0x00, 0xE8, 0x77, 0xD8, 0x72, 0xFF, 0x84, 0xC0, 0x74,
    0x08, 0xB0, 0x01,
};
inline constexpr std::array<uint8_t, 63> kPadReader1Mask = {
    0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
    0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
    0xFF, 0x00, 0x00, 0x00, 0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
    0xFF, 0x00, 0x00, 0x00, 0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
    0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x00, 0x00, 0x00, 0x00, 0xFF, 0xFF, 0xFF,
    0xFF, 0xFF, 0xFF,
};
inline constexpr edpe::rva_resolver::MaskedPattern kPadReader1Pattern = {
    kPadReader1Bytes.data(),
    kPadReader1Mask.data(),
    static_cast<uint16_t>(kPadReader1Bytes.size()),
    0x0030u,
    0x0200u,
};

// PadReader2 (RVA 0x12F7BF0, span 0x36, 1 chunk(s), 54B, matches=1)
inline constexpr std::array<uint8_t, 54> kPadReader2Bytes = {
    0x40, 0x53, 0x48, 0x83, 0xEC, 0x20, 0x48, 0x8B, 0x01, 0x48, 0x8B, 0xD9,
    0xFF, 0x90, 0x88, 0x00, 0x00, 0x00, 0x84, 0xC0, 0x74, 0x18, 0x48, 0x8B,
    0x15, 0xAB, 0x94, 0xC4, 0x04, 0x48, 0x8D, 0x8B, 0x40, 0x03, 0x00, 0x00,
    0x48, 0x83, 0xC4, 0x20, 0x5B, 0xE9, 0x02, 0xCC, 0x72, 0xFF, 0xB0, 0x01,
    0x48, 0x83, 0xC4, 0x20, 0x5B, 0xC3,
};
inline constexpr std::array<uint8_t, 54> kPadReader2Mask = {
    0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
    0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
    0xFF, 0x00, 0x00, 0x00, 0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
    0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x00, 0x00, 0x00, 0x00, 0xFF, 0xFF,
    0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
};
inline constexpr edpe::rva_resolver::MaskedPattern kPadReader2Pattern = {
    kPadReader2Bytes.data(),
    kPadReader2Mask.data(),
    static_cast<uint16_t>(kPadReader2Bytes.size()),
    0x0028u,
    0x0100u,
};

// PadReader3 (RVA 0x12F8130, span 0x5F, 1 chunk(s), 63B, matches=1)
inline constexpr std::array<uint8_t, 63> kPadReader3Bytes = {
    0x40, 0x53, 0x48, 0x83, 0xEC, 0x20, 0x48, 0x8B, 0x01, 0x48, 0x8B, 0xD9,
    0xFF, 0x90, 0x88, 0x00, 0x00, 0x00, 0x84, 0xC0, 0x74, 0x41, 0x48, 0x8B,
    0x15, 0x5B, 0x8F, 0xC4, 0x04, 0x48, 0x81, 0xC3, 0x40, 0x03, 0x00, 0x00,
    0x48, 0x8B, 0xCB, 0xE8, 0xC4, 0xC6, 0x72, 0xFF, 0x84, 0xC0, 0x75, 0x13,
    0x48, 0x8B, 0x15, 0x51, 0x8F, 0xC4, 0x04, 0x48, 0x8B, 0xCB, 0xE8, 0xB1,
    0xC6, 0x72, 0xFF,
};
inline constexpr std::array<uint8_t, 63> kPadReader3Mask = {
    0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
    0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
    0xFF, 0x00, 0x00, 0x00, 0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
    0xFF, 0xFF, 0xFF, 0xFF, 0x00, 0x00, 0x00, 0x00, 0xFF, 0xFF, 0xFF, 0xFF,
    0xFF, 0xFF, 0xFF, 0x00, 0x00, 0x00, 0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0x00,
    0x00, 0x00, 0x00,
};
inline constexpr edpe::rva_resolver::MaskedPattern kPadReader3Pattern = {
    kPadReader3Bytes.data(),
    kPadReader3Mask.data(),
    static_cast<uint16_t>(kPadReader3Bytes.size()),
    0x0038u,
    0x0200u,
};

inline bool verifyStoreExtra(const uint8_t* code, size_t span) noexcept {
    return verifyStoreInstall(code, span).verdict == HookInstallVerdict::kOk;
}

inline bool verifyPadExtra(const uint8_t* code, size_t span) noexcept {
    return verifyPadInstall(code, span) == HookInstallVerdict::kOk;
}

inline std::array<edpe::rva_resolver::StationOptHookSpec, 8> stationOptHookSpecs() noexcept {
    return {{
        { "AdmissionStore", static_cast<uint32_t>(kStoreHookRva),         kAdmissionStorePattern, &verifyStoreExtra },
        { "RigVeto",        static_cast<uint32_t>(kRigVetoHookRva),       kRigVetoPattern,        &verifyRigVetoWitnesses },
        { "ProducerB[0]",   static_cast<uint32_t>(kProducerBVetoRvas[0]), kProducerB0Pattern,     nullptr },
        { "ProducerB[1]",   static_cast<uint32_t>(kProducerBVetoRvas[1]), kProducerB1Pattern,     nullptr },
        { "PadReader[0]",   static_cast<uint32_t>(kPadReaderRvas[0]),     kPadReader0Pattern,     &verifyPadExtra },
        { "PadReader[1]",   static_cast<uint32_t>(kPadReaderRvas[1]),     kPadReader1Pattern,     &verifyPadExtra },
        { "PadReader[2]",   static_cast<uint32_t>(kPadReaderRvas[2]),     kPadReader2Pattern,     &verifyPadExtra },
        { "PadReader[3]",   static_cast<uint32_t>(kPadReaderRvas[3]),     kPadReader3Pattern,     &verifyPadExtra },
    }};
}

inline std::array<edpe::rva_resolver::StationOptProfile, 3> stationOptResolverProfiles() noexcept {
    std::array<edpe::rva_resolver::StationOptProfile, 3> out{};
    for (size_t i = 0; i < kBuildProfiles.size(); ++i) {
        const auto& p = kBuildProfiles[i];
        out[i].buildNumber = p.buildNumber;
        out[i].rvas.admissionStore = static_cast<uint32_t>(p.storeHookRva);
        out[i].rvas.rigVeto = static_cast<uint32_t>(p.rigVetoHookRva);
        out[i].rvas.producerB[0] = static_cast<uint32_t>(p.producerBVetoRvas[0]);
        out[i].rvas.producerB[1] = static_cast<uint32_t>(p.producerBVetoRvas[1]);
        out[i].rvas.padReader[0] = static_cast<uint32_t>(p.padReaderRvas[0]);
        out[i].rvas.padReader[1] = static_cast<uint32_t>(p.padReaderRvas[1]);
        out[i].rvas.padReader[2] = static_cast<uint32_t>(p.padReaderRvas[2]);
        out[i].rvas.padReader[3] = static_cast<uint32_t>(p.padReaderRvas[3]);
    }
    return out;
}

inline edpe::rva_resolver::StationOptResolveResult resolveStationOptHooks(
    const edpe::rva_resolver::PeImageView& view,
    const edpe::rva_resolver::StationOptRvaSet* cachedSetOpt,
    bool allowRuntimeScan) noexcept {
    const auto profiles = stationOptResolverProfiles();
    const auto specs = stationOptHookSpecs();
    return edpe::rva_resolver::resolveStationOptAtomic(
        view, cachedSetOpt, profiles.data(), profiles.size(), specs, allowRuntimeScan,
        /*tier1RequireMaskedPatterns=*/false);
}

// ============================================================================
// Runtime Hook Callbacks & SEH-Guarded Engine Memory Helpers
// ============================================================================

struct HookCallbacks {
    // Returns true if the record should be culled (zeroing admitted + viewMask under SEH).
    bool (*afterStore)(uintptr_t renderCtx, uintptr_t record, uintptr_t node, uintptr_t currentRig) = nullptr;
    // Returns true if the rig should be vetoed (off-screen emulation without calling original).
    bool (*rigVeto)(uintptr_t rig, uintptr_t poseCtx) = nullptr;
    // Returns true if direct producer-B call should be skipped.
    bool (*producerBVeto)(uintptr_t record, uintptr_t owner) = nullptr;
    // Invoked after r0..r3 original returns with SEH-read owner fields.
    void (*padReader)(uintptr_t padObj, int readerIdx, int retCode, const PadOwnerFields& fields) = nullptr;
};

bool installHooks(const HookCallbacks& cb) noexcept;
void uninstallHooks() noexcept;
bool areHooksInstalled() noexcept;

void setStoreGate(bool open) noexcept;
void setRigVetoGate(bool open) noexcept;
void setProducerBGate(bool open) noexcept;
void setPadGate(bool open) noexcept;

// Canonical Windows x64 user-mode address range guard (blocks float/hash non-pointers before SEH).
inline constexpr uintptr_t kMinUserPtr = 0x10000ull;
inline constexpr uintptr_t kMaxUserPtr = 0x00007FFFFFFFFFFFull;

inline constexpr bool isValidUserPtr(uintptr_t addr) noexcept {
    return addr >= kMinUserPtr && addr <= kMaxUserPtr;
}

// Per-site SEH fault attribution for fast diagnosis of Cobra struct/offset drift.
enum class SehFaultSite : uint8_t {
    kOther = 0,
    kStoreNode = 1,
    kNodeTextPtr = 2,
    kNodeTextHead = 3,
    kNodeTextStr = 4,
    kRecordSphere = 5,
    kPadOwner = 6,
    kRenderCtxCam = 7,
    kCullWrite = 8,
    kRigOffscreen = 9,
    kCount = 10,
};

struct StoreProbeSample {
    bool valid = false;
    uintptr_t a1 = 0;
    uintptr_t a2 = 0;
    uintptr_t a3 = 0;
    uintptr_t a4 = 0;
    uintptr_t a5 = 0;
    uintptr_t node = 0;
    uintptr_t renderCtxPtr = 0;
    bool hasLiveCam = false;
    Vec3 liveCam{};
};

// Pure hook gate policy: guarantees zero per-record overhead in space, on planets, menus, or on foot.
struct HookGatePlan {
    bool storeGate = false;
    bool rigVetoGate = false;
    bool producerBGate = false;
    bool padGate = false;
};

inline constexpr HookGatePlan computeHookGatePlan(
    bool enabled,
    bool statusKnown,
    bool docked,
    bool aboard,
    bool sealed,
    bool faultTripped,
    bool mapGuiFocus = false) noexcept {
    HookGatePlan p{};
    if (!enabled) return p;
    p.padGate = (!statusKnown || docked);
    if (faultTripped || mapGuiFocus) {
        return p;
    }
    p.storeGate = statusKnown && docked && aboard;
    p.rigVetoGate = p.storeGate && sealed;
    p.producerBGate = p.storeGate && sealed;
    return p;
}

uintptr_t currentThreadRig() noexcept;
uint64_t getSehFaultCount() noexcept;
uint64_t getSehFaultSiteCount(SehFaultSite site) noexcept;
StoreProbeSample getStoreProbeSample() noexcept;

// Isolated SEH memory read helpers (no C++ destructors in __try frames).
bool sehReadBytes(uintptr_t addr, void* outBuf, size_t len, SehFaultSite site = SehFaultSite::kOther) noexcept;
bool sehReadPtr(uintptr_t addr, uintptr_t& outPtr, SehFaultSite site = SehFaultSite::kOther) noexcept;
bool sehReadU32(uintptr_t addr, uint32_t& outVal, SehFaultSite site = SehFaultSite::kOther) noexcept;
bool sehReadVec3(uintptr_t addr, Vec3& outVec, SehFaultSite site = SehFaultSite::kOther) noexcept;
bool sehReadCString(uintptr_t addr, char* outBuf, size_t maxLen, SehFaultSite site = SehFaultSite::kOther) noexcept;
bool sehCullRecord(uintptr_t recordAddr) noexcept;

} // namespace edpe::station_opt
