#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <cwchar>
#include <filesystem>
#include <string>
#include <string_view>
#include "mod_compat_logic.h"

#ifdef _WIN32
#include <windows.h>
#endif

namespace edpe::dxgi_chain_guard {

namespace detail {

inline wchar_t toAsciiLowerW(wchar_t ch) noexcept {
    if (ch >= L'A' && ch <= L'Z') {
        return static_cast<wchar_t>(ch - L'A' + L'a');
    }
    return ch;
}

inline bool equalsAsciiIgnoreCaseW(std::wstring_view a, std::wstring_view b) noexcept {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        if (toAsciiLowerW(a[i]) != toAsciiLowerW(b[i])) return false;
    }
    return true;
}

inline std::wstring normalizeDirPathW(std::wstring_view dir) {
    std::wstring out;
    out.reserve(dir.size());
    for (wchar_t ch : dir) {
        out.push_back(ch == L'/' ? L'\\' : toAsciiLowerW(ch));
    }
    while (out.size() > 1 && out.back() == L'\\' &&
           !(out.size() == 3 && out[1] == L':')) {
        out.pop_back();
    }
    return out;
}

} // namespace detail

// Classifies whether a LoadLibrary* request from a chained dxgi.dll module targets
// EDPE's own dxgi.dll (bare "dxgi" / "dxgi.dll", relative ".\dxgi.dll", or a path
// inside selfDir) rather than System32\dxgi.dll or an unrelated DLL.
inline bool isSelfDxgiLoadRequest(std::wstring_view requested,
                                  std::wstring_view selfDir) noexcept {
    while (!requested.empty() && (requested.front() == L' ' || requested.front() == L'\t' || requested.front() == L'"')) {
        requested.remove_prefix(1);
    }
    while (!requested.empty() && (requested.back() == L' ' || requested.back() == L'\t' || requested.back() == L'"')) {
        requested.remove_suffix(1);
    }
    if (requested.empty()) return false;

    const size_t lastSlash = requested.find_last_of(L"\\/");
    const std::wstring_view filename =
        (lastSlash == std::wstring_view::npos) ? requested : requested.substr(lastSlash + 1);

    if (!detail::equalsAsciiIgnoreCaseW(filename, L"dxgi.dll") &&
        !detail::equalsAsciiIgnoreCaseW(filename, L"dxgi")) {
        return false;
    }

    // Bare module name ("dxgi.dll" / "dxgi") resolves against the application directory first.
    if (lastSlash == std::wstring_view::npos) {
        if (requested.find(L':') != std::wstring_view::npos) {
            return false;
        }
        return true;
    }

    const std::wstring_view dirPart = requested.substr(0, lastSlash);
    if (dirPart == L".") {
        return true;
    }
    if (selfDir.empty()) {
        return false;
    }
    return detail::normalizeDirPathW(dirPart) == detail::normalizeDirPathW(selfDir);
}

