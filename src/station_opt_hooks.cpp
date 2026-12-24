#include "station_opt_hooks.h"

#ifdef _WIN32

#include "code_hook.h"
#include "config.h"
#include "crash_logger.h"
#include "log.h"

#include <atomic>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <windows.h>

namespace edpe::station_opt {

namespace {

// ============================================================================
// Isolated SEH Helpers (C-style frames, zero C++ objects with destructors)
// ============================================================================

std::atomic<uint64_t> g_sehFaults{0u};
std::atomic<uint64_t> g_sehSiteFaults[static_cast<size_t>(SehFaultSite::kCount)]{};

std::atomic<bool> g_storeProbeCaptured{false};
std::atomic<uintptr_t> g_probeA1{0u};
std::atomic<uintptr_t> g_probeA2{0u};
std::atomic<uintptr_t> g_probeA3{0u};
std::atomic<uintptr_t> g_probeA4{0u};
std::atomic<uintptr_t> g_probeA5{0u};
std::atomic<uintptr_t> g_probeNode{0u};
std::atomic<uintptr_t> g_probeRenderCtxPtr{0u};
std::atomic<bool> g_probeHasLiveCam{false};
std::atomic<float> g_probeLiveCamX{0.0f};
std::atomic<float> g_probeLiveCamY{0.0f};
std::atomic<float> g_probeLiveCamZ{0.0f};

inline void noteSehFault(SehFaultSite site) noexcept {
    g_sehFaults.fetch_add(1u, std::memory_order_relaxed);
    const size_t idx = static_cast<size_t>(site);
    if (idx < static_cast<size_t>(SehFaultSite::kCount)) {
        g_sehSiteFaults[idx].fetch_add(1u, std::memory_order_relaxed);
    }
}

bool sehCopyRaw(uintptr_t src, void* dst, size_t len, SehFaultSite site) noexcept {
    if (!isValidUserPtr(src) || !dst || len == 0 || src > (kMaxUserPtr - len)) return false;
    __try {
        std::memcpy(dst, reinterpret_cast<const void*>(src), len);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        noteSehFault(site);
        return false;
    }
}

bool sehWriteU8(uintptr_t dst, uint8_t val, SehFaultSite site) noexcept {
    if (!isValidUserPtr(dst)) return false;
    __try {
        *reinterpret_cast<volatile uint8_t*>(dst) = val;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        noteSehFault(site);
        return false;
    }
}

bool sehWriteU64(uintptr_t dst, uint64_t val, SehFaultSite site) noexcept {
    if (!isValidUserPtr(dst)) return false;
    __try {
        *reinterpret_cast<volatile uint64_t*>(dst) = val;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        noteSehFault(site);
        return false;
    }
}

bool sehEmulateRigOffscreen(uintptr_t rig) noexcept {
    if (!isValidUserPtr(rig)) return false;
    __try {
        // Mirror Cobra's off-screen branch in 0x43A8840: clear visible flag at *(rig+0x370)+0x629
        // without mutating rig+0x3A8 so the rig recovers cleanly on unseal.
        const uintptr_t rigData = *reinterpret_cast<const uintptr_t*>(rig + kRigDataPtrOffset);
        if (!isValidUserPtr(rigData)) return false;
        *reinterpret_cast<volatile uint8_t*>(rigData + kRigDataVisibleFlagOff) = 0u;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        noteSehFault(SehFaultSite::kRigOffscreen);
        return false;
    }
}

bool sehReadPadOwnerFields(uintptr_t padObj, PadOwnerFields* out) noexcept {
    if (!isValidUserPtr(padObj) || !out) return false;
    __try {
        out->state3C8 = *reinterpret_cast<const uint32_t*>(padObj + 0x3C8u);
        const uintptr_t owner = *reinterpret_cast<const uintptr_t*>(padObj - 8u);
        if (isValidUserPtr(owner)) {
            out->owner10 = *reinterpret_cast<const uint32_t*>(owner + 0x10u);
            out->owner2C = *reinterpret_cast<const uint32_t*>(owner + 0x2Cu);
            out->owner2F = *reinterpret_cast<const uint8_t*>(owner + 0x2Fu);
            out->hasFields = true;
        } else {
            out->hasFields = false;
        }
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        noteSehFault(SehFaultSite::kPadOwner);
        return false;
    }
}

bool queryExecutableSpan(uintptr_t addr, size_t minBytes, size_t* outAvail) noexcept {
    MEMORY_BASIC_INFORMATION mbi{};
    if (!VirtualQuery(reinterpret_cast<LPCVOID>(addr), &mbi, sizeof(mbi))) return false;
    if (mbi.State != MEM_COMMIT) return false;
    constexpr DWORD kExecMask =
        PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY;
    if ((mbi.Protect & kExecMask) == 0u || (mbi.Protect & PAGE_GUARD) != 0u) return false;
    const uintptr_t end = reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
    if (end <= addr) return false;
    const size_t avail = static_cast<size_t>(end - addr);
    if (outAvail) *outAvail = avail;
    return avail >= minBytes;
}

// Builds a 14-byte absolute jump relay (FF 25 00 00 00 00 <abs64>) near `target`
// so CodeHook's 5-byte rel32 patch always stays within INT32_MAX - 0x10000.
void* buildNearRelay(void* target, void* detour, uint8_t** outRelayPage) noexcept {
    constexpr size_t kRelaySize = 64u;
    auto* page = static_cast<uint8_t*>(CodeHook::allocateNear(target, kRelaySize));
    if (!page) return nullptr;

    const intptr_t delta =
        reinterpret_cast<intptr_t>(page) - (reinterpret_cast<intptr_t>(target) + 5);
    constexpr intptr_t kMaxDelta = static_cast<intptr_t>(INT32_MAX) - 0x10000;
    if (delta < -kMaxDelta || delta > kMaxDelta) {
        VirtualFree(page, 0, MEM_RELEASE);
        return nullptr;
    }

    const uintptr_t absDetour = reinterpret_cast<uintptr_t>(detour);
    page[0] = 0xFF;
    page[1] = 0x25;
    page[2] = 0x00;
    page[3] = 0x00;
    page[4] = 0x00;
    page[5] = 0x00;
    std::memcpy(page + 6, &absDetour, sizeof(absDetour));

    DWORD oldProt = 0;
    VirtualProtect(page, kRelaySize, PAGE_EXECUTE_READ, &oldProt);
    FlushInstructionCache(GetCurrentProcess(), page, kRelaySize);
    if (outRelayPage) *outRelayPage = page;
    return page;
}

// ============================================================================
// Hook State & Atomic Gates (Zero locks on hot path)
// ============================================================================

using StoreOriginalFn = uint64_t(__fastcall*)(
    uintptr_t a1, uintptr_t a2, uintptr_t a3, uintptr_t a4, uintptr_t a5);
using PadReaderOriginalFn = int(__fastcall*)(uintptr_t padObj);
using RigVetoOriginalFn = uint64_t(__fastcall*)(uintptr_t rig, uintptr_t poseCtx);
using ProducerBOriginalFn = void(__fastcall*)(uintptr_t rec, uintptr_t owner, uintptr_t a3, uintptr_t a4);

HookCallbacks g_cb{};
std::atomic<bool> g_installed{false};
std::atomic<uint32_t> g_storeGate{0u};
std::atomic<uint32_t> g_rigVetoGate{0u};
std::atomic<uint32_t> g_producerBGate{0u};
std::atomic<uint32_t> g_padGate{0u};

StoreOriginalFn g_origStore = nullptr;
PadReaderOriginalFn g_origPad[4]{};
RigVetoOriginalFn g_origRig = nullptr;
ProducerBOriginalFn g_origProdB[2]{};

CodeHook g_storeHook;
CodeHook g_padHooks[4];
CodeHook g_rigHook;
CodeHook g_prodBHooks[2];

uint8_t* g_storeRelay = nullptr;
uint8_t* g_padRelays[4]{};
uint8_t* g_rigRelay = nullptr;
uint8_t* g_prodBRelays[2]{};

thread_local uintptr_t t_currentRig = 0u;

struct RigScope {
    uintptr_t prev = 0u;
    explicit RigScope(uintptr_t rig) noexcept : prev(t_currentRig) { t_currentRig = rig; }
    ~RigScope() noexcept { t_currentRig = prev; }
};

// ============================================================================
// Detours
// ============================================================================

// Elite build 337337 (RVA 0x439F860) ABI:
//   RCX (a1)      = renderCtx
//   RDX (a2)      = viewMask (64-bit bitmask, NOT a pointer)
//   R8  (a3)      = lodNibblesPtr (32-byte LOD table)
//   R9D (a4)      = frameTag (written to [record + 0x230])
//   [RSP+0x28](a5)= record (RDI = [RBP + 0x1F0]; +0x18 node, +0x208 qword viewMask, +0x234 admitted)
uint64_t __fastcall detourAdmissionStore(
    uintptr_t renderCtx, uintptr_t viewMask, uintptr_t lodNibbles, uintptr_t frameTag, uintptr_t record) {
    const uint64_t ret = g_origStore ? g_origStore(renderCtx, viewMask, lodNibbles, frameTag, record) : 0u;
    if (g_storeGate.load(std::memory_order_acquire) != 0u && g_cb.afterStore) {
        uintptr_t node = 0u;
        const bool gotNode = sehReadPtr(record + kRecordNodeOffset, node, SehFaultSite::kStoreNode);
        if (!g_storeProbeCaptured.load(std::memory_order_relaxed)) {
            if (!g_storeProbeCaptured.exchange(true, std::memory_order_acq_rel)) {
                g_probeA1.store(renderCtx, std::memory_order_relaxed);
                g_probeA2.store(viewMask, std::memory_order_relaxed);
                g_probeA3.store(lodNibbles, std::memory_order_relaxed);
                g_probeA4.store(frameTag, std::memory_order_relaxed);
                g_probeA5.store(record, std::memory_order_relaxed);
                g_probeNode.store(gotNode ? node : 0u, std::memory_order_relaxed);
                uintptr_t ctxPtr = 0u;
                if (sehReadPtr(renderCtx + kTraversalRenderCtxOff, ctxPtr, SehFaultSite::kRenderCtxCam)) {
                    g_probeRenderCtxPtr.store(ctxPtr, std::memory_order_relaxed);
                    Vec3 cam{};
                    if (isValidUserPtr(ctxPtr) &&
                        sehReadVec3(ctxPtr + kRenderCtxView0OriginOff, cam, SehFaultSite::kRenderCtxCam) &&
                        isPlausibleWorldCoord(cam)) {
                        g_probeLiveCamX.store(cam.x, std::memory_order_relaxed);
                        g_probeLiveCamY.store(cam.y, std::memory_order_relaxed);
                        g_probeLiveCamZ.store(cam.z, std::memory_order_relaxed);
                        g_probeHasLiveCam.store(true, std::memory_order_release);
                    }
                }
            }
        }
        if (gotNode && isValidUserPtr(node)) {
            if (g_cb.afterStore(renderCtx, record, node, t_currentRig)) {
                sehCullRecord(record);
            }
        }
    }
    return ret;
}

template <int kReaderIdx>
int __fastcall detourPadReader(uintptr_t padObj) {
    const int ret = g_origPad[kReaderIdx] ? g_origPad[kReaderIdx](padObj) : -1;
    if (g_padGate.load(std::memory_order_acquire) != 0u && g_cb.padReader) {
        PadOwnerFields fields{};
        sehReadPadOwnerFields(padObj, &fields);
        const int normRet = g_origPad[kReaderIdx] ? normalizePadReaderRet(ret) : -1;
        g_cb.padReader(padObj, kReaderIdx, normRet, fields);
    }
    return ret;
}

uint64_t __fastcall detourRigVeto(uintptr_t rig, uintptr_t poseCtx) {
    if (g_rigVetoGate.load(std::memory_order_acquire) != 0u && g_cb.rigVeto) {
        if (g_cb.rigVeto(rig, poseCtx)) {
            if (sehEmulateRigOffscreen(rig)) {
                return 0ull;
            }
            // On SEH fault, fall through to original for safety (fail-open).
        }
    }
    if (g_origRig) {
        RigScope scope(rig);
        return g_origRig(rig, poseCtx);
    }
    return 0ull;
}

template <int kIdx>
void __fastcall detourProducerB(uintptr_t rec, uintptr_t owner, uintptr_t a3, uintptr_t a4) {
    // 0x370D280 (kIdx == 1) takes a ref-counted handle wrapper in RCX rather than a render record;
    // fail-open on kIdx == 1 so it never dereferences non-record memory as record+0x18.
    if constexpr (kIdx == 0) {
        if (g_producerBGate.load(std::memory_order_acquire) != 0u && g_cb.producerBVeto) {
            if (g_cb.producerBVeto(rec, owner)) {
                return;
            }
        }
    }
    if (g_origProdB[kIdx]) {
        g_origProdB[kIdx](rec, owner, a3, a4);
    }
}

bool installOneWithRelay(
    CodeHook& hook,
    uint8_t** relayPageOut,
    void* target,
    void* detour,
    void** origOut) noexcept {
    void* tramp = nullptr;
    hook.setHoldOpen(true);
    if (!hook.prepareTrampoline(target, &tramp)) {
        return false;
    }
    void* relay = buildNearRelay(target, detour, relayPageOut);
    if (!relay) {
        hook.discardPrepared();
        return false;
    }
    if (origOut) *origOut = tramp;
    std::atomic_thread_fence(std::memory_order_release);
    if (!hook.commitPatch(relay)) {
        hook.discardPrepared();
        if (relayPageOut && *relayPageOut) {
            VirtualFree(*relayPageOut, 0, MEM_RELEASE);
            *relayPageOut = nullptr;
        }
        return false;
    }
    return true;
}

} // namespace

// ============================================================================
// Public SEH Helpers
// ============================================================================

bool sehReadBytes(uintptr_t addr, void* outBuf, size_t len, SehFaultSite site) noexcept {
    return sehCopyRaw(addr, outBuf, len, site);
}

bool sehReadPtr(uintptr_t addr, uintptr_t& outPtr, SehFaultSite site) noexcept {
    return sehCopyRaw(addr, &outPtr, sizeof(outPtr), site);
}

bool sehReadU32(uintptr_t addr, uint32_t& outVal, SehFaultSite site) noexcept {
    return sehCopyRaw(addr, &outVal, sizeof(outVal), site);
}

bool sehReadVec3(uintptr_t addr, Vec3& outVec, SehFaultSite site) noexcept {
    float raw[3]{};
    if (!sehCopyRaw(addr, raw, sizeof(raw), site)) return false;
    Vec3 v{raw[0], raw[1], raw[2]};
    if (!isFinite(v)) return false;
    outVec = v;
    return true;
}

bool sehReadCString(uintptr_t addr, char* outBuf, size_t maxLen, SehFaultSite site) noexcept {
    if (!outBuf || maxLen == 0) return false;
    outBuf[0] = '\0';
    if (!isValidUserPtr(addr)) return false;
    __try {
        const auto* src = reinterpret_cast<const char*>(addr);
        size_t i = 0;
        for (; i + 1 < maxLen; ++i) {
            const char c = src[i];
            outBuf[i] = c;
            if (c == '\0') return true;
        }
        outBuf[maxLen - 1] = '\0';
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        noteSehFault(site);
        outBuf[0] = '\0';
        return false;
    }
}

bool sehCullRecord(uintptr_t recordAddr) noexcept {
    if (!isValidUserPtr(recordAddr)) return false;
    const bool okAdmitted = sehWriteU8(recordAddr + kRecordAdmittedOffset, 0u, SehFaultSite::kCullWrite);
    const bool okMask = sehWriteU64(recordAddr + kRecordViewMaskOffset, 0ull, SehFaultSite::kCullWrite);
    return okAdmitted && okMask;
}

// ============================================================================
// Lifecycle: Install / Uninstall / Gates
// ============================================================================

bool installHooks(const HookCallbacks& cb) noexcept {
    if (g_installed.load(std::memory_order_acquire)) return true;
    if (!edpe::isRunningInEliteProcess()) return false;

    HMODULE exeMod = GetModuleHandleW(nullptr);
    if (!exeMod) return false;
    const auto base = reinterpret_cast<uintptr_t>(exeMod);

    // 1. Atomic Tier 0 -> Tier 1 -> Tier 2 -> Tier 3 resolution BEFORE patching a single byte.
    using namespace edpe::rva_resolver;
    PeImageView peView{};
    if (!getCurrentExecutablePeView(&peView)) {
        EdpeLog(L"EDPE [StationOpt]: stand-down - PE/.pdata view invalid");
        return false;
    }

    const bool allowRuntimeScan = edpe::Config::instance().runtimeRvaScan;
    RvaCacheData cache{};
    const bool haveCache = allowRuntimeScan && loadDefaultRvaCache(peView.identity, &cache);
    const StationOptRvaSet* cachedSetPtr = (haveCache && cache.hasStationOpt) ? &cache.stationOpt : nullptr;

    const StationOptResolveResult resolved = resolveStationOptHooks(peView, cachedSetPtr, allowRuntimeScan);
    if (resolved.status != ResolveStatus::kOk) {
        wchar_t msg[256]{};
        if (resolved.clusterFailed) {
            swprintf_s(msg,
                L"EDPE [StationOpt]: stand-down - PadReader r1/r2/r3 cluster spread 0x%X exceeds 0x%X (tier=%hs)",
                resolved.clusterSpread,
                kPadClusterMaxSpread,
                resolveTierName(resolved.tier));
        } else if (resolved.status == ResolveStatus::kAmbiguous) {
            swprintf_s(msg,
                L"EDPE [StationOpt]: stand-down - hook %hs ambiguous (matches=%zu, tier=%hs)",
                resolved.failedHookName ? resolved.failedHookName : "unknown",
                resolved.failedHookResult.matchCount,
                resolveTierName(resolved.failedHookResult.tier));
        } else if (resolved.status == ResolveStatus::kScanDisabled) {
            swprintf_s(msg,
                L"EDPE [StationOpt]: stand-down - no matching Tier 1 build profile and RuntimeRvaScan=0");
        } else if (resolved.failedHookName) {
            swprintf_s(msg,
                L"EDPE [StationOpt]: stand-down - hook %hs not found (tier=%hs, scanned=%zu entries in %.1f ms)",
                resolved.failedHookName,
                resolveTierName(resolved.failedHookResult.tier),
                resolved.failedHookResult.scannedEntries,
                resolved.failedHookResult.elapsedMs);
        } else {
            swprintf_s(msg,
                L"EDPE [StationOpt]: stand-down - failed to resolve 8/8 hooks (status=%u, tier=%hs)",
                static_cast<unsigned>(resolved.status),
                resolveTierName(resolved.tier));
        }
        EdpeLog(msg);
        return false;
    }

    const uintptr_t storeAddr = base + resolved.rvas.admissionStore;
    const uintptr_t rigAddr = base + resolved.rvas.rigVeto;

    // Pre-validate executable page spans for all 8 resolved addresses before patching any byte.
    size_t avail = 0;
    if (!queryExecutableSpan(storeAddr, kStoreMinVerifySpan, &avail)) {
        EdpeLog(L"EDPE [StationOpt]: stand-down - resolved admission store target unreadable");
        return false;
    }
    for (size_t i = 0; i < 4; ++i) {
        if (!queryExecutableSpan(base + resolved.rvas.padReader[i], kPadProloguePin.size(), &avail)) {
            EdpeLog(L"EDPE [StationOpt]: stand-down - resolved pad reader target unreadable");
            return false;
        }
    }
    if (!queryExecutableSpan(rigAddr, 16u, &avail)) {
        EdpeLog(L"EDPE [StationOpt]: stand-down - resolved rig veto target unreadable");
        return false;
    }
    for (size_t i = 0; i < 2; ++i) {
        if (!queryExecutableSpan(base + resolved.rvas.producerB[i], 16u, &avail)) {
            EdpeLog(L"EDPE [StationOpt]: stand-down - resolved producer-B target unreadable");
            return false;
        }
    }

    // 2. Keep all gates closed during installation (gate-first).
    g_storeGate.store(0u, std::memory_order_release);
    g_rigVetoGate.store(0u, std::memory_order_release);
    g_producerBGate.store(0u, std::memory_order_release);
    g_padGate.store(0u, std::memory_order_release);
    g_cb = cb;

    if (!installOneWithRelay(g_storeHook, &g_storeRelay,
            reinterpret_cast<void*>(storeAddr),
            reinterpret_cast<void*>(&detourAdmissionStore),
            reinterpret_cast<void**>(&g_origStore))) {
        EdpeLog(L"EDPE [StationOpt]: stand-down - failed to patch admission store hook");
        return false;
    }

    void* padDetours[4] = {
        reinterpret_cast<void*>(&detourPadReader<0>),
        reinterpret_cast<void*>(&detourPadReader<1>),
        reinterpret_cast<void*>(&detourPadReader<2>),
        reinterpret_cast<void*>(&detourPadReader<3>),
    };
    for (size_t i = 0; i < 4; ++i) {
        if (!installOneWithRelay(g_padHooks[i], &g_padRelays[i],
                reinterpret_cast<void*>(base + resolved.rvas.padReader[i]),
                padDetours[i],
                reinterpret_cast<void**>(&g_origPad[i]))) {
            EdpeLog(L"EDPE [StationOpt]: stand-down - failed to patch pad reader hook");
            uninstallHooks();
            return false;
        }
    }

    if (!installOneWithRelay(g_rigHook, &g_rigRelay,
            reinterpret_cast<void*>(rigAddr),
            reinterpret_cast<void*>(&detourRigVeto),
            reinterpret_cast<void**>(&g_origRig))) {
        EdpeLog(L"EDPE [StationOpt]: stand-down - failed to patch rig veto hook");
        uninstallHooks();
        return false;
    }

    void* prodBDetours[2] = {
        reinterpret_cast<void*>(&detourProducerB<0>),
        reinterpret_cast<void*>(&detourProducerB<1>),
    };
    for (size_t i = 0; i < 2; ++i) {
        if (!installOneWithRelay(g_prodBHooks[i], &g_prodBRelays[i],
                reinterpret_cast<void*>(base + resolved.rvas.producerB[i]),
                prodBDetours[i],
                reinterpret_cast<void**>(&g_origProdB[i]))) {
            EdpeLog(L"EDPE [StationOpt]: stand-down - failed to patch producer-B hook");
            uninstallHooks();
            return false;
        }
    }

    g_installed.store(true, std::memory_order_release);
    const bool cacheUpdated =
        (resolved.tier != ResolveTier::kTier0Cache) &&
        updateDefaultRvaCacheStationOpt(peView.identity, resolved.rvas);

    wchar_t okMsg[224]{};
    swprintf_s(okMsg,
        L"EDPE [StationOpt]: resolved 8/8 hooks via tier=%hs in %.1f ms (build=%u, rSpread=0x%X, gate-first%hs)",
        resolveTierName(resolved.tier),
        resolved.elapsedMs,
        resolved.matchedBuild,
        resolved.clusterSpread,
        cacheUpdated ? "; cache updated" : "");
    EdpeLog(okMsg);
    return true;
}

void uninstallHooks() noexcept {
    // Close all gates first so concurrent engine threads pass straight through to originals.
    g_storeGate.store(0u, std::memory_order_release);
    g_rigVetoGate.store(0u, std::memory_order_release);
    g_producerBGate.store(0u, std::memory_order_release);
    g_padGate.store(0u, std::memory_order_release);
    g_installed.store(false, std::memory_order_release);

    // Restore original prologue bytes (trampolines/relays stay hold-open for process lifetime).
    g_storeHook.remove();
    for (auto& h : g_padHooks) h.remove();
    g_rigHook.remove();
    for (auto& h : g_prodBHooks) h.remove();
}

bool areHooksInstalled() noexcept {
    return g_installed.load(std::memory_order_acquire);
}

void setStoreGate(bool open) noexcept {
    g_storeGate.store(open ? 1u : 0u, std::memory_order_release);
}
void setRigVetoGate(bool open) noexcept {
    g_rigVetoGate.store(open ? 1u : 0u, std::memory_order_release);
}
void setProducerBGate(bool open) noexcept {
    g_producerBGate.store(open ? 1u : 0u, std::memory_order_release);
}
void setPadGate(bool open) noexcept {
    g_padGate.store(open ? 1u : 0u, std::memory_order_release);
}

uintptr_t currentThreadRig() noexcept {
    return t_currentRig;
}

uint64_t getSehFaultCount() noexcept {
    return g_sehFaults.load(std::memory_order_relaxed);
}

uint64_t getSehFaultSiteCount(SehFaultSite site) noexcept {
    const size_t idx = static_cast<size_t>(site);
    if (idx >= static_cast<size_t>(SehFaultSite::kCount)) return 0u;
    return g_sehSiteFaults[idx].load(std::memory_order_relaxed);
}

StoreProbeSample getStoreProbeSample() noexcept {
    StoreProbeSample out{};
    if (!g_storeProbeCaptured.load(std::memory_order_acquire)) return out;
    out.valid = true;
    out.a1 = g_probeA1.load(std::memory_order_relaxed);
    out.a2 = g_probeA2.load(std::memory_order_relaxed);
    out.a3 = g_probeA3.load(std::memory_order_relaxed);
    out.a4 = g_probeA4.load(std::memory_order_relaxed);
    out.a5 = g_probeA5.load(std::memory_order_relaxed);
    out.node = g_probeNode.load(std::memory_order_relaxed);
    out.renderCtxPtr = g_probeRenderCtxPtr.load(std::memory_order_relaxed);
    out.hasLiveCam = g_probeHasLiveCam.load(std::memory_order_acquire);
    if (out.hasLiveCam) {
        out.liveCam = {
            g_probeLiveCamX.load(std::memory_order_relaxed),
            g_probeLiveCamY.load(std::memory_order_relaxed),
            g_probeLiveCamZ.load(std::memory_order_relaxed)
        };
    }
    return out;
}

} // namespace edpe::station_opt

