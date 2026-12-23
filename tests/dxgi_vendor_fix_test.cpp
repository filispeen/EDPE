#include "dxgi_vendor_fix.h"

#include <cstdio>
#include <cstring>
#include <cwchar>

namespace {

int fail(int code, const char* msg) {
    std::fprintf(stderr, "dxgi_vendor_fix_test FAIL [%d]: %s\n", code, msg);
    return code;
}

#ifdef _WIN32

struct MockAdapter1 {
    void** vtable;
    UINT vendorId;
    const wchar_t* description;
    HRESULT forcedHr;
    int getDescCalls;
    int getDesc1Calls;
};

HRESULT STDMETHODCALLTYPE mockQueryInterface(IUnknown*, REFIID, void** ppv) {
    if (ppv) *ppv = nullptr;
    return E_NOINTERFACE;
}

ULONG STDMETHODCALLTYPE mockAddRef(IUnknown*) { return 1; }
ULONG STDMETHODCALLTYPE mockRelease(IUnknown*) { return 1; }

HRESULT STDMETHODCALLTYPE mockGetDesc(IDXGIAdapter* self, DXGI_ADAPTER_DESC* pDesc) {
    auto* m = reinterpret_cast<MockAdapter1*>(self);
    ++m->getDescCalls;
    if (FAILED(m->forcedHr)) return m->forcedHr;
    if (!pDesc) return E_INVALIDARG;
    std::memset(pDesc, 0, sizeof(*pDesc));
    pDesc->VendorId = m->vendorId;
    std::wcsncpy(pDesc->Description, m->description, 127);
    return S_OK;
}

HRESULT STDMETHODCALLTYPE mockGetDesc1(IDXGIAdapter1* self, DXGI_ADAPTER_DESC1* pDesc) {
    auto* m = reinterpret_cast<MockAdapter1*>(self);
    ++m->getDesc1Calls;
    if (FAILED(m->forcedHr)) return m->forcedHr;
    if (!pDesc) return E_INVALIDARG;
    std::memset(pDesc, 0, sizeof(*pDesc));
    pDesc->VendorId = m->vendorId;
    std::wcsncpy(pDesc->Description, m->description, 127);
    return S_OK;
}

void* mockStubSlot() { return nullptr; }

#endif // _WIN32

} // namespace

