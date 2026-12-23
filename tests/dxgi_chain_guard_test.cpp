#include "system_dll.h"

#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>

namespace {

int fail(int code, const char* msg) {
    std::fprintf(stderr, "dxgi_chain_guard_test FAIL [%d]: %s\n", code, msg);
    return code;
}

} // namespace

int main() {
    using edpe::dxgi_chain_guard::isSelfDxgiLoadRequest;
    using edpe::dxgi_chain_guard::validatePeImportDirectory;

    const std::wstring_view selfDir = L"F:\\SteamLibrary\\steamapps\\common\\Elite Dangerous\\Products\\elite-dangerous-odyssey-64";

    // 1. Positive cases: bare names and selfDir paths.
    if (!isSelfDxgiLoadRequest(L"dxgi.dll", selfDir)) {
        return fail(1, "dxgi.dll must be classified as self dxgi request");
    }
    if (!isSelfDxgiLoadRequest(L"DXGI.DLL", selfDir)) {
        return fail(2, "DXGI.DLL must be classified as self dxgi request");
    }
    if (!isSelfDxgiLoadRequest(L"dxgi", selfDir)) {
        return fail(3, "bare dxgi must be classified as self dxgi request");
    }
    if (!isSelfDxgiLoadRequest(
            L"F:\\SteamLibrary\\steamapps\\common\\Elite Dangerous\\Products\\elite-dangerous-odyssey-64\\dxgi.dll",
            selfDir)) {
        return fail(4, "<selfDir>\\dxgi.dll must be classified as self dxgi request");
    }
    if (!isSelfDxgiLoadRequest(
            L"f:/steamlibrary/steamapps/common/elite dangerous/products/elite-dangerous-odyssey-64/DXGI.DLL",
            selfDir)) {
        return fail(5, "mixed-case forward-slash <selfDir>/DXGI.DLL must be classified as self dxgi request");
    }
    if (!isSelfDxgiLoadRequest(L".\\dxgi.dll", selfDir)) {
        return fail(6, ".\\dxgi.dll must be classified as self dxgi request");
    }

    // 2. Negative cases: System32, unrelated DLLs, empty string.
    if (isSelfDxgiLoadRequest(L"C:\\Windows\\System32\\dxgi.dll", selfDir)) {
        return fail(10, "System32\\dxgi.dll must NOT be classified as self dxgi request");
    }
    if (isSelfDxgiLoadRequest(L"d3d11.dll", selfDir)) {
        return fail(11, "d3d11.dll must NOT be classified as self dxgi request");
    }
    if (isSelfDxgiLoadRequest(L"nvngx_dlss.dll", selfDir)) {
        return fail(12, "nvngx_dlss.dll must NOT be classified as self dxgi request");
    }
    if (isSelfDxgiLoadRequest(L"ReShade64.dll", selfDir)) {
        return fail(13, "ReShade64.dll must NOT be classified as self dxgi request");
    }
    if (isSelfDxgiLoadRequest(L"", selfDir)) {
        return fail(14, "empty string must NOT be classified as self dxgi request");
    }
    if (isSelfDxgiLoadRequest(L"C:\\OtherDir\\dxgi.dll", selfDir)) {
        return fail(15, "other directory dxgi.dll must NOT be classified as self dxgi request");
    }

    // 3. PE IAT parser bounds and invalid-buffer safety.
    {
        uint32_t rva = 1u;
        uint32_t sz = 1u;
        uint32_t imgSz = 1u;

        // nullptr buffer.
        if (validatePeImportDirectory(nullptr, 512u, rva, sz, imgSz)) {
            return fail(20, "nullptr buffer must fail PE validation");
        }

        // Empty / too-small buffer.
        std::array<uint8_t, 16> tiny{};
        if (validatePeImportDirectory(tiny.data(), tiny.size(), rva, sz, imgSz)) {
            return fail(21, "too-small buffer must fail PE validation");
        }

        // Corrupt DOS signature.
        std::array<uint8_t, 512> badDos{};
        badDos[0] = 'X';
        badDos[1] = 'Y';
        if (validatePeImportDirectory(badDos.data(), badDos.size(), rva, sz, imgSz)) {
            return fail(22, "corrupt DOS signature must fail PE validation");
        }

        // Valid DOS + PE32+ header with zero ImportDirectory.
        std::array<uint8_t, 512> zeroImport{};
        const uint16_t mz = 0x5A4Du;
        const int32_t lfanew = 0x80;
        const uint32_t peSig = 0x00004550u;
        const uint16_t pe32Plus = 0x020Bu;
        const uint32_t sizeOfImage = 0x2000u;
        const uint32_t numDataDirs = 16u;
        std::memcpy(zeroImport.data() + 0x00, &mz, sizeof(mz));
        std::memcpy(zeroImport.data() + 0x3C, &lfanew, sizeof(lfanew));
        std::memcpy(zeroImport.data() + lfanew, &peSig, sizeof(peSig));
        std::memcpy(zeroImport.data() + lfanew + 24, &pe32Plus, sizeof(pe32Plus));
        std::memcpy(zeroImport.data() + lfanew + 24 + 0x38, &sizeOfImage, sizeof(sizeOfImage));
        std::memcpy(zeroImport.data() + lfanew + 24 + 0x6C, &numDataDirs, sizeof(numDataDirs));
        // Import directory RVA and Size left as 0.
        if (validatePeImportDirectory(zeroImport.data(), zeroImport.size(), rva, sz, imgSz)) {
            return fail(23, "zero ImportDirectory must fail PE validation");
        }

        // Out-of-bounds ImportDirectory (rva + size > sizeOfImage).
        const uint32_t badRva = 0x1F00u;
        const uint32_t badSize = 0x0400u;
        std::memcpy(zeroImport.data() + lfanew + 24 + 0x78, &badRva, sizeof(badRva));
        std::memcpy(zeroImport.data() + lfanew + 24 + 0x7C, &badSize, sizeof(badSize));
        if (validatePeImportDirectory(zeroImport.data(), zeroImport.size(), rva, sz, imgSz)) {
            return fail(24, "out-of-bounds ImportDirectory must fail PE validation");
        }

#ifdef _WIN32
        void* orig = nullptr;
        if (patchModuleIatImport(nullptr, "kernel32.dll", "LoadLibraryW", reinterpret_cast<void*>(&fail), &orig)) {
            return fail(25, "patchModuleIatImport(nullptr) must return false");
        }
        if (patchModuleIatImport(reinterpret_cast<HMODULE>(badDos.data()), "kernel32.dll", "LoadLibraryW",
                                 reinterpret_cast<void*>(&fail), &orig)) {
            return fail(26, "patchModuleIatImport(corrupt DOS) must return false");
        }
        if (patchModuleIatImport(reinterpret_cast<HMODULE>(zeroImport.data()), "kernel32.dll", "LoadLibraryW",
                                 reinterpret_cast<void*>(&fail), &orig)) {
            return fail(27, "patchModuleIatImport(bad ImportDir) must return false");
        }
#endif
    }

    std::printf("dxgi_chain_guard_test PASS\n");
    return 0;
}