#else // !_WIN32 stub for pure-logic Linux tests

namespace edpe::station_opt {

bool installHooks(const HookCallbacks&) noexcept { return false; }
void uninstallHooks() noexcept {}
bool areHooksInstalled() noexcept { return false; }
void setStoreGate(bool) noexcept {}
void setRigVetoGate(bool) noexcept {}
void setProducerBGate(bool) noexcept {}
void setPadGate(bool) noexcept {}
uintptr_t currentThreadRig() noexcept { return 0u; }
uint64_t getSehFaultCount() noexcept { return 0u; }
uint64_t getSehFaultSiteCount(SehFaultSite) noexcept { return 0u; }
StoreProbeSample getStoreProbeSample() noexcept { return {}; }
bool sehReadBytes(uintptr_t, void*, size_t, SehFaultSite) noexcept { return false; }
bool sehReadPtr(uintptr_t, uintptr_t&, SehFaultSite) noexcept { return false; }
bool sehReadU32(uintptr_t, uint32_t&, SehFaultSite) noexcept { return false; }
bool sehReadVec3(uintptr_t, Vec3&, SehFaultSite) noexcept { return false; }
bool sehReadCString(uintptr_t, char*, size_t, SehFaultSite) noexcept { return false; }
bool sehCullRecord(uintptr_t) noexcept { return false; }

} // namespace edpe::station_opt

#endif // _WIN32
