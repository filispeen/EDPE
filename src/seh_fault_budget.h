#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwchar>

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

struct FaultLocation {
    uint32_t exceptionCode = 0u;
    uintptr_t instructionAddr = 0u;
    char moduleName[64]{};
    uint64_t moduleOffset = 0u;
    bool hasAccessInfo = false;
    uint32_t accessType = 0u; // 0 = read, 1 = write, 8 = DEP
    uintptr_t targetAddr = 0u;
};

using FaultLogCallback = void (*)(const char* site, const FaultLocation& loc, bool nowTripped);

namespace detail {

inline void copyModuleBaseName(char (&dst)[64], const char* path) noexcept {
    const char* src = "<unknown>";
    if (path && path[0] != '\0') {
        const char* base = path;
        for (const char* p = path; *p != '\0'; ++p) {
            if (*p == '\\' || *p == '/') {
                base = p + 1;
            }
        }
        if (*base != '\0') {
            src = base;
        }
    }
    size_t i = 0u;
    for (; i + 1u < sizeof(dst) && src[i] != '\0'; ++i) {
        dst[i] = src[i];
    }
    dst[i] = '\0';
}

inline void widenAscii(wchar_t* dst, size_t cap, const char* src) noexcept {
    if (!dst || cap == 0u) return;
    if (!src) {
        dst[0] = L'\0';
        return;
    }
    size_t i = 0u;
    for (; i + 1u < cap && src[i] != '\0'; ++i) {
        dst[i] = static_cast<wchar_t>(static_cast<unsigned char>(src[i]));
    }
    dst[i] = L'\0';
}

} // namespace detail

inline FaultLocation resolveFaultLocation(
    uint32_t code,
    const void* exceptionAddress,
    bool hasAccessInfo = false,
    uint32_t accessType = 0u,
    uintptr_t targetAddr = 0u) noexcept {
    FaultLocation loc{};
    loc.exceptionCode = code;
    loc.instructionAddr = reinterpret_cast<uintptr_t>(exceptionAddress);
    detail::copyModuleBaseName(loc.moduleName, nullptr);
    loc.moduleOffset = 0u;
    loc.hasAccessInfo = hasAccessInfo;
    loc.accessType = accessType;
    loc.targetAddr = targetAddr;

#ifdef _WIN32
    if (exceptionAddress != nullptr) {
        HMODULE hMod = nullptr;
        if (GetModuleHandleExA(
                GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                reinterpret_cast<LPCSTR>(exceptionAddress),
                &hMod) &&
            hMod != nullptr) {
            const uintptr_t baseAddr = reinterpret_cast<uintptr_t>(hMod);
            if (loc.instructionAddr >= baseAddr) {
                loc.moduleOffset = static_cast<uint64_t>(loc.instructionAddr - baseAddr);
            }
            char pathBuf[MAX_PATH]{};
            const DWORD len = GetModuleFileNameA(hMod, pathBuf, static_cast<DWORD>(sizeof(pathBuf)));
            if (len > 0u && len < sizeof(pathBuf)) {
                detail::copyModuleBaseName(loc.moduleName, pathBuf);
            }
        }
    }
#endif
    return loc;
}

inline const wchar_t* accessTypeName(bool hasAccessInfo, uint32_t accessType) noexcept {
    if (!hasAccessInfo) return L"none";
    switch (accessType) {
    case 0u: return L"read";
    case 1u: return L"write";
    case 8u: return L"dep";
    default: return L"other";
    }
}

inline void formatFaultBudgetMessage(
    wchar_t* out,
    size_t cap,
    const char* site,
    const FaultLocation& loc,
    uint32_t count,
    uint32_t maxFaults,
    bool tripped) noexcept {
    if (!out || cap == 0u) return;
    wchar_t siteW[64]{};
    wchar_t modW[64]{};
    detail::widenAscii(siteW, 64u, site ? site : "unknown");
    detail::widenAscii(modW, 64u, loc.moduleName[0] != '\0' ? loc.moduleName : "<unknown>");
    const wchar_t* avOp = accessTypeName(loc.hasAccessInfo, loc.accessType);
    const unsigned long long avAddr = loc.hasAccessInfo
        ? static_cast<unsigned long long>(loc.targetAddr)
        : 0ull;
    std::swprintf(
        out,
        cap,
        L"EDPE: SEH fault at site=%ls code=0x%08X ip=%ls+0x%llX av=%ls@0x%llX (count=%u/%u, tripped=%d)",
        siteW,
        static_cast<unsigned>(loc.exceptionCode),
        modW,
        static_cast<unsigned long long>(loc.moduleOffset),
        avOp,
        avAddr,
        static_cast<unsigned>(count),
        static_cast<unsigned>(maxFaults),
        tripped ? 1 : 0);
}

// Per-site SEH fault budget supporting either session-wide counting (windowMs == 0)
// or sliding-window counting (windowMs > 0). Hot path is a single relaxed atomic load.
class FaultBudget {
public:
    static constexpr size_t kMaxWindowSlots = 32u;

    explicit FaultBudget(const char* siteName, uint32_t maxFaults, uint64_t windowMs = 0u) noexcept
        : siteName_(siteName ? siteName : "unknown"),
          maxFaults_(maxFaults > 0u ? maxFaults : 1u),
          windowMs_(windowMs) {}

    bool isTripped() const noexcept {
        return tripped_.load(std::memory_order_relaxed);
    }

    uint32_t faultCount() const noexcept {
        return faultCount_.load(std::memory_order_relaxed);
    }

    uint32_t maxFaults() const noexcept { return maxFaults_; }
    uint64_t windowMs() const noexcept { return windowMs_; }
    const char* siteName() const noexcept { return siteName_; }