// Bounds-checked PE32+ import directory validator. Works on both mapped modules and
// raw buffers in unit tests; returns false without throwing on any invalid/truncated input.
inline bool validatePeImportDirectory(const void* moduleBase,
                                      size_t bufferBytes,
                                      uint32_t& outImportRva,
                                      uint32_t& outImportSize,
                                      uint32_t& outSizeOfImage) noexcept {
    outImportRva = 0u;
    outImportSize = 0u;
    outSizeOfImage = 0u;

    if (!moduleBase || bufferBytes < 64u) return false;
    const auto* base = static_cast<const uint8_t*>(moduleBase);

    // IMAGE_DOS_HEADER: e_magic at 0x00 (uint16_t = 0x5A4D "MZ"), e_lfanew at 0x3C (int32_t).
    uint16_t dosMagic = 0u;
    std::memcpy(&dosMagic, base, sizeof(dosMagic));
    if (dosMagic != 0x5A4Du) return false;

    int32_t lfanew = 0;
    std::memcpy(&lfanew, base + 0x3Cu, sizeof(lfanew));
    if (lfanew < 64 || static_cast<size_t>(lfanew) + 0x108u > bufferBytes) {
        return false;
    }

    const uint8_t* nt = base + static_cast<size_t>(lfanew);
    uint32_t ntSig = 0u;
    std::memcpy(&ntSig, nt, sizeof(ntSig));
    if (ntSig != 0x00004550u) return false; // "PE\0\0"

    // Optional header starts at nt + 24 (4-byte Signature + 20-byte IMAGE_FILE_HEADER).
    const uint8_t* opt = nt + 24u;
    uint16_t optMagic = 0u;
    std::memcpy(&optMagic, opt, sizeof(optMagic));
    if (optMagic != 0x020Bu) return false; // PE32+ (64-bit)

    // In IMAGE_OPTIONAL_HEADER64:
    //   SizeOfImage         at offset 0x38 (56)
    //   NumberOfRvaAndSizes at offset 0x6C (108)
    //   DataDirectory[1] (IMPORT) at offset 0x70 + 8 = 0x78 (120)
    uint32_t sizeOfImage = 0u;
    uint32_t numDataDirs = 0u;
    uint32_t importRva = 0u;
    uint32_t importSize = 0u;
    std::memcpy(&sizeOfImage, opt + 0x38u, sizeof(sizeOfImage));
    std::memcpy(&numDataDirs, opt + 0x6Cu, sizeof(numDataDirs));
    if (numDataDirs <= 1u || sizeOfImage == 0u) return false;

    std::memcpy(&importRva, opt + 0x78u, sizeof(importRva));
    std::memcpy(&importSize, opt + 0x7Cu, sizeof(importSize));
    if (importRva == 0u || importSize == 0u) return false;
    if (static_cast<uint64_t>(importRva) + static_cast<uint64_t>(importSize) >
        static_cast<uint64_t>(sizeOfImage)) {
        return false;
    }

    outImportRva = importRva;
    outImportSize = importSize;
    outSizeOfImage = sizeOfImage;
    return true;
}

} // namespace edpe::dxgi_chain_guard

#ifdef _WIN32

inline HMODULE LoadSystemDll(const wchar_t* name) {
    wchar_t path[MAX_PATH];
    const UINT length = GetSystemDirectoryW(path, MAX_PATH);
    if (!length || length >= MAX_PATH || length + 1 + wcslen(name) >= MAX_PATH) return nullptr;
    path[length] = L'\\';
    wcscpy_s(path + length + 1, MAX_PATH - length - 1, name);
    HMODULE mod = LoadLibraryExW(path, nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!mod) return nullptr;
    HMODULE selfMod = nullptr;
    if (GetModuleHandleExW(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCWSTR>(&LoadSystemDll), &selfMod) &&
        selfMod && mod == selfMod) {
        FreeLibrary(mod);
        return nullptr;
    }
    return mod;
}

inline edpe::mod_compat::FileIdentity GetFileIdentityForPath(const wchar_t* path) {
    edpe::mod_compat::FileIdentity id{};
    if (!path || path[0] == L'\0') return id;
    HANDLE hFile = CreateFileW(
        path, 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hFile == INVALID_HANDLE_VALUE) return id;
    BY_HANDLE_FILE_INFORMATION info{};
    if (GetFileInformationByHandle(hFile, &info)) {
        id.volumeSerial = static_cast<uint32_t>(info.dwVolumeSerialNumber);
        id.indexHigh = static_cast<uint32_t>(info.nFileIndexHigh);
        id.indexLow = static_cast<uint32_t>(info.nFileIndexLow);
        id.valid = true;
    }
    CloseHandle(hFile);
    return id;
}

