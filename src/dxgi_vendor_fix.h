#pragma once

#include "vram_budget_cap.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cwchar>
#include <mutex>
#include <string_view>

#ifdef _WIN32
#include <dxgi1_6.h>
#include <intrin.h>
#include <windows.h>
#endif

namespace edpe::dxgi_vendor_fix {

inline constexpr uint32_t kAmdVendorId = 0x1002u;
inline constexpr uint32_t kNvidiaVendorId = 0x10DEu;

namespace detail {

inline wchar_t toAsciiLowerW(wchar_t ch) noexcept {
    if (ch >= L'A' && ch <= L'Z') {
        return static_cast<wchar_t>(ch - L'A' + L'a');
    }
    return ch;
}

inline bool containsAsciiIgnoreCaseW(std::wstring_view haystack, std::wstring_view needle) noexcept {
    if (needle.empty() || haystack.size() < needle.size()) return false;
    for (size_t i = 0; i + needle.size() <= haystack.size(); ++i) {
        size_t j = 0;
        while (j < needle.size() &&
               toAsciiLowerW(haystack[i + j]) == toAsciiLowerW(needle[j])) {
            ++j;
        }
        if (j == needle.size()) return true;
    }
    return false;
}

} // namespace detail

// Returns true when an adapter reports NVIDIA's PCI VendorId (0x10DE) while its
// description identifies an AMD / Radeon / RADV GPU (and not an NVIDIA GPU).
// Used under Wine/Proton/DXVK to restore AMD's real VendorId (0x1002) for FSR 4.
inline bool shouldRestoreAmdVendorId(uint32_t vendorId, std::wstring_view description) noexcept {
    if (vendorId != kNvidiaVendorId || description.empty()) {
        return false;
    }
    if (detail::containsAsciiIgnoreCaseW(description, L"nvidia") ||
        detail::containsAsciiIgnoreCaseW(description, L"geforce") ||
        detail::containsAsciiIgnoreCaseW(description, L"rtx") ||
        detail::containsAsciiIgnoreCaseW(description, L"gtx")) {
        return false;
    }
    return detail::containsAsciiIgnoreCaseW(description, L"amd") ||
           detail::containsAsciiIgnoreCaseW(description, L"radeon") ||
           detail::containsAsciiIgnoreCaseW(description, L"radv");
}

#ifdef _WIN32

inline constexpr size_t kSlotGetDesc = 8;
inline constexpr size_t kSlotGetDesc1 = 10;
inline constexpr size_t kSlotGetDesc2 = 11;
inline constexpr size_t kSlotGetDesc3 = 18;

using GetDescFn = HRESULT(STDMETHODCALLTYPE*)(IDXGIAdapter*, DXGI_ADAPTER_DESC*);
using GetDesc1Fn = HRESULT(STDMETHODCALLTYPE*)(IDXGIAdapter1*, DXGI_ADAPTER_DESC1*);
using GetDesc2Fn = HRESULT(STDMETHODCALLTYPE*)(IDXGIAdapter2*, DXGI_ADAPTER_DESC2*);
using GetDesc3Fn = HRESULT(STDMETHODCALLTYPE*)(IDXGIAdapter4*, DXGI_ADAPTER_DESC3*);

namespace detail {

struct PatchedSlot {
    void** vtable = nullptr;
    size_t slotIndex = 0u;
    void* origFn = nullptr;
    void* hookFn = nullptr;
};

struct HookState {
    static constexpr size_t kMaxPatchedSlots = 32u;

    std::mutex installMutex;
    std::atomic<GetDescFn> origGetDesc{nullptr};
    std::atomic<GetDesc1Fn> origGetDesc1{nullptr};
    std::atomic<GetDesc2Fn> origGetDesc2{nullptr};
    std::atomic<GetDesc3Fn> origGetDesc3{nullptr};
    std::atomic<bool> loggedOnce{false};

