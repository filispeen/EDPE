#pragma once

#include "station_opt_core.h"
#include "station_opt_pad_core.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace edpe::station_opt {

// ============================================================================
// Elite Dangerous 4.5.0.0 (build 337337) Engine RVAs & Prologue/Witness Pins
// ============================================================================

inline constexpr uintptr_t kStoreHookRva = 0x439F860ull;
inline constexpr std::array<uint8_t, 16> kStoreProloguePin = {
    0x40, 0x55, 0x53, 0x56, 0x57, 0x41, 0x56, 0x41,
    0x57, 0x48, 0x8D, 0xAC, 0x24, 0x68, 0xFE, 0xFF
};

inline constexpr size_t kStoreWitnessArg5Off        = 0x439F889ull - kStoreHookRva; // 0x029
inline constexpr size_t kStoreWitnessNode18Off      = 0x439F8BDull - kStoreHookRva; // 0x05D
inline constexpr size_t kStoreWitnessAdmitted234Off = 0x439FE27ull - kStoreHookRva; // 0x5C7
inline constexpr size_t kStoreWitnessViewMask208Off = 0x439FE3Dull - kStoreHookRva; // 0x5DD
inline constexpr size_t kStoreMinVerifySpan         = kStoreWitnessViewMask208Off + 12u;

inline constexpr std::array<uintptr_t, 4> kPadReaderRvas = {
    0x12F0520ull, // r0
    0x12F79F0ull, // r1
    0x12F7850ull, // r2
    0x12F7D90ull, // r3
};
inline constexpr std::array<uint8_t, 6> kPadProloguePin = {
    0x40, 0x53, 0x48, 0x83, 0xEC, 0x20
};

inline constexpr uintptr_t kRigVetoHookRva = 0x43A8840ull;
inline constexpr std::array<uintptr_t, 2> kProducerBVetoRvas = {
    0x43A0620ull,
    0x370D280ull,
};

// Internal Cobra struct offsets (build 337337)
inline constexpr size_t kRecordNodeOffset       = 0x18u;
inline constexpr size_t kRecordViewMaskOffset   = 0x208u;
inline constexpr size_t kRecordAdmittedOffset   = 0x234u;
inline constexpr size_t kRigOffscreenStateOff   = 0x3A8u;
inline constexpr size_t kRenderCtxView0Origin   = 0x40u + 0x540u;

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

uintptr_t currentThreadRig() noexcept;
uint64_t getSehFaultCount() noexcept;

// Isolated SEH memory read helpers (no C++ destructors in __try frames).
bool sehReadBytes(uintptr_t addr, void* outBuf, size_t len) noexcept;
bool sehReadPtr(uintptr_t addr, uintptr_t& outPtr) noexcept;
bool sehReadU32(uintptr_t addr, uint32_t& outVal) noexcept;
bool sehReadVec3(uintptr_t addr, Vec3& outVec) noexcept;
bool sehReadCString(uintptr_t addr, char* outBuf, size_t maxLen) noexcept;
bool sehCullRecord(uintptr_t recordAddr) noexcept;

} // namespace edpe::station_opt