inline std::string SystemDllWideToUtf8(const std::wstring& ws) {
    if (ws.empty()) return {};
    const int needed = WideCharToMultiByte(
        CP_UTF8, 0, ws.c_str(), static_cast<int>(ws.size()), nullptr, 0, nullptr, nullptr);
    if (needed <= 0) return {};
    std::string out(static_cast<size_t>(needed), '\0');
    WideCharToMultiByte(
        CP_UTF8, 0, ws.c_str(), static_cast<int>(ws.size()), out.data(), needed, nullptr, nullptr);
    return out;
}

inline bool IsSelfChainPath(HMODULE selfMod, const wchar_t* candidatePath) {
    if (!selfMod || !candidatePath || candidatePath[0] == L'\0') return false;
    wchar_t selfPathBuf[MAX_PATH]{};
    const DWORD selfLen = GetModuleFileNameW(selfMod, selfPathBuf, MAX_PATH);
    if (selfLen == 0 || selfLen >= MAX_PATH) return false;

    std::error_code ec;
    const std::filesystem::path selfCanon = std::filesystem::weakly_canonical(selfPathBuf, ec);
    const std::wstring selfStr = (!ec && !selfCanon.empty()) ? selfCanon.wstring() : std::wstring(selfPathBuf, selfLen);
    ec.clear();
    const std::filesystem::path candCanon = std::filesystem::weakly_canonical(candidatePath, ec);
    const std::wstring candStr = (!ec && !candCanon.empty()) ? candCanon.wstring() : std::wstring(candidatePath);

    const auto selfId = GetFileIdentityForPath(selfStr.c_str());
    const auto candId = GetFileIdentityForPath(candStr.c_str());
    return edpe::mod_compat::isSelfChainTarget(
        SystemDllWideToUtf8(selfStr), SystemDllWideToUtf8(candStr), selfId, candId);
}