    // MEM-03 lock-free hot-path state (zero mutexes, zero allocations, zero GetModuleHandle).
    std::atomic<bool> amdVendorFixEnabled{true};
    std::atomic<bool> vramCapEnabled{false};
    std::atomic<uint32_t> vramReserveMB{0u};
    std::atomic<bool> fgActive{false};
    std::atomic<uintptr_t> gameImageBase{0u};
    std::atomic<uintptr_t> gameImageEnd{0u};
    std::atomic<bool> vramCapLoggedOnce{false};

    // Cold-path record for clean unhook on shutdown() (protected by installMutex).
    PatchedSlot patchedSlots[kMaxPatchedSlots]{};
    size_t patchedSlotCount = 0u;
};

inline HookState& state() {
    static HookState s_state;
    return s_state;
}

inline void applyVramCapHotPath(SIZE_T& dedicatedVideoMemory, uintptr_t retAddr) noexcept {
    auto& s = state();
    if (!s.vramCapEnabled.load(std::memory_order_acquire)) {
        return;
    }
    const uintptr_t base = s.gameImageBase.load(std::memory_order_relaxed);
    const uintptr_t end = s.gameImageEnd.load(std::memory_order_relaxed);
    if (!vram_cap::isCallerInGameModule(retAddr, base, end)) {
        return;
    }
    const vram_cap::VramCapConfig cfg{
        true,
        s.vramReserveMB.load(std::memory_order_relaxed),
        s.fgActive.load(std::memory_order_relaxed),
        vram_cap::kDefaultBaseModReserveMB,
        vram_cap::kDefaultFgActiveReserveMB
    };
    dedicatedVideoMemory = static_cast<SIZE_T>(
        vram_cap::computeCappedVramBytes(static_cast<uint64_t>(dedicatedVideoMemory), cfg));
}

inline HRESULT STDMETHODCALLTYPE hookedGetDesc(IDXGIAdapter* self, DXGI_ADAPTER_DESC* pDesc) {
    const uintptr_t retAddr = reinterpret_cast<uintptr_t>(_ReturnAddress());
    auto& s = state();
    const auto orig = s.origGetDesc.load(std::memory_order_acquire);
    if (!orig) return E_FAIL;
    const HRESULT hr = orig(self, pDesc);
    if (SUCCEEDED(hr) && pDesc) {
        if (s.amdVendorFixEnabled.load(std::memory_order_relaxed) &&
            shouldRestoreAmdVendorId(pDesc->VendorId, pDesc->Description)) {
            pDesc->VendorId = kAmdVendorId;
        }
        applyVramCapHotPath(pDesc->DedicatedVideoMemory, retAddr);
    }
    return hr;
}

inline HRESULT STDMETHODCALLTYPE hookedGetDesc1(IDXGIAdapter1* self, DXGI_ADAPTER_DESC1* pDesc) {
    const uintptr_t retAddr = reinterpret_cast<uintptr_t>(_ReturnAddress());
    auto& s = state();
    const auto orig = s.origGetDesc1.load(std::memory_order_acquire);
    if (!orig) return E_FAIL;
    const HRESULT hr = orig(self, pDesc);
    if (SUCCEEDED(hr) && pDesc) {
        if (s.amdVendorFixEnabled.load(std::memory_order_relaxed) &&
            shouldRestoreAmdVendorId(pDesc->VendorId, pDesc->Description)) {
            pDesc->VendorId = kAmdVendorId;
        }
        applyVramCapHotPath(pDesc->DedicatedVideoMemory, retAddr);
    }
    return hr;
}

inline HRESULT STDMETHODCALLTYPE hookedGetDesc2(IDXGIAdapter2* self, DXGI_ADAPTER_DESC2* pDesc) {
    const uintptr_t retAddr = reinterpret_cast<uintptr_t>(_ReturnAddress());
    auto& s = state();
    const auto orig = s.origGetDesc2.load(std::memory_order_acquire);
    if (!orig) return E_FAIL;
    const HRESULT hr = orig(self, pDesc);
    if (SUCCEEDED(hr) && pDesc) {
        if (s.amdVendorFixEnabled.load(std::memory_order_relaxed) &&
            shouldRestoreAmdVendorId(pDesc->VendorId, pDesc->Description)) {
            pDesc->VendorId = kAmdVendorId;
        }
        applyVramCapHotPath(pDesc->DedicatedVideoMemory, retAddr);
    }
    return hr;
}

inline HRESULT STDMETHODCALLTYPE hookedGetDesc3(IDXGIAdapter4* self, DXGI_ADAPTER_DESC3* pDesc) {
    const uintptr_t retAddr = reinterpret_cast<uintptr_t>(_ReturnAddress());
    auto& s = state();
    const auto orig = s.origGetDesc3.load(std::memory_order_acquire);
    if (!orig) return E_FAIL;
    const HRESULT hr = orig(self, pDesc);
    if (SUCCEEDED(hr) && pDesc) {
        if (s.amdVendorFixEnabled.load(std::memory_order_relaxed) &&
            shouldRestoreAmdVendorId(pDesc->VendorId, pDesc->Description)) {
            pDesc->VendorId = kAmdVendorId;
        }
        applyVramCapHotPath(pDesc->DedicatedVideoMemory, retAddr);
    }
    return hr;
}

inline void recordPatchedSlotLocked(HookState& s,
                                    void** vtable,
                                    size_t slotIndex,
                                    void* origFn,
                                    void* hookFn) noexcept {
    for (size_t i = 0u; i < s.patchedSlotCount; ++i) {
        if (s.patchedSlots[i].vtable == vtable && s.patchedSlots[i].slotIndex == slotIndex) {
            return;
        }
    }
    if (s.patchedSlotCount < HookState::kMaxPatchedSlots) {
        s.patchedSlots[s.patchedSlotCount++] = PatchedSlot{vtable, slotIndex, origFn, hookFn};
    }
}

template <typename Fn>
inline bool patchAdapterVtableSlot(HookState& s,
                                   void* comObj,
                                   size_t slotIndex,
                                   Fn replacement,
                                   std::atomic<Fn>& origSlot) {
    if (!comObj || !replacement) return false;
    void** vtable = *reinterpret_cast<void***>(comObj);
    if (!vtable || !vtable[slotIndex]) return false;

    void* const replacementPtr = reinterpret_cast<void*>(replacement);
    if (vtable[slotIndex] == replacementPtr) {
        return true; // Already installed on this vtable (idempotent).
    }

    DWORD oldProtect = 0;
    if (!VirtualProtect(&vtable[slotIndex], sizeof(void*), PAGE_EXECUTE_READWRITE, &oldProtect)) {
        return false;
    }

    // Re-check after VirtualProtect in case of external modification.
    void* const currentEntry = vtable[slotIndex];
    if (currentEntry != replacementPtr) {
        Fn expectedNull = nullptr;
        origSlot.compare_exchange_strong(
            expectedNull,
            reinterpret_cast<Fn>(currentEntry),
            std::memory_order_acq_rel,
            std::memory_order_acquire);
        vtable[slotIndex] = replacementPtr;
        recordPatchedSlotLocked(s, vtable, slotIndex, currentEntry, replacementPtr);
    }

    DWORD unusedProtect = 0;
    VirtualProtect(&vtable[slotIndex], sizeof(void*), oldProtect, &unusedProtect);
    return true;
}

} // namespace detail

// Configures MEM-03 VRAM budget cap atomics (lock-free, safe to call before/after install).
// imageBase/imageEnd are published before enabling so hot-path readers never observe partial bounds.
inline void configureVramCap(bool enabled,
                             uint32_t manualReserveMB,
                             bool fgActive,
                             uintptr_t imageBase,
                             uintptr_t imageEnd) noexcept {
    auto& s = detail::state();
    s.vramCapEnabled.store(false, std::memory_order_release);
    s.gameImageBase.store(imageBase, std::memory_order_relaxed);
    s.gameImageEnd.store(imageEnd, std::memory_order_relaxed);
    s.vramReserveMB.store(manualReserveMB, std::memory_order_relaxed);
    s.fgActive.store(fgActive, std::memory_order_relaxed);
    const bool validBounds = (imageBase != 0u && imageEnd > imageBase);
    s.vramCapEnabled.store(enabled && validBounds, std::memory_order_release);
}

inline void setVramCapFgActive(bool fgActive) noexcept {
    detail::state().fgActive.store(fgActive, std::memory_order_relaxed);
}

inline void disableOnProcessExit() noexcept {
    auto& s = detail::state();
    s.vramCapEnabled.store(false, std::memory_order_release);
    s.amdVendorFixEnabled.store(false, std::memory_order_release);
}

// Installs idempotent vtable hooks on an adapter's GetDesc / GetDesc1 (and GetDesc2 / GetDesc3
// when supported via QueryInterface). Fail-open: returns false if patching fails.
inline bool installOnAdapter(IDXGIAdapter1* adapter) {
    if (!adapter) return false;
    auto& s = detail::state();
    std::lock_guard<std::mutex> lock(s.installMutex);

    const bool ok0 = detail::patchAdapterVtableSlot(
        s, adapter, kSlotGetDesc, &detail::hookedGetDesc, s.origGetDesc);
    const bool ok1 = detail::patchAdapterVtableSlot(
        s, adapter, kSlotGetDesc1, &detail::hookedGetDesc1, s.origGetDesc1);

    IDXGIAdapter2* adapter2 = nullptr;
    if (SUCCEEDED(adapter->QueryInterface(__uuidof(IDXGIAdapter2),
                                          reinterpret_cast<void**>(&adapter2))) &&
        adapter2) {
        detail::patchAdapterVtableSlot(
            s, adapter2, kSlotGetDesc2, &detail::hookedGetDesc2, s.origGetDesc2);
        adapter2->Release();
    }

    IDXGIAdapter4* adapter4 = nullptr;
    if (SUCCEEDED(adapter->QueryInterface(__uuidof(IDXGIAdapter4),
                                          reinterpret_cast<void**>(&adapter4))) &&
        adapter4) {
        detail::patchAdapterVtableSlot(
            s, adapter4, kSlotGetDesc3, &detail::hookedGetDesc3, s.origGetDesc3);
        adapter4->Release();
    }

    return ok0 || ok1;
}

// Restores all patched adapter vtable slots if their memory is still committed and unchanged.
inline void shutdown() {
    auto& s = detail::state();
    std::lock_guard<std::mutex> lock(s.installMutex);
    s.vramCapEnabled.store(false, std::memory_order_release);
    s.amdVendorFixEnabled.store(false, std::memory_order_release);

    bool allRestored = true;
    for (size_t i = 0u; i < s.patchedSlotCount; ++i) {
        auto& slot = s.patchedSlots[i];
        if (!slot.vtable || !slot.origFn || !slot.hookFn) continue;
        MEMORY_BASIC_INFORMATION mbi{};
        if (VirtualQuery(&slot.vtable[slot.slotIndex], &mbi, sizeof(mbi)) == 0 ||
            mbi.State != MEM_COMMIT) {
            allRestored = false;
            continue;
        }
        if (slot.vtable[slot.slotIndex] == slot.hookFn) {
            DWORD oldProtect = 0;
            if (VirtualProtect(&slot.vtable[slot.slotIndex], sizeof(void*),
                               PAGE_EXECUTE_READWRITE, &oldProtect)) {
                if (slot.vtable[slot.slotIndex] == slot.hookFn) {
                    slot.vtable[slot.slotIndex] = slot.origFn;
                }
                DWORD unusedProtect = 0;
                VirtualProtect(&slot.vtable[slot.slotIndex], sizeof(void*), oldProtect, &unusedProtect);
            } else {
                allRestored = false;
            }
        }
        slot = detail::PatchedSlot{};
    }
    s.patchedSlotCount = 0u;

    if (allRestored) {
        s.origGetDesc.store(nullptr, std::memory_order_release);
        s.origGetDesc1.store(nullptr, std::memory_order_release);
        s.origGetDesc2.store(nullptr, std::memory_order_release);
        s.origGetDesc3.store(nullptr, std::memory_order_release);
    }
}

// Enumerates adapters from a newly created DXGI factory and installs AMD VendorId
// restoration hooks on any DXVK-spoofed AMD adapter. Active only when enabled and under Wine.
inline bool applyToFactory(IUnknown* factoryObj,
                           bool enabled,
                           bool underWine,
                           void (*logFn)(const wchar_t*) = nullptr) {
    if (!enabled || !underWine || !factoryObj) return false;
    detail::state().amdVendorFixEnabled.store(true, std::memory_order_release);

    IDXGIFactory1* factory1 = nullptr;
    if (FAILED(factoryObj->QueryInterface(__uuidof(IDXGIFactory1),
                                          reinterpret_cast<void**>(&factory1))) ||
        !factory1) {
        return false;
    }

    bool anyInstalled = false;
    for (UINT idx = 0; ; ++idx) {
        IDXGIAdapter1* adapter = nullptr;
        const HRESULT enumHr = factory1->EnumAdapters1(idx, &adapter);
        if (enumHr == DXGI_ERROR_NOT_FOUND || FAILED(enumHr) || !adapter) {
            break;
        }

        DXGI_ADAPTER_DESC1 desc{};
        if (SUCCEEDED(adapter->GetDesc1(&desc)) &&
            shouldRestoreAmdVendorId(desc.VendorId, desc.Description)) {
            if (installOnAdapter(adapter)) {
                anyInstalled = true;
                bool expected = false;
                if (logFn &&
                    detail::state().loggedOnce.compare_exchange_strong(
                        expected, true, std::memory_order_acq_rel)) {
                    logFn(L"EDPE: restored AMD VendorId 0x1002 for DXVK-spoofed adapter");
                }
            }
        }
        adapter->Release();
    }

    factory1->Release();
    return anyInstalled;
}

// Unified DXGI adapter vtable hook installer for AMD VendorId fix and MEM-03 VRAM budget cap.
// Chain order inside GetDesc* hooks is strictly: AMD VendorId restoration -> VRAM cap -> return.
inline bool applyAdapterHooksToFactory(IUnknown* factoryObj,
                                       bool amdVendorFixEnabled,
                                       bool underWine,
                                       bool vramCapEnabled,
                                       uint32_t vramReserveMB,
                                       bool fgActive,
                                       bool inEliteProcess,
                                       void (*logFn)(const wchar_t*) = nullptr) {
    const bool wantVendorFix = amdVendorFixEnabled && underWine;
    bool wantVramCap = vramCapEnabled && inEliteProcess;
    uintptr_t imageBase = 0u;
    uintptr_t imageEnd = 0u;
    if (wantVramCap) {
        if (!vram_cap::resolveCurrentProcessImageBounds(imageBase, imageEnd)) {
            wantVramCap = false;
        }
    }

    auto& s = detail::state();
    s.amdVendorFixEnabled.store(wantVendorFix, std::memory_order_release);
    configureVramCap(wantVramCap, vramReserveMB, fgActive, imageBase, imageEnd);

    if ((!wantVendorFix && !wantVramCap) || !factoryObj) {
        return false;
    }

    IDXGIFactory1* factory1 = nullptr;
    if (FAILED(factoryObj->QueryInterface(__uuidof(IDXGIFactory1),
                                          reinterpret_cast<void**>(&factory1))) ||
        !factory1) {
        return false;
    }

    bool anyInstalled = false;
    for (UINT idx = 0; ; ++idx) {
        IDXGIAdapter1* adapter = nullptr;
        const HRESULT enumHr = factory1->EnumAdapters1(idx, &adapter);
        if (enumHr == DXGI_ERROR_NOT_FOUND || FAILED(enumHr) || !adapter) {
            break;
        }

        DXGI_ADAPTER_DESC1 desc{};
        if (SUCCEEDED(adapter->GetDesc1(&desc))) {
            const bool needVendorFix =
                wantVendorFix && shouldRestoreAmdVendorId(desc.VendorId, desc.Description);
            const bool needVramCap =
                wantVramCap && ((desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) == 0u);
            if (needVendorFix || needVramCap) {
                if (installOnAdapter(adapter)) {
                    anyInstalled = true;
                    if (needVendorFix && logFn) {
                        bool expected = false;
                        if (s.loggedOnce.compare_exchange_strong(
                                expected, true, std::memory_order_acq_rel)) {
                            logFn(L"EDPE: restored AMD VendorId 0x1002 for DXVK-spoofed adapter");
                        }
                    }
                    if (needVramCap && logFn) {
                        bool expected = false;
                        if (s.vramCapLoggedOnce.compare_exchange_strong(
                                expected, true, std::memory_order_acq_rel)) {
                            const vram_cap::VramCapConfig capCfg{
                                true,
                                vramReserveMB,
                                fgActive,
                                vram_cap::kDefaultBaseModReserveMB,
                                vram_cap::kDefaultFgActiveReserveMB
                            };
                            const uint64_t physBytes = static_cast<uint64_t>(desc.DedicatedVideoMemory);
                            const uint64_t capBytes = vram_cap::computeCappedVramBytes(physBytes, capCfg);
                            const unsigned long long physMB = physBytes / vram_cap::kMiB;
                            const unsigned long long capMB = capBytes / vram_cap::kMiB;
                            wchar_t msg[256]{};
                            if (vramReserveMB == 0u && physBytes >= vram_cap::kAutoBypassThresholdBytes) {
                                std::swprintf(
                                    msg, 256,
                                    L"EDPE: [MEM-03] VRAM cap armed (auto-bypass on %llu MB >= 16 GiB GPU; VramReserveMB=Auto)",
                                    physMB);
                            } else if (vramReserveMB == 0u) {
                                std::swprintf(
                                    msg, 256,
                                    L"EDPE: [MEM-03] VRAM cap active: %llu MB -> %llu MB (VramReserveMB=Auto, fg=%u)",
                                    physMB, capMB, fgActive ? 1u : 0u);
                            } else {
                                std::swprintf(
                                    msg, 256,
                                    L"EDPE: [MEM-03] VRAM cap active: %llu MB -> %llu MB (VramReserveMB=%u MB, fg=%u)",
                                    physMB, capMB, vramReserveMB, fgActive ? 1u : 0u);
                            }
                            logFn(msg);
                        }
                    }
                }
            }
        }
        adapter->Release();
    }

    factory1->Release();
    return anyInstalled;
}

// Resets hooks and stored original pointers (for isolated unit tests only).
inline void resetStateForTests() {
    shutdown();
    auto& s = detail::state();
    std::lock_guard<std::mutex> lock(s.installMutex);
    s.origGetDesc.store(nullptr, std::memory_order_release);
    s.origGetDesc1.store(nullptr, std::memory_order_release);
    s.origGetDesc2.store(nullptr, std::memory_order_release);
    s.origGetDesc3.store(nullptr, std::memory_order_release);
    s.loggedOnce.store(false, std::memory_order_release);
    s.amdVendorFixEnabled.store(true, std::memory_order_release);
    s.vramCapEnabled.store(false, std::memory_order_release);
    s.vramReserveMB.store(0u, std::memory_order_release);
    s.fgActive.store(false, std::memory_order_release);
    s.gameImageBase.store(0u, std::memory_order_release);
    s.gameImageEnd.store(0u, std::memory_order_release);
    s.vramCapLoggedOnce.store(false, std::memory_order_release);
}

#endif // _WIN32

} // namespace edpe::dxgi_vendor_fix
