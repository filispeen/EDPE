#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "log.h"
#include <cwchar>
#include <dxgi.h>
#include <mutex>
#endif

namespace edpe {

struct PhysicalCoreInfo {
    uint16_t group = 0u;
    uint64_t mask = 0u;
    uint8_t efficiencyClass = 0u;
};

struct L3CacheGroupInfo {
    uint16_t group = 0u;
    uint64_t mask = 0u;
    uint32_t cacheSizeBytes = 0u;
};

enum class TopologyKind : uint8_t {
    kUnknown = 0,
    kSymmetric = 1,
    kHybridPE = 2,
    kAsymmetricVcache = 3,
    kSymmetricMultiCcd = 4,
};

enum class ThreadAffinityMode : int {
    kOff = 0,
    kAuto = 1,
    kPreferSingleCcd = 2,
};

enum class ThreadAffinityOutcome : uint8_t {
    kSkippedDisabled = 0,
    kSkippedWine = 1,
    kSkippedSymmetric = 2,
    kSkippedUnsupported = 3,
    kSkippedProcessMask = 4,
    kPending = 5,
    kApplied = 6,
    kFailed = 7,
};

inline ThreadAffinityMode sanitizeThreadAffinityMode(int raw) noexcept {
    if (raw <= static_cast<int>(ThreadAffinityMode::kOff)) {
        return ThreadAffinityMode::kOff;
    }
    if (raw >= static_cast<int>(ThreadAffinityMode::kPreferSingleCcd)) {
        return ThreadAffinityMode::kPreferSingleCcd;
    }
    return static_cast<ThreadAffinityMode>(raw);
}

inline const char* topologyKindName(TopologyKind kind) noexcept {
    switch (kind) {
    case TopologyKind::kSymmetric:         return "symmetric";
    case TopologyKind::kHybridPE:          return "hybrid-P/E";
    case TopologyKind::kAsymmetricVcache:  return "asymmetric-V-Cache";
    case TopologyKind::kSymmetricMultiCcd: return "symmetric-multi-CCD";
    default:                               return "unknown";
    }
}

inline const char* threadAffinityOutcomeName(ThreadAffinityOutcome outcome) noexcept {
    switch (outcome) {
    case ThreadAffinityOutcome::kSkippedDisabled:    return "skipped (disabled)";
    case ThreadAffinityOutcome::kSkippedWine:        return "skipped (wine)";
    case ThreadAffinityOutcome::kSkippedSymmetric:   return "skipped (symmetric)";
    case ThreadAffinityOutcome::kSkippedUnsupported: return "skipped (unsupported)";
    case ThreadAffinityOutcome::kSkippedProcessMask: return "skipped (process mask)";
    case ThreadAffinityOutcome::kPending:            return "pending";
    case ThreadAffinityOutcome::kApplied:            return "applied";
    case ThreadAffinityOutcome::kFailed:             return "failed";
    default:                                         return "unknown";
    }
}

inline const char* threadAffinityModeName(ThreadAffinityMode mode) noexcept {
    switch (mode) {
    case ThreadAffinityMode::kOff:             return "Off";
    case ThreadAffinityMode::kAuto:            return "Auto (Hybrid/X3D)";
    case ThreadAffinityMode::kPreferSingleCcd: return "Prefer Single CCD";
    default:                                   return "Unknown";
    }
}

struct ThreadAffinityPlan {
    TopologyKind topology = TopologyKind::kUnknown;
    ThreadAffinityOutcome outcome = ThreadAffinityOutcome::kSkippedUnsupported;
    uint64_t preferredAffinityMask = 0u;
    uint8_t renderIdealCpu = 0u;
    uint8_t mainIdealCpu = 0u;
    uint32_t totalPhysicalCores = 0u;
    uint32_t preferredPhysicalCores = 0u;
    uint32_t l3GroupCount = 0u;
    bool shouldApply = false;
};

// Pure OS-independent ENG-05 Phase 1 topology analyzer and affinity planner.
// Strictly allocation-free (stack-bounded to 64 logical CPUs in Processor Group 0) so noexcept cannot terminate.
inline ThreadAffinityPlan analyzeCpuTopology(
    const std::vector<PhysicalCoreInfo>& rawCores,
    const std::vector<L3CacheGroupInfo>& rawL3Caches,
    uint64_t processAffinityMaskGroup0,
    ThreadAffinityMode mode,
    bool isWine) noexcept {
    static constexpr size_t kMaxGroup0Slots = 64u;
    ThreadAffinityPlan plan{};

    // First classify the unfiltered Group 0 hardware topology so status reporting and
    // kSkippedProcessMask detection stay accurate even when process affinity already narrows cores.
    std::array<PhysicalCoreInfo, kMaxGroup0Slots> hwCores{};
    size_t hwCoreCount = 0u;
    uint64_t seenHwBits = 0u;
    for (const auto& c : rawCores) {
        if (c.group != 0u) continue;
        const uint64_t cleanMask = c.mask & ~seenHwBits;
        if (cleanMask == 0u) continue;
        if (hwCoreCount >= kMaxGroup0Slots) break;
        seenHwBits |= cleanMask;
        hwCores[hwCoreCount++] = PhysicalCoreInfo{0u, cleanMask, c.efficiencyClass};
    }

    struct L3Entry {
        uint64_t mask = 0u;
        uint32_t sizeBytes = 0u;
        uint32_t physicalCoreCount = 0u;
    };
    auto collectL3 = [&](const PhysicalCoreInfo* coreArr, size_t coreCnt,
                         uint64_t filterMask,
                         std::array<L3Entry, kMaxGroup0Slots>& outArr) noexcept -> size_t {
        size_t outCnt = 0u;
        for (const auto& l3 : rawL3Caches) {
            if (l3.group != 0u) continue;
            const uint64_t effMask = l3.mask & filterMask;
            if (effMask == 0u) continue;
            bool dup = false;
            for (size_t i = 0u; i < outCnt; ++i) {
                if (outArr[i].mask == effMask) {
                    if (l3.cacheSizeBytes > outArr[i].sizeBytes) {
                        outArr[i].sizeBytes = l3.cacheSizeBytes;
                    }
                    dup = true;
                    break;
                }
            }
            if (dup) continue;
            uint32_t coreCount = 0u;
            for (size_t i = 0u; i < coreCnt; ++i) {
                if ((coreArr[i].mask & effMask) != 0u) {
                    ++coreCount;
                }
            }
            if (coreCount >= 1u && outCnt < kMaxGroup0Slots) {
                outArr[outCnt++] = L3Entry{effMask, l3.cacheSizeBytes, coreCount};
            }
        }
        std::sort(outArr.begin(), outArr.begin() + static_cast<ptrdiff_t>(outCnt),
                  [](const L3Entry& a, const L3Entry& b) noexcept {
                      return std::countr_zero(a.mask) < std::countr_zero(b.mask);
                  });
        return outCnt;
    };

    bool hwHybrid = false;
    bool hwAsymL3 = false;
    bool hwMultiCcd = false;
    if (hwCoreCount >= 2u) {
        uint8_t minHwEff = hwCores[0].efficiencyClass;
        uint8_t maxHwEff = hwCores[0].efficiencyClass;
        for (size_t i = 1u; i < hwCoreCount; ++i) {
            minHwEff = std::min(minHwEff, hwCores[i].efficiencyClass);
            maxHwEff = std::max(maxHwEff, hwCores[i].efficiencyClass);
        }
        hwHybrid = (maxHwEff > minHwEff);
        std::array<L3Entry, kMaxGroup0Slots> hwL3{};
        const size_t hwL3Count = collectL3(hwCores.data(), hwCoreCount, ~0ull, hwL3);
        if (hwL3Count >= 2u) {
            hwMultiCcd = true;
            uint32_t minS = hwL3[0].sizeBytes;
            uint32_t maxS = hwL3[0].sizeBytes;
            for (size_t i = 1u; i < hwL3Count; ++i) {
                minS = std::min(minS, hwL3[i].sizeBytes);
                maxS = std::max(maxS, hwL3[i].sizeBytes);
            }
            hwAsymL3 = (maxS > minS);
        }
        if (hwHybrid) {
            plan.topology = TopologyKind::kHybridPE;
        } else if (hwAsymL3) {
            plan.topology = TopologyKind::kAsymmetricVcache;
        } else if (hwMultiCcd) {
            plan.topology = TopologyKind::kSymmetricMultiCcd;
        } else {
            plan.topology = TopologyKind::kSymmetric;
        }
        plan.l3GroupCount = static_cast<uint32_t>(hwL3Count);
    }

    if (mode == ThreadAffinityMode::kOff) {
        plan.totalPhysicalCores = static_cast<uint32_t>(hwCoreCount);
        plan.outcome = ThreadAffinityOutcome::kSkippedDisabled;
        return plan;
    }
    if (isWine && mode == ThreadAffinityMode::kAuto) {
        plan.totalPhysicalCores = static_cast<uint32_t>(hwCoreCount);
        plan.outcome = ThreadAffinityOutcome::kSkippedWine;
        return plan;
    }
    if (processAffinityMaskGroup0 == 0u) {
        plan.outcome = ThreadAffinityOutcome::kSkippedUnsupported;
        return plan;
    }

    // Filter to Group 0, intersect with process affinity mask, and strip overlapping bits.
    std::array<PhysicalCoreInfo, kMaxGroup0Slots> cores{};
    size_t coreCount = 0u;
    uint64_t seenCoreBits = 0u;
    for (const auto& c : rawCores) {
        if (c.group != 0u) continue;
        const uint64_t effMask = (c.mask & processAffinityMaskGroup0) & ~seenCoreBits;
        if (effMask == 0u) continue;
        if (coreCount >= kMaxGroup0Slots) break;
        seenCoreBits |= effMask;
        cores[coreCount++] = PhysicalCoreInfo{0u, effMask, c.efficiencyClass};
    }
    std::sort(cores.begin(), cores.begin() + static_cast<ptrdiff_t>(coreCount),
              [](const PhysicalCoreInfo& a, const PhysicalCoreInfo& b) noexcept {
                  return std::countr_zero(a.mask) < std::countr_zero(b.mask);
              });
    plan.totalPhysicalCores = static_cast<uint32_t>(coreCount);
    if (coreCount < 2u) {
        plan.outcome = ThreadAffinityOutcome::kSkippedUnsupported;
        return plan;
    }

    uint64_t allAvailableMask = 0u;
    uint8_t minEff = cores[0].efficiencyClass;
    uint8_t maxEff = cores[0].efficiencyClass;
    for (size_t i = 0u; i < coreCount; ++i) {
        allAvailableMask |= cores[i].mask;
        minEff = std::min(minEff, cores[i].efficiencyClass);
        maxEff = std::max(maxEff, cores[i].efficiencyClass);
    }

    std::array<L3Entry, kMaxGroup0Slots> l3Groups{};
    const size_t l3Count = collectL3(cores.data(), coreCount, processAffinityMaskGroup0, l3Groups);
    plan.l3GroupCount = static_cast<uint32_t>(l3Count);

    uint32_t minL3Size = 0u;
    uint32_t maxL3Size = 0u;
    if (l3Count > 0u) {
        minL3Size = l3Groups[0].sizeBytes;
        maxL3Size = l3Groups[0].sizeBytes;
        for (size_t i = 1u; i < l3Count; ++i) {
            minL3Size = std::min(minL3Size, l3Groups[i].sizeBytes);
            maxL3Size = std::max(maxL3Size, l3Groups[i].sizeBytes);
        }
    }

    const bool modeAllowsHw =
        hwHybrid || hwAsymL3 ||
        (mode == ThreadAffinityMode::kPreferSingleCcd && hwMultiCcd);
    if (!modeAllowsHw) {
        plan.outcome = ThreadAffinityOutcome::kSkippedSymmetric;
        return plan;
    }

    std::array<PhysicalCoreInfo, kMaxGroup0Slots> preferred{};
    size_t prefCount = 0u;
    if (maxEff > minEff) {
        for (size_t i = 0u; i < coreCount; ++i) {
            if (cores[i].efficiencyClass == maxEff) {
                preferred[prefCount++] = cores[i];
            }
        }
        // If high-efficiency cores themselves span asymmetric L3 caches, pick one max-size L3 group.
        if (l3Count >= 2u && maxL3Size > minL3Size) {
            uint64_t bestL3Mask = 0u;
            for (size_t i = 0u; i < l3Count; ++i) {
                if (l3Groups[i].sizeBytes == maxL3Size) {
                    bestL3Mask = l3Groups[i].mask;
                    break;
                }
            }
            std::array<PhysicalCoreInfo, kMaxGroup0Slots> narrowed{};
            size_t narrowedCount = 0u;
            for (size_t i = 0u; i < prefCount; ++i) {
                if ((preferred[i].mask & bestL3Mask) != 0u) {
                    narrowed[narrowedCount++] = preferred[i];
                }
            }
            if (narrowedCount >= 2u) {
                preferred = narrowed;
                prefCount = narrowedCount;
            }
        }
    } else if (l3Count >= 2u && maxL3Size > minL3Size) {
        uint64_t bestL3Mask = 0u;
        for (size_t i = 0u; i < l3Count; ++i) {
            if (l3Groups[i].sizeBytes == maxL3Size) {
                bestL3Mask = l3Groups[i].mask;
                break; // lowest-mask tie-breaker when equal max size
            }
        }
        for (size_t i = 0u; i < coreCount; ++i) {
            if ((cores[i].mask & bestL3Mask) != 0u) {
                preferred[prefCount++] = cores[i];
            }
        }
    } else if (l3Count >= 2u) {
        size_t bestIdx = 0u;
        for (size_t i = 1u; i < l3Count; ++i) {
            if (l3Groups[i].physicalCoreCount > l3Groups[bestIdx].physicalCoreCount) {
                bestIdx = i;
            }
        }
        for (size_t i = 0u; i < coreCount; ++i) {
            if ((cores[i].mask & l3Groups[bestIdx].mask) != 0u) {
                preferred[prefCount++] = cores[i];
            }
        }
    } else {
        // Hardware is asymmetric/multi-CCD, but processAffinityMaskGroup0 already restricted us
        // to a single efficiency class / single CCD.
        plan.preferredPhysicalCores = static_cast<uint32_t>(coreCount);
        plan.preferredAffinityMask = allAvailableMask;
        plan.outcome = ThreadAffinityOutcome::kSkippedProcessMask;
        return plan;
    }

    plan.preferredPhysicalCores = static_cast<uint32_t>(prefCount);
    if (prefCount < 2u) {
        plan.outcome = ThreadAffinityOutcome::kSkippedUnsupported;
        return plan;
    }

    uint64_t prefMask = 0u;
    for (size_t i = 0u; i < prefCount; ++i) {
        prefMask |= preferred[i].mask;
    }
    plan.preferredAffinityMask = prefMask;

    if (prefMask == allAvailableMask) {
        plan.outcome = ThreadAffinityOutcome::kSkippedProcessMask;
        return plan;
    }

    plan.renderIdealCpu = static_cast<uint8_t>(std::countr_zero(preferred[0].mask));
    plan.mainIdealCpu = static_cast<uint8_t>(std::countr_zero(preferred[1].mask));
    plan.outcome = ThreadAffinityOutcome::kPending;
    plan.shouldApply = true;
    return plan;
}

#ifdef _WIN32

struct SavedThreadState {
    DWORD tid = 0u;
    DWORD_PTR prevMask = 0u;
    PROCESSOR_NUMBER prevIdeal{};
    bool hasIdeal = false;
    bool valid = false;
};

struct ThreadAffinityStatus {
    ThreadAffinityMode mode = ThreadAffinityMode::kAuto;
    ThreadAffinityPlan plan{};
    bool applied = false;
    DWORD renderTid = 0u;
    DWORD mainTid = 0u;
};

// ENG-05 Phase 1 runtime controller: OS-API-only Main/Render P-core or V-Cache CCD placement.
// Never holds persistent thread handles; restores original masks/ideal processors on clean shutdown.
class ThreadAffinityController {
public:
    static ThreadAffinityController& instance() noexcept {
        static ThreadAffinityController s_inst;
        return s_inst;
    }

