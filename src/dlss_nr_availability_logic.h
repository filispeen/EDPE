#pragma once

#include <cstdint>
#include <cstdio>
#include <cstring>

namespace edpe {

// Pure, header-only availability state and reason formatting for user-staged nvngx_dlssnr.dll.
// Decouples availability classification and tooltip text from Win32 filesystem / LoadLibrary I/O.
enum class DlssNrAvailabilityStatus : uint8_t {
    Available = 0,
    MissingDll = 1,
    LoadOrInitFailed = 2,
    UnsupportedPlatform = 3,
};

struct DlssNrAvailabilityInfo {
    bool available = false;
    DlssNrAvailabilityStatus status = DlssNrAvailabilityStatus::MissingDll;
    char resolvedPath[260]{};
    char detectedDllVersion[64]{};
    char unavailableReason[256]{};
};

namespace detail {

inline void copyDlssNrStr(char* dst, size_t dstSize, const char* src) noexcept {
    if (!dst || dstSize == 0) return;
    if (!src) {
        dst[0] = '\0';
        return;
    }
    const size_t n = std::strlen(src);
    const size_t toCopy = (n < dstSize - 1) ? n : (dstSize - 1);
    std::memcpy(dst, src, toCopy);
    dst[toCopy] = '\0';
}

} // namespace detail

inline DlssNrAvailabilityInfo makeDlssNrAvailabilityInfo(
    DlssNrAvailabilityStatus status,
    const char* resolvedPath = nullptr,
    const char* detectedDllVersion = nullptr,
    const char* runtimeFailureDetail = nullptr) noexcept {
    DlssNrAvailabilityInfo info{};
    info.status = status;
    detail::copyDlssNrStr(info.resolvedPath, sizeof(info.resolvedPath), resolvedPath);
    detail::copyDlssNrStr(info.detectedDllVersion, sizeof(info.detectedDllVersion), detectedDllVersion);

    switch (status) {
    case DlssNrAvailabilityStatus::Available:
        info.available = true;
        info.unavailableReason[0] = '\0';
        break;

    case DlssNrAvailabilityStatus::MissingDll:
        info.available = false;
        if (resolvedPath && resolvedPath[0] != '\0') {
            std::snprintf(
                info.unavailableReason, sizeof(info.unavailableReason),
                "Neural Rendering unavailable: nvngx_dlssnr.dll not found (expected beside EliteDangerous64.exe, in dlssnr\\nvngx_dlssnr.dll, or via [NeuralRendering] LibraryPath; checked: %s).",
                resolvedPath);
        } else {
            detail::copyDlssNrStr(
                info.unavailableReason, sizeof(info.unavailableReason),
                "Neural Rendering unavailable: nvngx_dlssnr.dll not found. Place nvngx_dlssnr.dll beside EliteDangerous64.exe (or in dlssnr\\nvngx_dlssnr.dll) or set [NeuralRendering] LibraryPath in edpe.ini.");
        }
        break;

    case DlssNrAvailabilityStatus::LoadOrInitFailed:
        info.available = false;
        if (runtimeFailureDetail && runtimeFailureDetail[0] != '\0') {
            std::snprintf(
                info.unavailableReason, sizeof(info.unavailableReason),
                "Neural Rendering unavailable: nvngx_dlssnr.dll failed to load or initialize (%s).",
                runtimeFailureDetail);
        } else {
            detail::copyDlssNrStr(
                info.unavailableReason, sizeof(info.unavailableReason),
                "Neural Rendering unavailable: nvngx_dlssnr.dll failed to load or initialize.");
        }
        break;

    case DlssNrAvailabilityStatus::UnsupportedPlatform:
        info.available = false;
        if (runtimeFailureDetail && runtimeFailureDetail[0] != '\0') {
            std::snprintf(
                info.unavailableReason, sizeof(info.unavailableReason),
                "Neural Rendering unavailable: nvngx_dlssnr.dll is unsupported on this platform (%s).",
                runtimeFailureDetail);
        } else {
            detail::copyDlssNrStr(
                info.unavailableReason, sizeof(info.unavailableReason),
                "Neural Rendering unavailable: nvngx_dlssnr.dll is not supported under Wine/Proton.");
        }
        break;
    }

    return info;
}

} // namespace edpe
