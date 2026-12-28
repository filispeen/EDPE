#include "config.h"
#include "dxgi_vendor_fix.h"
#include "vram_budget_cap.h"

#include <cstdio>
#include <cstring>
#include <cwchar>
#include <filesystem>
#include <string>

namespace {

int fail(int code, const char* msg) {
    std::fprintf(stderr, "vram_budget_cap_test FAIL [%d]: %s\n", code, msg);
    return code;
}

#ifdef _WIN32

static const GUID kIidIdxgiAdapter2 = {
    0x0AA1AE0A, 0xFA0E, 0x4B84, {0x86, 0x44, 0xE0, 0x5F, 0xF8, 0xE5, 0xAC, 0xB5}
};

struct MockAdapter2 {
    void** vtable;
    UINT vendorId;
    const wchar_t* description;
    SIZE_T dedicatedVram;
    UINT flags;
    HRESULT forcedHr;
    int getDescCalls;
    int getDesc1Calls;
    int getDesc2Calls;
};

HRESULT STDMETHODCALLTYPE mockQueryInterface(IUnknown* self, REFIID riid, void** ppv) {
    if (!ppv) return E_POINTER;
    if (riid == kIidIdxgiAdapter2) {
        *ppv = self;
        return S_OK;
    }
    *ppv = nullptr;
    return E_NOINTERFACE;
}

ULONG STDMETHODCALLTYPE mockAddRef(IUnknown*) { return 1; }
ULONG STDMETHODCALLTYPE mockRelease(IUnknown*) { return 1; }

HRESULT STDMETHODCALLTYPE mockGetDesc(IDXGIAdapter* self, DXGI_ADAPTER_DESC* pDesc) {
    auto* m = reinterpret_cast<MockAdapter2*>(self);
    ++m->getDescCalls;
    if (FAILED(m->forcedHr)) return m->forcedHr;
    if (!pDesc) return E_INVALIDARG;
    std::memset(pDesc, 0, sizeof(*pDesc));
    pDesc->VendorId = m->vendorId;
    pDesc->DedicatedVideoMemory = m->dedicatedVram;
    std::wcsncpy(pDesc->Description, m->description, 127);
    return S_OK;
}

HRESULT STDMETHODCALLTYPE mockGetDesc1(IDXGIAdapter1* self, DXGI_ADAPTER_DESC1* pDesc) {
    auto* m = reinterpret_cast<MockAdapter2*>(self);
    ++m->getDesc1Calls;
    if (FAILED(m->forcedHr)) return m->forcedHr;
    if (!pDesc) return E_INVALIDARG;
    std::memset(pDesc, 0, sizeof(*pDesc));
    pDesc->VendorId = m->vendorId;
    pDesc->DedicatedVideoMemory = m->dedicatedVram;
    pDesc->Flags = m->flags;
    std::wcsncpy(pDesc->Description, m->description, 127);
    return S_OK;
}

HRESULT STDMETHODCALLTYPE mockGetDesc2(IDXGIAdapter2* self, DXGI_ADAPTER_DESC2* pDesc) {
    auto* m = reinterpret_cast<MockAdapter2*>(self);
    ++m->getDesc2Calls;
    if (FAILED(m->forcedHr)) return m->forcedHr;
    if (!pDesc) return E_INVALIDARG;
    std::memset(pDesc, 0, sizeof(*pDesc));
    pDesc->VendorId = m->vendorId;
    pDesc->DedicatedVideoMemory = m->dedicatedVram;
    pDesc->Flags = m->flags;
    std::wcsncpy(pDesc->Description, m->description, 127);
    return S_OK;
}

void* mockStubSlot() { return nullptr; }

#endif // _WIN32

} // namespace