    static bool querySystemTopology(std::vector<PhysicalCoreInfo>& outCores,
                                    std::vector<L3CacheGroupInfo>& outL3Caches,
                                    uint64_t& outProcessMaskGroup0) noexcept {
        try {
            outCores.clear();
            outL3Caches.clear();
            outProcessMaskGroup0 = 0u;

            DWORD_PTR procMask = 0u;
            DWORD_PTR sysMask = 0u;
            if (!GetProcessAffinityMask(GetCurrentProcess(), &procMask, &sysMask) || procMask == 0u) {
                return false;
            }
            outProcessMaskGroup0 = static_cast<uint64_t>(procMask);

            auto fetchRelationship = [](LOGICAL_PROCESSOR_RELATIONSHIP rel, std::vector<uint8_t>& buf) -> bool {
                DWORD len = 0u;
                for (int attempt = 0; attempt < 4; ++attempt) {
                    if (len == 0u) {
                        GetLogicalProcessorInformationEx(rel, nullptr, &len);
                        if (len == 0u || GetLastError() != ERROR_INSUFFICIENT_BUFFER) {
                            return false;
                        }
                    }
                    buf.resize(len);
                    DWORD actualLen = len;
                    if (GetLogicalProcessorInformationEx(
                            rel,
                            reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(buf.data()),
                            &actualLen) != FALSE) {
                        if (actualLen <= buf.size()) {
                            buf.resize(actualLen);
                        }
                        return true;
                    }
                    if (GetLastError() != ERROR_INSUFFICIENT_BUFFER || actualLen <= len) {
                        return false;
                    }
                    len = actualLen;
                }
                return false;
            };

            constexpr size_t kMinHeader =
                offsetof(SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX, Size) + sizeof(DWORD);
            constexpr size_t kProcMinSize =
                offsetof(SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX, Processor) +
                offsetof(PROCESSOR_RELATIONSHIP, GroupMask);
            constexpr size_t kCacheMinSize =
                offsetof(SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX, Cache) +
                sizeof(CACHE_RELATIONSHIP);

            std::vector<uint8_t> coreBuf;
            if (!fetchRelationship(RelationProcessorCore, coreBuf)) {
                return false;
            }
            size_t offset = 0u;
            while (offset + kMinHeader <= coreBuf.size()) {
                const auto* info = reinterpret_cast<const SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX*>(
                    coreBuf.data() + offset);
                if (info->Size < kMinHeader || info->Size > (coreBuf.size() - offset)) {
                    break;
                }
                if (info->Relationship == RelationProcessorCore && info->Size >= kProcMinSize) {
                    const auto& proc = info->Processor;
                    const size_t availBytes = static_cast<size_t>(info->Size) - kProcMinSize;
                    const size_t maxGroups = availBytes / sizeof(GROUP_AFFINITY);
                    const WORD groupCount = (proc.GroupCount <= maxGroups)
                        ? proc.GroupCount : static_cast<WORD>(maxGroups);
                    for (WORD g = 0u; g < groupCount; ++g) {
                        const auto& gm = proc.GroupMask[g];
                        if (gm.Group == 0u && gm.Mask != 0u) {
                            outCores.push_back(PhysicalCoreInfo{
                                static_cast<uint16_t>(gm.Group),
                                static_cast<uint64_t>(gm.Mask),
                                static_cast<uint8_t>(proc.EfficiencyClass),
                            });
                        }
                    }
                }
                offset += info->Size;
            }

            std::vector<uint8_t> cacheBuf;
            if (fetchRelationship(RelationCache, cacheBuf)) {
                offset = 0u;
                while (offset + kMinHeader <= cacheBuf.size()) {
                    const auto* info = reinterpret_cast<const SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX*>(
                        cacheBuf.data() + offset);
                    if (info->Size < kMinHeader || info->Size > (cacheBuf.size() - offset)) {
                        break;
                    }
                    if (info->Relationship == RelationCache && info->Size >= kCacheMinSize &&
                        info->Cache.Level == 3u &&
                        (info->Cache.Type == CacheUnified || info->Cache.Type == CacheData)) {
                        bool emitted = false;
#if defined(NTDDI_WIN10_FE) && (NTDDI_VERSION >= NTDDI_WIN10_FE)
                        if (info->Cache.GroupCount > 0u) {
                            constexpr size_t kCacheMasksOff =
                                offsetof(SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX, Cache) +
                                offsetof(CACHE_RELATIONSHIP, GroupMasks);
                            if (info->Size >= kCacheMasksOff) {
                                const size_t maxGroups =
                                    (static_cast<size_t>(info->Size) - kCacheMasksOff) / sizeof(GROUP_AFFINITY);
                                const WORD groupCount = (info->Cache.GroupCount <= maxGroups)
                                    ? info->Cache.GroupCount : static_cast<WORD>(maxGroups);
                                for (WORD g = 0u; g < groupCount; ++g) {
                                    const auto& gm = info->Cache.GroupMasks[g];
                                    if (gm.Group == 0u && gm.Mask != 0u) {
                                        outL3Caches.push_back(L3CacheGroupInfo{
                                            static_cast<uint16_t>(gm.Group),
                                            static_cast<uint64_t>(gm.Mask),
                                            static_cast<uint32_t>(info->Cache.CacheSize),
                                        });
                                        emitted = true;
                                    }
                                }
                            }
                        }
#endif
                        if (!emitted) {
                            const auto& gm = info->Cache.GroupMask;
                            if (gm.Group == 0u && gm.Mask != 0u) {
                                outL3Caches.push_back(L3CacheGroupInfo{
                                    static_cast<uint16_t>(gm.Group),
                                    static_cast<uint64_t>(gm.Mask),
                                    static_cast<uint32_t>(info->Cache.CacheSize),
                                });
                            }
                        }
                    }
                    offset += info->Size;
                }
            }
            return !outCores.empty();
        } catch (...) {
            outCores.clear();
            outL3Caches.clear();
            outProcessMaskGroup0 = 0u;
            return false;
        }
    }

