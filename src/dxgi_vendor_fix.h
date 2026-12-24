#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string_view>

#ifdef _WIN32
#include <dxgi1_6.h>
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

struct HookState {
    std::mutex installMutex;
    std::atomic<GetDescFn> origGetDesc{nullptr};
    std::atomic<GetDesc1Fn> origGetDesc1{nullptr};
    std::atomic<GetDesc2Fn> origGetDesc2{nullptr};
    std::atomic<GetDesc3Fn> origGetDesc3{nullptr};
    std::atomic<bool> loggedOnce{false};
};

inline HookState& state() {
    static HookState s_state;
    return s_state;
}

inline HRESULT STDMETHODCALLTYPE hookedGetDesc(IDXGIAdapter* self, DXGI_ADAPTER_DESC* pDesc) {
    const auto orig = state().origGetDesc.load(std::memory_order_acquire);
    if (!orig) return E_FAIL;
    const HRESULT hr = orig(self, pDesc);
    if (SUCCEEDED(hr) && pDesc && shouldRestoreAmdVendorId(pDesc->VendorId, pDesc->Description)) {
        pDesc->VendorId = kAmdVendorId;
    }
    return hr;
}

inline HRESULT STDMETHODCALLTYPE hookedGetDesc1(IDXGIAdapter1* self, DXGI_ADAPTER_DESC1* pDesc) {
    const auto orig = state().origGetDesc1.load(std::memory_order_acquire);
    if (!orig) return E_FAIL;
    const HRESULT hr = orig(self, pDesc);
    if (SUCCEEDED(hr) && pDesc && shouldRestoreAmdVendorId(pDesc->VendorId, pDesc->Description)) {
        pDesc->VendorId = kAmdVendorId;
    }
    return hr;
}

inline HRESULT STDMETHODCALLTYPE hookedGetDesc2(IDXGIAdapter2* self, DXGI_ADAPTER_DESC2* pDesc) {
    const auto orig = state().origGetDesc2.load(std::memory_order_acquire);
    if (!orig) return E_FAIL;
    const HRESULT hr = orig(self, pDesc);
    if (SUCCEEDED(hr) && pDesc && shouldRestoreAmdVendorId(pDesc->VendorId, pDesc->Description)) {
        pDesc->VendorId = kAmdVendorId;
    }
    return hr;
}

inline HRESULT STDMETHODCALLTYPE hookedGetDesc3(IDXGIAdapter4* self, DXGI_ADAPTER_DESC3* pDesc) {
    const auto orig = state().origGetDesc3.load(std::memory_order_acquire);
    if (!orig) return E_FAIL;
    const HRESULT hr = orig(self, pDesc);
    if (SUCCEEDED(hr) && pDesc && shouldRestoreAmdVendorId(pDesc->VendorId, pDesc->Description)) {
        pDesc->VendorId = kAmdVendorId;
    }
    return hr;
}

template <typename Fn>
inline bool patchAdapterVtableSlot(void* comObj,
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
    }

    DWORD unusedProtect = 0;
    VirtualProtect(&vtable[slotIndex], sizeof(void*), oldProtect, &unusedProtect);
    return true;
}

} // namespace detail

// Installs idempotent vtable hooks on an adapter's GetDesc / GetDesc1 (and GetDesc2 / GetDesc3
// when supported via QueryInterface). Fail-open: returns false if patching fails.
inline bool installOnAdapter(IDXGIAdapter1* adapter) {
    if (!adapter) return false;
    auto& s = detail::state();
    std::lock_guard<std::mutex> lock(s.installMutex);

    const bool ok0 = detail::patchAdapterVtableSlot(
        adapter, kSlotGetDesc, &detail::hookedGetDesc, s.origGetDesc);
    const bool ok1 = detail::patchAdapterVtableSlot(
        adapter, kSlotGetDesc1, &detail::hookedGetDesc1, s.origGetDesc1);

    IDXGIAdapter2* adapter2 = nullptr;
    if (SUCCEEDED(adapter->QueryInterface(__uuidof(IDXGIAdapter2),
                                          reinterpret_cast<void**>(&adapter2))) &&
        adapter2) {
        detail::patchAdapterVtableSlot(
            adapter2, kSlotGetDesc2, &detail::hookedGetDesc2, s.origGetDesc2);
        adapter2->Release();
    }

    IDXGIAdapter4* adapter4 = nullptr;
    if (SUCCEEDED(adapter->QueryInterface(__uuidof(IDXGIAdapter4),
                                          reinterpret_cast<void**>(&adapter4))) &&
        adapter4) {
        detail::patchAdapterVtableSlot(
            adapter4, kSlotGetDesc3, &detail::hookedGetDesc3, s.origGetDesc3);
        adapter4->Release();
    }

    return ok0 || ok1;
}

// Enumerates adapters from a newly created DXGI factory and installs AMD VendorId
// restoration hooks on any DXVK-spoofed AMD adapter. Active only when enabled and under Wine.
inline bool applyToFactory(IUnknown* factoryObj,
                           bool enabled,
                           bool underWine,
                           void (*logFn)(const wchar_t*) = nullptr) {
    if (!enabled || !underWine || !factoryObj) return false;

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

// Resets stored original pointers (for isolated unit tests only).
inline void resetStateForTests() {
    auto& s = detail::state();
    std::lock_guard<std::mutex> lock(s.installMutex);
    s.origGetDesc.store(nullptr, std::memory_order_release);
    s.origGetDesc1.store(nullptr, std::memory_order_release);
    s.origGetDesc2.store(nullptr, std::memory_order_release);
    s.origGetDesc3.store(nullptr, std::memory_order_release);
    s.loggedOnce.store(false, std::memory_order_release);
}

#endif // _WIN32

} // namespace edpe::dxgi_vendor_fix