int main() {
    using edpe::dxgi_vendor_fix::kAmdVendorId;
    using edpe::dxgi_vendor_fix::kNvidiaVendorId;
    using edpe::dxgi_vendor_fix::shouldRestoreAmdVendorId;

    // 1. Pure predicate checks.
    if (!shouldRestoreAmdVendorId(kNvidiaVendorId, L"AMD Radeon RX 9070 XT")) {
        return fail(1, "expected true for 0x10DE + AMD Radeon RX 9070 XT");
    }
    if (!shouldRestoreAmdVendorId(kNvidiaVendorId, L"AMD RADV NAVI48")) {
        return fail(2, "expected true for 0x10DE + AMD RADV NAVI48");
    }
    if (!shouldRestoreAmdVendorId(kNvidiaVendorId, L"radv navi48")) {
        return fail(3, "expected case-insensitive match for radv");
    }
    if (shouldRestoreAmdVendorId(kNvidiaVendorId, L"NVIDIA GeForce RTX 4080")) {
        return fail(4, "expected false for genuine NVIDIA RTX GPU");
    }
    if (shouldRestoreAmdVendorId(kNvidiaVendorId, L"NVIDIA GeForce GTX 1080 Ti")) {
        return fail(5, "expected false for genuine NVIDIA GTX GPU");
    }
    if (shouldRestoreAmdVendorId(kAmdVendorId, L"AMD Radeon RX 9070 XT")) {
        return fail(6, "expected false when VendorId is already 0x1002");
    }
    if (shouldRestoreAmdVendorId(0x8086u, L"Intel(R) Arc(TM) A770")) {
        return fail(7, "expected false for Intel Arc GPU");
    }
    if (shouldRestoreAmdVendorId(kNvidiaVendorId, L"")) {
        return fail(8, "expected false for empty description");
    }
    if (shouldRestoreAmdVendorId(kNvidiaVendorId, L"Microsoft Basic Render Driver")) {
        return fail(9, "expected false for Microsoft Basic Render Driver");
    }
    if (shouldRestoreAmdVendorId(kNvidiaVendorId, L"NVIDIA GeForce AMD Compat")) {
        return fail(10, "expected false when description contains NVIDIA/GeForce");
    }

#ifdef _WIN32
    // 2. Mock COM IDXGIAdapter1 vtable hook installation, restoration, idempotency, and error pass-through.
    {
        edpe::dxgi_vendor_fix::resetStateForTests();

        void* fakeVtable[19]{};
        for (size_t i = 0; i < 19; ++i) fakeVtable[i] = reinterpret_cast<void*>(&mockStubSlot);
        fakeVtable[0] = reinterpret_cast<void*>(&mockQueryInterface);
        fakeVtable[1] = reinterpret_cast<void*>(&mockAddRef);
        fakeVtable[2] = reinterpret_cast<void*>(&mockRelease);
        fakeVtable[edpe::dxgi_vendor_fix::kSlotGetDesc] = reinterpret_cast<void*>(&mockGetDesc);
        fakeVtable[edpe::dxgi_vendor_fix::kSlotGetDesc1] = reinterpret_cast<void*>(&mockGetDesc1);

        MockAdapter1 mock{};
        mock.vtable = fakeVtable;
        mock.vendorId = kNvidiaVendorId;
        mock.description = L"AMD Radeon RX 9070 XT";
        mock.forcedHr = S_OK;

        auto* iface = reinterpret_cast<IDXGIAdapter1*>(&mock);

        // First install.
        if (!edpe::dxgi_vendor_fix::installOnAdapter(iface)) {
            return fail(20, "installOnAdapter failed on mock IDXGIAdapter1");
        }
        // Idempotent second install must not chain onto itself.
        if (!edpe::dxgi_vendor_fix::installOnAdapter(iface)) {
            return fail(21, "second installOnAdapter failed");
        }

        // Verify GetDesc restores 0x1002.
        DXGI_ADAPTER_DESC desc0{};
        if (FAILED(iface->GetDesc(&desc0)) || desc0.VendorId != kAmdVendorId) {
            return fail(22, "hooked GetDesc did not restore VendorId 0x1002");
        }
        if (mock.getDescCalls != 1) {
            return fail(23, "hooked GetDesc called original unexpected number of times");
        }

        // Verify GetDesc1 restores 0x1002.
        DXGI_ADAPTER_DESC1 desc1{};
        if (FAILED(iface->GetDesc1(&desc1)) || desc1.VendorId != kAmdVendorId) {
            return fail(24, "hooked GetDesc1 did not restore VendorId 0x1002");
        }
        if (mock.getDesc1Calls != 1) {
            return fail(25, "hooked GetDesc1 called original unexpected number of times");
        }

        // Genuine NVIDIA description must remain 0x10DE.
        mock.description = L"NVIDIA GeForce RTX 4080";
        DXGI_ADAPTER_DESC1 nvDesc{};
        if (FAILED(iface->GetDesc1(&nvDesc)) || nvDesc.VendorId != kNvidiaVendorId) {
            return fail(26, "hooked GetDesc1 erroneously modified genuine NVIDIA VendorId");
        }

        // FAILED(hr) must pass through without modifying output struct.
        mock.description = L"AMD Radeon RX 9070 XT";
        mock.forcedHr = E_ACCESSDENIED;
        DXGI_ADAPTER_DESC1 errDesc{};
        errDesc.VendorId = 0xDEADBEEFu;
        const HRESULT errHr = iface->GetDesc1(&errDesc);
        if (errHr != E_ACCESSDENIED || errDesc.VendorId != 0xDEADBEEFu) {
            return fail(27, "hooked GetDesc1 must not modify struct on FAILED(hr)");
        }

        edpe::dxgi_vendor_fix::resetStateForTests();
    }
#endif // _WIN32

    std::printf("dxgi_vendor_fix_test PASS\n");
    return 0;
}