    static bool restoreThreadState(SavedThreadState& saved) noexcept {
        if (!saved.valid || saved.tid == 0u) {
            saved = {};
            return false;
        }
        HANDLE hThread = OpenThread(THREAD_SET_INFORMATION | THREAD_QUERY_INFORMATION, FALSE, saved.tid);
        if (!hThread) {
            saved = {};
            return false;
        }
        bool ok = false;
        if (saved.prevMask != 0u) {
            ok = (SetThreadAffinityMask(hThread, saved.prevMask) != 0u);
        }
        if (saved.hasIdeal) {
            PROCESSOR_NUMBER ignored{};
            (void)SetThreadIdealProcessorEx(hThread, &saved.prevIdeal, &ignored);
        }
        CloseHandle(hThread);
        saved = {};
        return ok;
    }

    static bool applyToThreadHandle(HANDLE hThread,
                                    DWORD tid,
                                    uint64_t mask,
                                    uint8_t idealCpu,
                                    SavedThreadState& saved) noexcept {
        if (!hThread || mask == 0u || idealCpu >= 64u) {
            return false;
        }
        if (saved.valid && saved.tid != tid) {
            restoreThreadState(saved);
        }
        const DWORD_PTR prevMask = SetThreadAffinityMask(hThread, static_cast<DWORD_PTR>(mask));
        if (prevMask == 0u) {
            return false;
        }
        PROCESSOR_NUMBER desiredIdeal{};
        desiredIdeal.Group = 0u;
        desiredIdeal.Number = idealCpu;
        desiredIdeal.Reserved = 0u;
        PROCESSOR_NUMBER prevIdeal{};
        const bool idealOk = (SetThreadIdealProcessorEx(hThread, &desiredIdeal, &prevIdeal) != FALSE);
        if (!saved.valid || saved.tid != tid) {
            saved.tid = tid;
            saved.prevMask = prevMask;
            saved.prevIdeal = prevIdeal;
            saved.hasIdeal = idealOk;
            saved.valid = true;
        }
        return true;
    }