    bool consumeFirstLogFlag() noexcept {
        return !firstLogged_.exchange(true, std::memory_order_acq_rel);
    }

    bool consumeTrippedLogFlag() noexcept {
        return !trippedLogged_.exchange(true, std::memory_order_acq_rel);
    }

    bool recordFault(const FaultLocation& loc, uint64_t nowMs) noexcept {
        lock();
        lastLocation_ = loc;
        const uint32_t total = faultCount_.fetch_add(1u, std::memory_order_relaxed) + 1u;
        if (windowMs_ == 0u) {
            if (total >= maxFaults_) {
                tripped_.store(true, std::memory_order_release);
            }
        } else {
            const size_t cap = (maxFaults_ <= kMaxWindowSlots)
                ? static_cast<size_t>(maxFaults_)
                : kMaxWindowSlots;
            timestamps_[head_] = nowMs;
            head_ = (head_ + 1u) % cap;
            if (windowCount_ < cap) {
                ++windowCount_;
            }
            size_t recent = 0u;
            for (size_t i = 0u; i < windowCount_; ++i) {
                if (nowMs >= timestamps_[i] && (nowMs - timestamps_[i]) <= windowMs_) {
                    ++recent;
                }
            }
            if (recent >= cap) {
                tripped_.store(true, std::memory_order_release);
            }
        }
        const bool tripped = tripped_.load(std::memory_order_acquire);
        unlock();
        return tripped;
    }

    FaultLocation lastLocation() const noexcept {
        lock();
        const FaultLocation copy = lastLocation_;
        unlock();
        return copy;
    }

    void reset() noexcept {
        lock();
        timestamps_.fill(0u);
        head_ = 0u;
        windowCount_ = 0u;
        lastLocation_ = FaultLocation{};
        faultCount_.store(0u, std::memory_order_relaxed);
        firstLogged_.store(false, std::memory_order_relaxed);
        trippedLogged_.store(false, std::memory_order_relaxed);
        tripped_.store(false, std::memory_order_release);
        unlock();
    }

private:
    void lock() const noexcept {
        while (spin_.test_and_set(std::memory_order_acquire)) {
        }
    }

    void unlock() const noexcept {
        spin_.clear(std::memory_order_release);
    }

    const char* siteName_;
    uint32_t maxFaults_;
    uint64_t windowMs_;
    std::atomic<bool> tripped_{false};
    std::atomic<bool> firstLogged_{false};
    std::atomic<bool> trippedLogged_{false};
    std::atomic<uint32_t> faultCount_{0u};
    mutable std::atomic_flag spin_ = ATOMIC_FLAG_INIT;
    std::array<uint64_t, kMaxWindowSlots> timestamps_{};
    size_t head_ = 0u;
    size_t windowCount_ = 0u;
    FaultLocation lastLocation_{};
};

namespace detail {

#ifdef _MSC_VER
inline LONG sehFaultFilter(EXCEPTION_POINTERS* ep, FaultLocation* outLoc) noexcept {
    if (!ep || !ep->ExceptionRecord) {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    const EXCEPTION_RECORD* rec = ep->ExceptionRecord;
    const DWORD code = rec->ExceptionCode;
    // Never swallow debugger breakpoints or single-step traps.
    if (code == EXCEPTION_BREAKPOINT || code == EXCEPTION_SINGLE_STEP) {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    // Only intercept hardware / OS-level SEH faults (leave C++ EH 0xE06D7363 to C++ handlers).
    if (code == 0xE06D7363u) {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    const bool hasAccess =
        (code == EXCEPTION_ACCESS_VIOLATION || code == EXCEPTION_IN_PAGE_ERROR) &&
        rec->NumberParameters >= 2u;
    const uint32_t accessType = hasAccess ? static_cast<uint32_t>(rec->ExceptionInformation[0]) : 0u;
    const uintptr_t targetAddr = hasAccess ? static_cast<uintptr_t>(rec->ExceptionInformation[1]) : 0u;
    if (outLoc) {
        *outLoc = resolveFaultLocation(
            static_cast<uint32_t>(code),
            rec->ExceptionAddress,
            hasAccess,
            accessType,
            targetAddr);
    }
    return EXCEPTION_EXECUTE_HANDLER;
}
#endif

// Strictly POD-only frame: no local C++ objects with non-trivial destructors (MSVC C2712-safe).
inline bool invokeSehRaw(void (*fn)(void*), void* ctx, FaultLocation* outLoc) noexcept {
#ifdef _MSC_VER
    __try {
        fn(ctx);
        return true;
    } __except (sehFaultFilter(GetExceptionInformation(), outLoc)) {
        return false;
    }
#else
    (void)outLoc;
    fn(ctx);
    return true;
#endif
}

} // namespace detail

inline bool runWithSehBudget(
    FaultBudget& budget,
    void (*fn)(void*),
    void* ctx,
    FaultLogCallback onFaultLog = nullptr) noexcept {
    if (!fn || budget.isTripped()) {
        return false;
    }
    FaultLocation loc{};
    if (detail::invokeSehRaw(fn, ctx, &loc)) {
        return true;
    }
#ifdef _WIN32
    const uint64_t nowMs = GetTickCount64();
#else
    const uint64_t nowMs = 0u;
#endif
    const bool nowTripped = budget.recordFault(loc, nowMs);
    if (onFaultLog) {
        const bool logFirst = budget.consumeFirstLogFlag();
        const bool logTrip = nowTripped && budget.consumeTrippedLogFlag();
        if (logFirst || logTrip) {
            onFaultLog(budget.siteName(), loc, nowTripped);
        }
    }
    return false;
}

} // namespace edpe