inline HMODULE LoadChainedOrSystemDll(const wchar_t* systemName,
                                      const wchar_t* chainPath,
                                      std::wstring* outChainedPath = nullptr) {
    if (outChainedPath) outChainedPath->clear();
    if (chainPath && chainPath[0] != L'\0') {
        std::filesystem::path target(chainPath);
        if (!target.is_absolute()) {
            wchar_t exePath[MAX_PATH]{};
            const DWORD len = GetModuleFileNameW(nullptr, exePath, MAX_PATH);
            if (len > 0 && len < MAX_PATH) {
                target = std::filesystem::path(exePath).parent_path() / target;
            }
        }
        const std::wstring resolved = target.wstring();
        HMODULE selfMod = nullptr;
        GetModuleHandleExW(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCWSTR>(&LoadSystemDll), &selfMod);

        // Pre-load canonical path + file-index self-chain guard (blocks hardlinks/symlinks/path aliases
        // before LoadLibraryExW can invoke DllMain recursively).
        if (!IsSelfChainPath(selfMod, resolved.c_str())) {
            HMODULE mod = LoadLibraryExW(resolved.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
            if (!mod) {
                mod = LoadLibraryW(resolved.c_str());
            }
            if (mod) {
                if (selfMod && mod == selfMod) {
                    FreeLibrary(mod);
                } else {
                    if (outChainedPath) *outChainedPath = resolved;
                    return mod;
                }
            }
        }
    }
    return LoadSystemDll(systemName);
}

inline void* ResolvePeExportRaw(HMODULE module, const char* procName) {
    if (!module || !procName) return nullptr;
    const auto* base = reinterpret_cast<const unsigned char*>(module);
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return nullptr;
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return nullptr;
    const auto& expDir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
    if (expDir.VirtualAddress == 0 || expDir.Size == 0) return nullptr;
    const auto* exp = reinterpret_cast<const IMAGE_EXPORT_DIRECTORY*>(base + expDir.VirtualAddress);
    const auto* funcs = reinterpret_cast<const DWORD*>(base + exp->AddressOfFunctions);
    const auto* names = reinterpret_cast<const DWORD*>(base + exp->AddressOfNames);
    const auto* ordinals = reinterpret_cast<const WORD*>(base + exp->AddressOfNameOrdinals);
    for (DWORD i = 0; i < exp->NumberOfNames; ++i) {
        const char* name = reinterpret_cast<const char*>(base + names[i]);
        if (std::strcmp(name, procName) == 0) {
            const DWORD rva = funcs[ordinals[i]];
            if (rva >= expDir.VirtualAddress && rva < expDir.VirtualAddress + expDir.Size) {
                return nullptr; // Forwarded export: let GetProcAddress handle it.
            }
            return const_cast<unsigned char*>(base + rva);
        }
    }
    return nullptr;
}

inline bool IsAddressInRenderDocModule(const void* addr) {
    if (!addr) return false;
    const HMODULE rdoc = GetModuleHandleW(L"renderdoc.dll");
    if (!rdoc) return false;
    HMODULE owner = nullptr;
    if (!GetModuleHandleExW(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
            GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            static_cast<LPCWSTR>(addr), &owner)) {
        return false;
    }
    return owner == rdoc;
}

// Patches a single named import in targetMod's Import Address Table (IAT).
// Touches only targetMod; validates PE headers and bounds before dereferencing.
inline bool patchModuleIatImport(HMODULE targetMod,
                                 const char* importDll,
                                 const char* funcName,
                                 void* replacement,
                                 void** outOriginal) {
    if (outOriginal) *outOriginal = nullptr;
    if (!targetMod || !importDll || !importDll[0] || !funcName || !funcName[0] || !replacement) {
        return false;
    }

    uint32_t importRva = 0u;
    uint32_t importSize = 0u;
    uint32_t sizeOfImage = 0u;
    if (!edpe::dxgi_chain_guard::validatePeImportDirectory(
            reinterpret_cast<const void*>(targetMod),
            static_cast<size_t>(0x10000000u),
            importRva, importSize, sizeOfImage)) {
        return false;
    }

    auto* base = reinterpret_cast<uint8_t*>(targetMod);
    const auto* desc = reinterpret_cast<const IMAGE_IMPORT_DESCRIPTOR*>(base + importRva);
    const size_t maxDescs = importSize / sizeof(IMAGE_IMPORT_DESCRIPTOR);

    for (size_t d = 0; d < maxDescs; ++d, ++desc) {
        if (desc->Name == 0 && desc->FirstThunk == 0) break;
        if (desc->Name == 0 || desc->Name >= sizeOfImage) continue;
        if (desc->OriginalFirstThunk == 0 || desc->OriginalFirstThunk >= sizeOfImage) continue;
        if (desc->FirstThunk == 0 || desc->FirstThunk >= sizeOfImage) continue;

        const char* dllName = reinterpret_cast<const char*>(base + desc->Name);
        if (_stricmp(dllName, importDll) != 0) continue;

        const auto* origThunk =
            reinterpret_cast<const IMAGE_THUNK_DATA*>(base + desc->OriginalFirstThunk);
        auto* iatThunk = reinterpret_cast<IMAGE_THUNK_DATA*>(base + desc->FirstThunk);

        for (; origThunk->u1.AddressOfData != 0; ++origThunk, ++iatThunk) {
            if (IMAGE_SNAP_BY_ORDINAL(origThunk->u1.Ordinal)) continue;
            const uint64_t hintNameRva = static_cast<uint64_t>(origThunk->u1.AddressOfData);
            if (hintNameRva + sizeof(WORD) + 1u >= static_cast<uint64_t>(sizeOfImage)) continue;

            const auto* byName = reinterpret_cast<const IMAGE_IMPORT_BY_NAME*>(base + hintNameRva);
            if (std::strcmp(reinterpret_cast<const char*>(byName->Name), funcName) != 0) continue;

            void* const existing = reinterpret_cast<void*>(iatThunk->u1.Function);
            if (existing == replacement) {
                return true; // Already patched (idempotent).
            }

            DWORD oldProtect = 0;
            if (!VirtualProtect(&iatThunk->u1.Function, sizeof(iatThunk->u1.Function),
                                PAGE_READWRITE, &oldProtect)) {
                return false;
            }
            if (outOriginal) *outOriginal = existing;
            iatThunk->u1.Function = reinterpret_cast<ULONG_PTR>(replacement);
            DWORD unusedProtect = 0;
            VirtualProtect(&iatThunk->u1.Function, sizeof(iatThunk->u1.Function),
                           oldProtect, &unusedProtect);
            return true;
        }
    }
    return false;
}

namespace edpe::dxgi_chain_guard {

namespace detail {

using LoadLibraryAFn = HMODULE(WINAPI*)(LPCSTR);
using LoadLibraryWFn = HMODULE(WINAPI*)(LPCWSTR);
using LoadLibraryExAFn = HMODULE(WINAPI*)(LPCSTR, HANDLE, DWORD);
using LoadLibraryExWFn = HMODULE(WINAPI*)(LPCWSTR, HANDLE, DWORD);

struct ChainGuardState {
    std::atomic<HMODULE> systemDxgi{nullptr};
    std::atomic<LoadLibraryAFn> origLoadLibraryA{nullptr};
    std::atomic<LoadLibraryWFn> origLoadLibraryW{nullptr};
    std::atomic<LoadLibraryExAFn> origLoadLibraryExA{nullptr};
    std::atomic<LoadLibraryExWFn> origLoadLibraryExW{nullptr};
    std::wstring selfDir;
};

inline ChainGuardState& guardState() {
    static ChainGuardState s_state;
    return s_state;
}

inline std::wstring widenAnsiPath(LPCSTR path) {
    if (!path || !path[0]) return {};
    const int needed = MultiByteToWideChar(CP_ACP, 0, path, -1, nullptr, 0);
    if (needed <= 1) return {};
    std::wstring out(static_cast<size_t>(needed - 1), L'\0');
    MultiByteToWideChar(CP_ACP, 0, path, -1, out.data(), needed);
    return out;
}

inline HMODULE acquireSystemDxgiRef() {
    HMODULE cached = guardState().systemDxgi.load(std::memory_order_acquire);
    if (cached) {
        HMODULE refMod = nullptr;
        if (GetModuleHandleExW(
                GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS,
                reinterpret_cast<LPCWSTR>(cached),
                &refMod) &&
            refMod) {
            return refMod;
        }
    }
    return LoadSystemDll(L"dxgi.dll");
}

inline HMODULE WINAPI hookedChainLoadLibraryA(LPCSTR lpLibFileName) {
    if (lpLibFileName) {
        const std::wstring wide = widenAnsiPath(lpLibFileName);
        if (isSelfDxgiLoadRequest(wide, guardState().selfDir)) {
            return acquireSystemDxgiRef();
        }
    }
    const auto orig = guardState().origLoadLibraryA.load(std::memory_order_acquire);
    return orig ? orig(lpLibFileName) : ::LoadLibraryA(lpLibFileName);
}

inline HMODULE WINAPI hookedChainLoadLibraryW(LPCWSTR lpLibFileName) {
    if (lpLibFileName && isSelfDxgiLoadRequest(lpLibFileName, guardState().selfDir)) {
        return acquireSystemDxgiRef();
    }
    const auto orig = guardState().origLoadLibraryW.load(std::memory_order_acquire);
    return orig ? orig(lpLibFileName) : ::LoadLibraryW(lpLibFileName);
}

inline HMODULE WINAPI hookedChainLoadLibraryExA(LPCSTR lpLibFileName, HANDLE hFile, DWORD dwFlags) {
    if (lpLibFileName) {
        const std::wstring wide = widenAnsiPath(lpLibFileName);
        if (isSelfDxgiLoadRequest(wide, guardState().selfDir)) {
            return acquireSystemDxgiRef();
        }
    }
    const auto orig = guardState().origLoadLibraryExA.load(std::memory_order_acquire);
    return orig ? orig(lpLibFileName, hFile, dwFlags) : ::LoadLibraryExA(lpLibFileName, hFile, dwFlags);
}

inline HMODULE WINAPI hookedChainLoadLibraryExW(LPCWSTR lpLibFileName, HANDLE hFile, DWORD dwFlags) {
    if (lpLibFileName && isSelfDxgiLoadRequest(lpLibFileName, guardState().selfDir)) {
        return acquireSystemDxgiRef();
    }
    const auto orig = guardState().origLoadLibraryExW.load(std::memory_order_acquire);
    return orig ? orig(lpLibFileName, hFile, dwFlags) : ::LoadLibraryExW(lpLibFileName, hFile, dwFlags);
}

} // namespace detail

// Installs local IAT LoadLibrary* guards on a chained dxgi.dll module so recursive
// LoadLibrary("dxgi.dll") calls resolve directly to the preloaded system dxgi.dll.
// Fail-open: returns the number of patched IAT slots (0 if none matched).
inline int installChainLoadLibraryGuard(HMODULE chainMod, HMODULE preloadedSystemDxgi) {
    if (!chainMod || !preloadedSystemDxgi) return 0;

    auto& state = detail::guardState();
    state.systemDxgi.store(preloadedSystemDxgi, std::memory_order_release);

    if (state.selfDir.empty()) {
        HMODULE selfMod = nullptr;
        if (GetModuleHandleExW(
                GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                reinterpret_cast<LPCWSTR>(&LoadSystemDll), &selfMod) &&
            selfMod) {
            wchar_t selfPath[MAX_PATH]{};
            const DWORD len = GetModuleFileNameW(selfMod, selfPath, MAX_PATH);
            if (len > 0 && len < MAX_PATH) {
                state.selfDir = std::filesystem::path(selfPath).parent_path().wstring();
            }
        }
    }

    int patched = 0;
    void* orig = nullptr;

    if (patchModuleIatImport(chainMod, "kernel32.dll", "LoadLibraryA",
                             reinterpret_cast<void*>(&detail::hookedChainLoadLibraryA), &orig)) {
        if (orig) {
            state.origLoadLibraryA.store(
                reinterpret_cast<detail::LoadLibraryAFn>(orig), std::memory_order_release);
        }
        ++patched;
    }

    orig = nullptr;
    if (patchModuleIatImport(chainMod, "kernel32.dll", "LoadLibraryW",
                             reinterpret_cast<void*>(&detail::hookedChainLoadLibraryW), &orig)) {
        if (orig) {
            state.origLoadLibraryW.store(
                reinterpret_cast<detail::LoadLibraryWFn>(orig), std::memory_order_release);
        }
        ++patched;
    }

    orig = nullptr;
    if (patchModuleIatImport(chainMod, "kernel32.dll", "LoadLibraryExA",
                             reinterpret_cast<void*>(&detail::hookedChainLoadLibraryExA), &orig)) {
        if (orig) {
            state.origLoadLibraryExA.store(
                reinterpret_cast<detail::LoadLibraryExAFn>(orig), std::memory_order_release);
        }
        ++patched;
    }

    orig = nullptr;
    if (patchModuleIatImport(chainMod, "kernel32.dll", "LoadLibraryExW",
                             reinterpret_cast<void*>(&detail::hookedChainLoadLibraryExW), &orig)) {
        if (orig) {
            state.origLoadLibraryExW.store(
                reinterpret_cast<detail::LoadLibraryExWFn>(orig), std::memory_order_release);
        }
        ++patched;
    }

    return patched;
}

} // namespace edpe::dxgi_chain_guard

#endif // _WIN32