    void initialize(ThreadAffinityMode mode, bool isWine) noexcept {
        wchar_t msg[256]{};
        {
            std::lock_guard<std::mutex> lock(mutex_);
            mode_ = sanitizeThreadAffinityMode(static_cast<int>(mode));
            isWine_ = isWine;
            topologyQueried_ = querySystemTopology(cachedCores_, cachedL3_, cachedProcessMask_);
            if (topologyQueried_) {
                plan_ = analyzeCpuTopology(cachedCores_, cachedL3_, cachedProcessMask_, mode_, isWine_);
            } else {
                plan_ = {};
                plan_.outcome = (mode_ == ThreadAffinityMode::kOff)
                    ? ThreadAffinityOutcome::kSkippedDisabled
                    : ThreadAffinityOutcome::kSkippedUnsupported;
            }
            initialized_ = true;
            dirty_ = plan_.shouldApply;
            applied_ = false;
            needsApply_.store(plan_.shouldApply, std::memory_order_release);

            swprintf_s(msg,
                L"EDPE: ENG-05 ThreadAffinity mode=%hs topology=%hs outcome=%hs cores=%u pref=%u l3=%u mask=0x%llX",
                threadAffinityModeName(mode_),
                topologyKindName(plan_.topology),
                threadAffinityOutcomeName(plan_.outcome),
                plan_.totalPhysicalCores,
                plan_.preferredPhysicalCores,
                plan_.l3GroupCount,
                static_cast<unsigned long long>(plan_.preferredAffinityMask));
        }
        EdpeLog(msg);
    }