int main() {
    using namespace edpe::vram_cap;

    // 1. Reserve math for 8 GB, 12 GB, 16 GB, 24 GB with FG OFF and ON.
    const uint64_t expectedBase = static_cast<uint64_t>(kDefaultBaseModReserveMB) * kMiB;
    const uint64_t expectedFg = static_cast<uint64_t>(kDefaultBaseModReserveMB + kDefaultFgActiveReserveMB) * kMiB;

    VramCapConfig autoFgOff{};
    autoFgOff.enabled = true;
    autoFgOff.manualReserveMB = 0u;
    autoFgOff.fgActive = false;

    VramCapConfig autoFgOn = autoFgOff;
    autoFgOn.fgActive = true;

    if (computeCappedVramBytes(8ull * kGiB, autoFgOff) != (8ull * kGiB - expectedBase)) {
        return fail(1, "8 GiB Auto FG OFF mismatch");
    }
    if (computeCappedVramBytes(8ull * kGiB, autoFgOn) != (8ull * kGiB - expectedFg)) {
        return fail(2, "8 GiB Auto FG ON mismatch");
    }
    if (computeCappedVramBytes(12ull * kGiB, autoFgOff) != (12ull * kGiB - expectedBase)) {
        return fail(3, "12 GiB Auto FG OFF mismatch");
    }
    if (computeCappedVramBytes(12ull * kGiB, autoFgOn) != (12ull * kGiB - expectedFg)) {
        return fail(4, "12 GiB Auto FG ON mismatch");
    }

    // 2. Automatic bypass on >= 16 GiB in Auto mode.
    if (computeCappedVramBytes(16ull * kGiB, autoFgOff) != 16ull * kGiB) {
        return fail(5, "16 GiB Auto FG OFF must bypass");
    }
    if (computeCappedVramBytes(16ull * kGiB, autoFgOn) != 16ull * kGiB) {
        return fail(6, "16 GiB Auto FG ON must bypass");
    }
    if (computeCappedVramBytes(24ull * kGiB, autoFgOn) != 24ull * kGiB) {
        return fail(7, "24 GiB Auto FG ON must bypass");
    }

    // 3. Manual override forces cap even on >= 16 GiB.
    VramCapConfig manual1024{};
    manual1024.enabled = true;
    manual1024.manualReserveMB = 1024u;
    manual1024.fgActive = true;
    if (computeCappedVramBytes(16ull * kGiB, manual1024) != 15ull * kGiB) {
        return fail(8, "16 GiB manual 1024 MB cap mismatch");
    }
    if (computeCappedVramBytes(24ull * kGiB, manual1024) != 23ull * kGiB) {
        return fail(9, "24 GiB manual 1024 MB cap mismatch");
    }

    // 4. Hard 4096 MB floor and non-inflation for <= 4096 MB or 0 B.
    VramCapConfig hugeReserve{};
    hugeReserve.enabled = true;
    hugeReserve.manualReserveMB = 6000u;
    if (computeCappedVramBytes(8ull * kGiB, hugeReserve) != kMinVramFloorBytes) {
        return fail(10, "8 GiB with 6000 MB reserve must clamp to 4096 MiB floor");
    }
    hugeReserve.manualReserveMB = 20000u;
    if (computeCappedVramBytes(12ull * kGiB, hugeReserve) != kMinVramFloorBytes) {
        return fail(11, "12 GiB with reserve > VRAM must clamp to 4096 MiB floor");
    }
    if (computeCappedVramBytes(2048ull * kMiB, autoFgOn) != 2048ull * kMiB) {
        return fail(12, "2048 MiB GPU must pass through unchanged");
    }
    if (computeCappedVramBytes(0ull, autoFgOn) != 0ull) {
        return fail(13, "0 B GPU must pass through unchanged");
    }

    // 5. Disabled cap passes through.
    VramCapConfig disabled = manual1024;
    disabled.enabled = false;
    if (computeCappedVramBytes(12ull * kGiB, disabled) != 12ull * kGiB) {
        return fail(14, "disabled cap must pass through unchanged");
    }

    // 6. Caller module range filter.
    if (!isCallerInGameModule(0x1000u, 0x1000u, 0x2000u)) {
        return fail(15, "imageBase itself must be inside module");
    }
    if (!isCallerInGameModule(0x1FFFull, 0x1000u, 0x2000u)) {
        return fail(16, "imageEnd - 1 must be inside module");
    }
    if (isCallerInGameModule(0x2000u, 0x1000u, 0x2000u)) {
        return fail(17, "imageEnd must be excluded");
    }
    if (isCallerInGameModule(0x0FFFull, 0x1000u, 0x2000u)) {
        return fail(18, "imageBase - 1 must be excluded");
    }
    if (isCallerInGameModule(0x1500u, 0u, 0x2000u)) {
        return fail(19, "invalid imageBase == 0 must fail closed to pass-through");
    }
    if (isCallerInGameModule(0x1500u, 0x2000u, 0x1000u)) {
        return fail(20, "invalid imageEnd <= imageBase must fail closed");
    }

    // 7. INI parser.
    if (parseVramReserveMB(nullptr) != 0u ||
        parseVramReserveMB(L"") != 0u ||
        parseVramReserveMB(L"Auto") != 0u ||
        parseVramReserveMB(L" auto ") != 0u ||
        parseVramReserveMB(L"0") != 0u ||
        parseVramReserveMB(L"-1") != 0u ||
        parseVramReserveMB(L"bad") != 0u) {
        return fail(21, "parseVramReserveMB non-manual cases failed");
    }
    if (parseVramReserveMB(L"1024") != 1024u ||
        parseVramReserveMB(L" 2048 ") != 2048u ||
        parseVramReserveMB(L"999999") != kMaxManualReserveMB) {
        return fail(22, "parseVramReserveMB numeric/clamp cases failed");
    }

#ifdef _WIN32
    // 8. Config [Memory] round-trip.
    {
        const std::filesystem::path tmpIni =
            std::filesystem::temp_directory_path() / L"edpe_vram_budget_cap_test.ini";
        std::filesystem::remove(tmpIni);

        edpe::Config cfgDefault;
        cfgDefault.loadFrom(tmpIni.wstring());
        if (!cfgDefault.gameVramCap || cfgDefault.vramReserveMB != 0u) {
            return fail(23, "default [Memory] config mismatch");
        }
        const std::string serAuto = cfgDefault.serializeIni();
        if (serAuto.find("[Memory]") == std::string::npos ||
            serAuto.find("GameVramCap=1") == std::string::npos ||
            serAuto.find("VramReserveMB=Auto") == std::string::npos) {
            return fail(24, "serializeIni missing default [Memory] entries");
        }

        cfgDefault.gameVramCap = false;
        cfgDefault.vramReserveMB = 1536u;
        if (!cfgDefault.saveTo(tmpIni.wstring())) {
            return fail(25, "failed to save temp INI");
        }
        edpe::Config reloaded;
        reloaded.loadFrom(tmpIni.wstring());
        std::filesystem::remove(tmpIni);
        if (reloaded.gameVramCap || reloaded.vramReserveMB != 1536u) {
            return fail(26, "[Memory] round-trip reload mismatch");
        }
    }

    // 9. Mock COM IDXGIAdapter / IDXGIAdapter1 / IDXGIAdapter2 vtable chain test.
    {
        edpe::dxgi_vendor_fix::resetStateForTests();

        uintptr_t selfBase = 0u;
        uintptr_t selfEnd = 0u;
        if (!resolveCurrentProcessImageBounds(selfBase, selfEnd)) {
            return fail(30, "resolveCurrentProcessImageBounds failed");
        }

        void* fakeVtable[19]{};
        for (size_t i = 0; i < 19; ++i) fakeVtable[i] = reinterpret_cast<void*>(&mockStubSlot);
        fakeVtable[0] = reinterpret_cast<void*>(&mockQueryInterface);
        fakeVtable[1] = reinterpret_cast<void*>(&mockAddRef);
        fakeVtable[2] = reinterpret_cast<void*>(&mockRelease);
        fakeVtable[edpe::dxgi_vendor_fix::kSlotGetDesc] = reinterpret_cast<void*>(&mockGetDesc);
        fakeVtable[edpe::dxgi_vendor_fix::kSlotGetDesc1] = reinterpret_cast<void*>(&mockGetDesc1);
        fakeVtable[edpe::dxgi_vendor_fix::kSlotGetDesc2] = reinterpret_cast<void*>(&mockGetDesc2);

        MockAdapter2 mock{};
        mock.vtable = fakeVtable;
        mock.vendorId = edpe::dxgi_vendor_fix::kNvidiaVendorId;
        mock.description = L"AMD Radeon RX 6700 XT";
        mock.dedicatedVram = static_cast<SIZE_T>(12ull * kGiB);
        mock.flags = 0u;
        mock.forcedHr = S_OK;

        auto* iface1 = reinterpret_cast<IDXGIAdapter1*>(&mock);
        auto* iface2 = reinterpret_cast<IDXGIAdapter2*>(&mock);

        if (!edpe::dxgi_vendor_fix::installOnAdapter(iface1)) {
            return fail(31, "installOnAdapter failed on mock IDXGIAdapter2");
        }

        // 9a. Caller inside module bounds -> AMD VendorId fix + VRAM cap applied on slots 8, 10, 11.
        edpe::dxgi_vendor_fix::configureVramCap(true, 0u, true, selfBase, selfEnd);
        const SIZE_T expectedCapped = static_cast<SIZE_T>(12ull * kGiB - expectedFg);

        DXGI_ADAPTER_DESC d0{};
        if (FAILED(iface1->GetDesc(&d0)) ||
            d0.VendorId != edpe::dxgi_vendor_fix::kAmdVendorId ||
            d0.DedicatedVideoMemory != expectedCapped) {
            return fail(32, "GetDesc chain (VendorId + VRAM cap) mismatch");
        }

        DXGI_ADAPTER_DESC1 d1{};
        if (FAILED(iface1->GetDesc1(&d1)) ||
            d1.VendorId != edpe::dxgi_vendor_fix::kAmdVendorId ||
            d1.DedicatedVideoMemory != expectedCapped) {
            return fail(33, "GetDesc1 chain (VendorId + VRAM cap) mismatch");
        }

        DXGI_ADAPTER_DESC2 d2{};
        if (FAILED(iface2->GetDesc2(&d2)) ||
            d2.VendorId != edpe::dxgi_vendor_fix::kAmdVendorId ||
            d2.DedicatedVideoMemory != expectedCapped) {
            return fail(34, "GetDesc2 chain (VendorId + VRAM cap) mismatch");
        }

        // 9b. Caller outside module bounds (simulating NGX/FSR/XeSS/DXVK) -> VRAM untouched, VendorId still restored.
        const uintptr_t disjointBase = selfEnd + 0x100000ull;
        const uintptr_t disjointEnd = disjointBase + 0x100000ull;
        edpe::dxgi_vendor_fix::configureVramCap(true, 0u, true, disjointBase, disjointEnd);

        DXGI_ADAPTER_DESC1 dOut{};
        if (FAILED(iface1->GetDesc1(&dOut)) ||
            dOut.VendorId != edpe::dxgi_vendor_fix::kAmdVendorId ||
            dOut.DedicatedVideoMemory != static_cast<SIZE_T>(12ull * kGiB)) {
            return fail(35, "outside-caller GetDesc1 must preserve full physical VRAM");
        }

        // 9c. Invalid bounds (0, 0) -> pass-through VRAM.
        edpe::dxgi_vendor_fix::configureVramCap(true, 1024u, false, 0u, 0u);
        DXGI_ADAPTER_DESC1 dInvalid{};
        if (FAILED(iface1->GetDesc1(&dInvalid)) ||
            dInvalid.DedicatedVideoMemory != static_cast<SIZE_T>(12ull * kGiB)) {
            return fail(36, "invalid bounds must pass through full physical VRAM");
        }

        // 9d. shutdown() restores original vtable pointers for slots 8, 10, 11.
        edpe::dxgi_vendor_fix::shutdown();
        if (fakeVtable[edpe::dxgi_vendor_fix::kSlotGetDesc] != reinterpret_cast<void*>(&mockGetDesc) ||
            fakeVtable[edpe::dxgi_vendor_fix::kSlotGetDesc1] != reinterpret_cast<void*>(&mockGetDesc1) ||
            fakeVtable[edpe::dxgi_vendor_fix::kSlotGetDesc2] != reinterpret_cast<void*>(&mockGetDesc2)) {
            return fail(37, "shutdown() did not restore original vtable slots 8/10/11");
        }

        edpe::dxgi_vendor_fix::resetStateForTests();
    }
#endif // _WIN32

    std::printf("vram_budget_cap_test PASS\n");
    return 0;
}
