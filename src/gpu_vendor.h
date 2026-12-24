#pragma once

#include <cstddef>
#include <cstdint>
#include <cwctype>

namespace edpe {

enum class GpuVendor : uint8_t {
    Unknown = 0,
    Nvidia = 1,
    Amd = 2,
    Intel = 3,
    Other = 4,
};

inline const wchar_t* gpuVendorNameW(GpuVendor vendor) {
    switch (vendor) {
    case GpuVendor::Nvidia: return L"NVIDIA";
    case GpuVendor::Amd:    return L"AMD";
    case GpuVendor::Intel:  return L"Intel";
    case GpuVendor::Other:  return L"Other";
    default:                return L"Unknown";
    }
}

namespace detail {

inline bool isAsciiAlphaNum(wchar_t c) {
    return (c >= L'a' && c <= L'z') || (c >= L'A' && c <= L'Z') || (c >= L'0' && c <= L'9');
}

inline bool containsCaseInsensitive(const wchar_t* haystack, const wchar_t* needle, bool wholeWord = false) {
    if (!haystack || !needle || !needle[0]) return false;
    size_t needleLen = 0;
    while (needle[needleLen] != L'\0') ++needleLen;

    for (size_t i = 0; haystack[i] != L'\0'; ++i) {
        size_t j = 0;
        while (j < needleLen && haystack[i + j] != L'\0' &&
               std::towlower(haystack[i + j]) == std::towlower(needle[j])) {
            ++j;
        }
        if (j == needleLen) {
            if (!wholeWord) return true;
            const bool leftOk = (i == 0) || !isAsciiAlphaNum(haystack[i - 1]);
            const bool rightOk = (haystack[i + j] == L'\0') || !isAsciiAlphaNum(haystack[i + j]);
            if (leftOk && rightOk) return true;
        }
    }
    return false;
}

inline int& internalVramQueryDepth() noexcept {
    thread_local int depth = 0;
    return depth;
}

} // namespace detail

// Classify the real GPU vendor, guarding against DXVK's Elite Dangerous profile
// and DXVK_ENABLE_NVAPI=1 spoofing DXGI_ADAPTER_DESC::VendorId to 0x10DE (NVIDIA)
// on AMD GPUs.
inline GpuVendor classifyGpuVendor(uint32_t vendorId, uint32_t deviceId,
                                   const wchar_t* description, bool isWine) {
    // Known DXVK/Proton spoofed AMD device IDs under Wine, even if description is also spoofed.
    if (isWine && vendorId == 0x10DEu && deviceId == 0x1586u) {
        return GpuVendor::Amd;
    }

    // Check adapter description case-insensitively before trusting PCI VendorId.
    if (description && description[0] != L'\0') {
        if (detail::containsCaseInsensitive(description, L"radeon") ||
            detail::containsCaseInsensitive(description, L"amd", true)) {
            return GpuVendor::Amd;
        }
        if (detail::containsCaseInsensitive(description, L"nvidia") ||
            detail::containsCaseInsensitive(description, L"geforce") ||
            detail::containsCaseInsensitive(description, L"quadro") ||
            detail::containsCaseInsensitive(description, L"rtx", true)) {
            return GpuVendor::Nvidia;
        }
        if (detail::containsCaseInsensitive(description, L"intel") ||
            detail::containsCaseInsensitive(description, L"arc", true)) {
            return GpuVendor::Intel;
        }
    }

    // Fall back to PCI VendorId.
    if (vendorId == 0x1002u || vendorId == 0x1022u) return GpuVendor::Amd;
    if (vendorId == 0x10DEu) return GpuVendor::Nvidia;
    if (vendorId == 0x8086u) return GpuVendor::Intel;
    if (vendorId == 0u && (!description || description[0] == L'\0')) return GpuVendor::Unknown;
    return GpuVendor::Other;
}

// Returns true under Wine/Proton when DXVK's Elite Dangerous profile spoofs an AMD GPU's
// PCI VendorId to 0x10DE (NVIDIA), which prevents AMD FidelityFX FSR 4 from initializing.
inline bool isDxvkAmdVendorSpoofed(uint32_t vendorId, uint32_t deviceId,
                                   const wchar_t* description, bool isWine) {
    return isWine && vendorId == 0x10DEu &&
           classifyGpuVendor(vendorId, deviceId, description, isWine) == GpuVendor::Amd;
}

// Minimum VRAM budget floor (256 MiB) for opt-in [Linux] VramHeadroomMB clamping.
inline constexpr uint64_t kMinVramBudgetFloorBytes = 256ULL * 1024ULL * 1024ULL;

// Subtracts opt-in Wine/Proton VRAM headroom from DXGI_QUERY_VIDEO_MEMORY_INFO::Budget
// without underflowing or dropping below a safe floor. headroomMB == 0 is an exact no-op.
inline uint64_t applyLinuxVramHeadroomBytes(uint64_t budgetBytes, uint32_t headroomMB) noexcept {
    if (headroomMB == 0u || budgetBytes == 0u) {
        return budgetBytes;
    }
    const uint64_t headroomBytes = static_cast<uint64_t>(headroomMB) * 1024ULL * 1024ULL;
    const uint64_t floorBytes = (budgetBytes < kMinVramBudgetFloorBytes) ? budgetBytes : kMinVramBudgetFloorBytes;
    if (headroomBytes >= budgetBytes || (budgetBytes - headroomBytes) < floorBytes) {
        return floorBytes;
    }
    return budgetBytes - headroomBytes;
}

// TLS re-entrancy guard so EDPE's own IDXGIAdapter3::QueryVideoMemoryInfo calls
// (e.g. PerfTracker overlay) bypass the PLAT-01 Cobra VRAM observer/headroom hook.
struct ScopedInternalVramQueryGuard {
    ScopedInternalVramQueryGuard() noexcept {
        ++detail::internalVramQueryDepth();
    }
    ~ScopedInternalVramQueryGuard() noexcept {
        --detail::internalVramQueryDepth();
    }
    ScopedInternalVramQueryGuard(const ScopedInternalVramQueryGuard&) = delete;
    ScopedInternalVramQueryGuard& operator=(const ScopedInternalVramQueryGuard&) = delete;
};

inline bool isInsideInternalVramQuery() noexcept {
    return detail::internalVramQueryDepth() > 0;
}

} // namespace edpe