    void setMode(ThreadAffinityMode mode) noexcept {
        std::lock_guard<std::mutex> lock(mutex_);
        mode_ = sanitizeThreadAffinityMode(static_cast<int>(mode));
        if (!initialized_) {
            return;
        }
        if (topologyQueried_) {
            plan_ = analyzeCpuTopology(cachedCores_, cachedL3_, cachedProcessMask_, mode_, isWine_);
        } else {
            plan_ = {};
            plan_.outcome = (mode_ == ThreadAffinityMode::kOff)
                ? ThreadAffinityOutcome::kSkippedDisabled
                : ThreadAffinityOutcome::kSkippedUnsupported;
        }
        if (!plan_.shouldApply) {
            restoreLocked();
            dirty_ = false;
            needsApply_.store(false, std::memory_order_release);
        } else {
            applied_ = false;
            dirty_ = true;
            needsApply_.store(true, std::memory_order_release);
        }
    }

    void onPresent(IDXGISwapChain* swapChain) noexcept {
        if (!needsApply_.load(std::memory_order_acquire)) {
            return;
        }
        wchar_t msg[256]{};
        bool shouldLog = false;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (!initialized_ || !dirty_ || !plan_.shouldApply) {
                needsApply_.store(false, std::memory_order_release);
                return;
            }

            const DWORD renderTid = GetCurrentThreadId();
            const bool renderOk = applyToThreadHandle(
                GetCurrentThread(), renderTid, plan_.preferredAffinityMask, plan_.renderIdealCpu, savedRender_);

            DWORD mainTid = 0u;
            bool mainOk = false;
            bool sameThread = false;
            if (swapChain) {
                DXGI_SWAP_CHAIN_DESC desc{};
                if (SUCCEEDED(swapChain->GetDesc(&desc)) && desc.OutputWindow) {
                    DWORD winPid = 0u;
                    const DWORD hwndTid = GetWindowThreadProcessId(desc.OutputWindow, &winPid);
                    if (hwndTid == renderTid) {
                        sameThread = true;
                    } else if (hwndTid != 0u && winPid == GetCurrentProcessId()) {
                        HANDLE hMain = OpenThread(THREAD_SET_INFORMATION | THREAD_QUERY_INFORMATION, FALSE, hwndTid);
                        if (hMain) {
                            mainOk = applyToThreadHandle(
                                hMain, hwndTid, plan_.preferredAffinityMask, plan_.mainIdealCpu, savedMain_);
                            if (mainOk) {
                                mainTid = hwndTid;
                            }
                            CloseHandle(hMain);
                        }
                    }
                }
            }

            dirty_ = false;
            needsApply_.store(false, std::memory_order_release);
            applied_ = renderOk || mainOk;
            plan_.outcome = applied_ ? ThreadAffinityOutcome::kApplied : ThreadAffinityOutcome::kFailed;

            if (sameThread) {
                swprintf_s(msg,
                    L"EDPE: ENG-05 ThreadAffinity applied=%u renderTid=%lu(ok=%u,ideal=%u) mainTid=same-as-render mask=0x%llX",
                    applied_ ? 1u : 0u,
                    static_cast<unsigned long>(renderTid), renderOk ? 1u : 0u,
                    static_cast<unsigned>(plan_.renderIdealCpu),
                    static_cast<unsigned long long>(plan_.preferredAffinityMask));
            } else {
                swprintf_s(msg,
                    L"EDPE: ENG-05 ThreadAffinity applied=%u renderTid=%lu(ok=%u,ideal=%u) mainTid=%lu(ok=%u,ideal=%u) mask=0x%llX",
                    applied_ ? 1u : 0u,
                    static_cast<unsigned long>(renderTid), renderOk ? 1u : 0u,
                    static_cast<unsigned>(plan_.renderIdealCpu),
                    static_cast<unsigned long>(mainTid), mainOk ? 1u : 0u,
                    static_cast<unsigned>(plan_.mainIdealCpu),
                    static_cast<unsigned long long>(plan_.preferredAffinityMask));
            }
            shouldLog = true;
        }
        if (shouldLog) {
            EdpeLog(msg);
        }
    }

