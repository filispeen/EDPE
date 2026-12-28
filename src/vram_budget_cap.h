#pragma once

#include <cstdint>
#include <cwchar>
#include <cwctype>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace edpe::vram_cap {

inline constexpr uint64_t kMiB = 1024ull * 1024ull;
inline constexpr uint64_t kGiB = 1024ull * kMiB;
inline constexpr uint64_t kMinVramFloorBytes = 4096ull * kMiB;
inline constexpr uint64_t kAutoBypassThresholdBytes = 16ull * kGiB;
inline constexpr uint32_t kDefaultBaseModReserveMB = 512u;
inline constexpr uint32_t kDefaultFgActiveReserveMB = 384u;
inline constexpr uint32_t kMaxManualReserveMB = 65536u;

struct VramCapConfig {
    bool enabled = true;
    uint32_t manualReserveMB = 0u; // 0 = Auto, >0 = manual override (forces cap even on >= 16 GiB)
    bool fgActive = false;
    uint32_t baseModReserveMB = kDefaultBaseModReserveMB;
    uint32_t fgActiveReserveMB = kDefaultFgActiveReserveMB;
};

// Returns true iff retAddr falls inside the half-open main-module span [imageBase, imageEnd).
inline constexpr bool isCallerInGameModule(uintptr_t retAddr,
                                           uintptr_t imageBase,
                                           uintptr_t imageEnd) noexcept {
    return imageBase != 0u &&
           imageEnd > imageBase &&
           retAddr >= imageBase &&
           retAddr < imageEnd;
}

inline constexpr uint64_t computeReserveBytes(const VramCapConfig& cfg) noexcept {
    if (cfg.manualReserveMB > 0u) {
        return static_cast<uint64_t>(cfg.manualReserveMB) * kMiB;
    }
    const uint64_t reserveMB =
        static_cast<uint64_t>(cfg.baseModReserveMB) +
        (cfg.fgActive ? static_cast<uint64_t>(cfg.fgActiveReserveMB) : 0ull);
    return reserveMB * kMiB;
}

// Computes the capped DedicatedVideoMemory reported to EliteDangerous64.exe.
// - Never modifies when disabled or when physical VRAM <= 4096 MiB.
// - Auto-bypasses when physical VRAM >= 16 GiB and manualReserveMB == 0.
// - Clamps capped output to a hard 4096 MiB floor.
inline constexpr uint64_t computeCappedVramBytes(uint64_t physicalVramBytes,
                                                 const VramCapConfig& cfg) noexcept {
    if (!cfg.enabled || physicalVramBytes <= kMinVramFloorBytes) {
        return physicalVramBytes;
    }
    if (cfg.manualReserveMB == 0u && physicalVramBytes >= kAutoBypassThresholdBytes) {
        return physicalVramBytes;
    }
    const uint64_t reserve = computeReserveBytes(cfg);
    if (reserve >= physicalVramBytes || (physicalVramBytes - reserve) < kMinVramFloorBytes) {
        return kMinVramFloorBytes;
    }
    return physicalVramBytes - reserve;
}

// Parses [Memory] VramReserveMB ("Auto" / "0" / empty / invalid -> 0u; positive base-10 clamped to kMaxManualReserveMB).
inline uint32_t parseVramReserveMB(const wchar_t* s) noexcept {
    if (!s) return 0u;
    while (*s && std::iswspace(*s)) ++s;
    if (!*s) return 0u;

    const wchar_t* end = s;
    while (*end) ++end;
    while (end > s && std::iswspace(*(end - 1))) --end;
    const size_t len = static_cast<size_t>(end - s);
    if (len == 0u) return 0u;

    if (len == 4u) {
        const auto lower = [](wchar_t ch) noexcept -> wchar_t {
            return (ch >= L'A' && ch <= L'Z') ? static_cast<wchar_t>(ch - L'A' + L'a') : ch;
        };
        if (lower(s[0]) == L'a' && lower(s[1]) == L'u' && lower(s[2]) == L't' && lower(s[3]) == L'o') {
            return 0u;
        }
    }

    uint64_t val = 0u;
    for (size_t i = 0u; i < len; ++i) {
        const wchar_t ch = s[i];
        if (ch < L'0' || ch > L'9') {
            return 0u;
        }
        val = val * 10u + static_cast<uint64_t>(ch - L'0');
        if (val >= kMaxManualReserveMB) {
            return kMaxManualReserveMB;
        }
    }
    return static_cast<uint32_t>(val);
}

#ifdef _WIN32

// Startup-only PE image bounds resolver for the main executable module.
// Never call from the IDXGIAdapter::GetDesc* hot path.
inline bool resolveCurrentProcessImageBounds(uintptr_t& outBase, uintptr_t& outEnd) noexcept {
    outBase = 0u;
    outEnd = 0u;

    HMODULE mainMod = GetModuleHandleW(nullptr);
    if (!mainMod) return false;

    const auto base = reinterpret_cast<uintptr_t>(mainMod);
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return false;
    if (dos->e_lfanew < static_cast<LONG>(sizeof(IMAGE_DOS_HEADER)) ||
        dos->e_lfanew >= 0x10000) {
        return false;
    }

    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + static_cast<size_t>(dos->e_lfanew));
    if (nt->Signature != IMAGE_NT_SIGNATURE) return false;

    const DWORD sizeOfImage = nt->OptionalHeader.SizeOfImage;
    if (sizeOfImage == 0u) return false;

    const uintptr_t end = base + static_cast<uintptr_t>(sizeOfImage);
    if (end <= base) return false;

    outBase = base;
    outEnd = end;
    return true;
}

#endif // _WIN32

} // namespace edpe::vram_cap
