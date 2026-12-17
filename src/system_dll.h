#pragma once

#include <cstring>
#include <cwchar>
#include <filesystem>
#include <string>
#include "mod_compat_logic.h"
#include <windows.h>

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
