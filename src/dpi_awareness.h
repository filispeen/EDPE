#pragma once

#include <cstdint>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace edpe {

enum class DpiAwarenessOutcome : uint8_t {
    kSkippedDisabled = 0,
    kSkippedWine = 1,
    kSkippedUnsupported = 2,
    kAlreadyAware = 3,
    kApplied = 4,
    kFailed = 5,
};

inline const char* dpiAwarenessOutcomeName(DpiAwarenessOutcome outcome) noexcept {
    switch (outcome) {
    case DpiAwarenessOutcome::kSkippedDisabled:    return "skipped (disabled)";
    case DpiAwarenessOutcome::kSkippedWine:        return "skipped (wine)";
    case DpiAwarenessOutcome::kSkippedUnsupported: return "skipped (unsupported)";
    case DpiAwarenessOutcome::kAlreadyAware:       return "already-aware";
    case DpiAwarenessOutcome::kApplied:            return "applied";
    case DpiAwarenessOutcome::kFailed:             return "failed";
    default:                                       return "unknown";
    }
}

inline const wchar_t* dpiAwarenessOutcomeWideName(DpiAwarenessOutcome outcome) noexcept {
    switch (outcome) {
    case DpiAwarenessOutcome::kSkippedDisabled:    return L"skipped (disabled)";
    case DpiAwarenessOutcome::kSkippedWine:        return L"skipped (wine)";
    case DpiAwarenessOutcome::kSkippedUnsupported: return L"skipped (unsupported)";
    case DpiAwarenessOutcome::kAlreadyAware:       return L"already-aware";
    case DpiAwarenessOutcome::kApplied:            return L"applied";
    case DpiAwarenessOutcome::kFailed:             return L"failed";
    default:                                       return L"unknown";
    }
}

#ifdef _WIN32
using DpiAwarenessContextHandle = void*;
using SetProcessDpiAwarenessContextFn = BOOL(WINAPI*)(DpiAwarenessContextHandle);
using GetLastErrorFn = DWORD(WINAPI*)();

// Matches Windows SDK DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE ((DPI_AWARENESS_CONTEXT)-3).
inline constexpr DpiAwarenessContextHandle perMonitorAwareContext() noexcept {
    return reinterpret_cast<DpiAwarenessContextHandle>(static_cast<intptr_t>(-3));
}

struct DpiAwarenessResult {
    DpiAwarenessOutcome outcome = DpiAwarenessOutcome::kSkippedUnsupported;
    DWORD lastError = 0u;
    bool invoked = false;
};

// Pure policy wrapper for PRES-04 early Per-Monitor DPI awareness.
// Testable with injected SetProcessDpiAwarenessContext / GetLastError pointers.
inline DpiAwarenessResult applyEarlyPerMonitorDpiAwarenessWith(
    bool enabled,
    bool isWine,
    SetProcessDpiAwarenessContextFn setFn,
    GetLastErrorFn getLastErrorFn = &GetLastError) noexcept {
    DpiAwarenessResult res{};
    if (!enabled) {
        res.outcome = DpiAwarenessOutcome::kSkippedDisabled;
        return res;
    }
    if (isWine) {
        res.outcome = DpiAwarenessOutcome::kSkippedWine;
        return res;
    }
    if (!setFn) {
        res.outcome = DpiAwarenessOutcome::kSkippedUnsupported;
        return res;
    }

    res.invoked = true;
    if (setFn(perMonitorAwareContext()) != FALSE) {
        res.outcome = DpiAwarenessOutcome::kApplied;
        res.lastError = 0u;
        return res;
    }

    const DWORD err = getLastErrorFn ? getLastErrorFn() : 0u;
    res.lastError = err;
    if (err == ERROR_ACCESS_DENIED) {
        res.outcome = DpiAwarenessOutcome::kAlreadyAware;
        return res;
    }
    res.outcome = DpiAwarenessOutcome::kFailed;
    return res;
}

// Dynamically resolves user32!SetProcessDpiAwarenessContext and applies
// DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE once before game window creation.
// Strict no-op when !enabled, under Wine/Proton, pre-Win10 1703, or already DPI-aware.
inline DpiAwarenessResult applyEarlyPerMonitorDpiAwareness(bool enabled, bool isWine) noexcept {
    if (!enabled) {
        return {DpiAwarenessOutcome::kSkippedDisabled, 0u, false};
    }
    if (isWine) {
        return {DpiAwarenessOutcome::kSkippedWine, 0u, false};
    }
    HMODULE user32 = GetModuleHandleW(L"user32.dll");
    SetProcessDpiAwarenessContextFn fn = user32
        ? reinterpret_cast<SetProcessDpiAwarenessContextFn>(
              GetProcAddress(user32, "SetProcessDpiAwarenessContext"))
        : nullptr;
    return applyEarlyPerMonitorDpiAwarenessWith(enabled, isWine, fn, &GetLastError);
}
#endif

} // namespace edpe