    ThreadAffinityStatus status() const noexcept {
        std::lock_guard<std::mutex> lock(mutex_);
        return ThreadAffinityStatus{
            mode_,
            plan_,
            applied_,
            savedRender_.valid ? savedRender_.tid : 0u,
            savedMain_.valid ? savedMain_.tid : 0u,
        };
    }

    void restore() noexcept {
        std::lock_guard<std::mutex> lock(mutex_);
        restoreLocked();
    }

    void shutdown() noexcept {
        needsApply_.store(false, std::memory_order_release);
        // Non-blocking try_lock avoids loader-lock deadlock during FreeLibrary DLL_PROCESS_DETACH.
        std::unique_lock<std::mutex> lock(mutex_, std::try_to_lock);
        if (!lock.owns_lock()) {
            return;
        }
        dirty_ = false;
        restoreLocked();
        initialized_ = false;
    }

    void onProcessExit() noexcept {
        // Strict loader-lock safety: never invoke OpenThread/SetThreadAffinityMask during OS process exit.
        needsApply_.store(false, std::memory_order_release);
    }

private:
    void restoreLocked() noexcept {
        if (savedMain_.valid) {
            restoreThreadState(savedMain_);
        }
        if (savedRender_.valid) {
            restoreThreadState(savedRender_);
        }
        applied_ = false;
    }

    mutable std::mutex mutex_;
    std::atomic<bool> needsApply_{false};
    bool initialized_ = false;
    bool topologyQueried_ = false;
    bool isWine_ = false;
    bool dirty_ = false;
    bool applied_ = false;
    ThreadAffinityMode mode_ = ThreadAffinityMode::kAuto;
    std::vector<PhysicalCoreInfo> cachedCores_;
    std::vector<L3CacheGroupInfo> cachedL3_;
    uint64_t cachedProcessMask_ = 0u;
    ThreadAffinityPlan plan_{};
    SavedThreadState savedRender_{};
    SavedThreadState savedMain_{};
};

#endif // _WIN32

} // namespace edpe
