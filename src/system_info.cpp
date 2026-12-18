#include "system_info.h"
#include "config.h"
#include "gpu_vendor.h"
#include "log.h"

#include <d3d11.h>
#include <dxgi.h>
#include <intrin.h>

#include <atomic>
#include <cctype>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <cwchar>

namespace edpe {

namespace {

SystemInfoSnapshot s_info{};
std::atomic<bool> s_phase1Done{false};
std::atomic<bool> s_gpuLogged{false};

void copyStr(char* dst, size_t cap, const char* src) {
    if (!dst || cap == 0) return;
    if (!src) {
        dst[0] = '\0';
        return;
    }
    strncpy_s(dst, cap, src, _TRUNCATE);
}

void wideToUtf8(const wchar_t* src, char* dst, size_t cap) {
    if (!dst || cap == 0) return;
    if (!src || src[0] == L'\0') {
        dst[0] = '\0';
        return;
    }
    const int n = WideCharToMultiByte(CP_UTF8, 0, src, -1, dst, static_cast<int>(cap), nullptr, nullptr);
    if (n <= 0) {
        dst[0] = '\0';
    }
}

void appendFmt(char* buf, size_t cap, size_t& pos, const char* fmt, ...) {
    if (!buf || pos + 1 >= cap) return;
    va_list args;
    va_start(args, fmt);
    const int written = vsnprintf_s(buf + pos, cap - pos, _TRUNCATE, fmt, args);
    va_end(args);
    if (written > 0) {
        pos += static_cast<size_t>(written);
        if (pos >= cap) pos = cap - 1;
    } else if (written < 0) {
        pos = strlen(buf);
    }
}

bool containsCaseInsensitiveAscii(const std::string& haystack, const char* needle) {
    if (!needle || !needle[0]) return false;
    const size_t nLen = strlen(needle);
    if (nLen > haystack.size()) return false;
    for (size_t i = 0; i + nLen <= haystack.size(); ++i) {
        size_t j = 0;
        while (j < nLen &&
               std::tolower(static_cast<unsigned char>(haystack[i + j])) ==
                   std::tolower(static_cast<unsigned char>(needle[j]))) {
            ++j;
        }
        if (j == nLen) return true;
    }
    return false;
}

void queryCpuBrand(char* out, size_t cap) {
    int regs[4] = {};
    __cpuid(regs, static_cast<int>(0x80000000u));
    const unsigned maxExt = static_cast<unsigned>(regs[0]);
    if (maxExt < 0x80000004u) {
        copyStr(out, cap, "Unknown CPU");
        return;
    }

    char raw[49] = {};
    for (unsigned i = 0; i < 3; ++i) {
        __cpuid(regs, static_cast<int>(0x80000002u + i));
        memcpy(raw + i * 16, regs, 16);
    }
    raw[48] = '\0';

    const char* start = raw;
    while (*start == ' ' || *start == '\t') ++start;
    size_t len = strlen(start);
    while (len > 0 && (start[len - 1] == ' ' || start[len - 1] == '\t')) --len;

    if (len == 0) {
        copyStr(out, cap, "Unknown CPU");
        return;
    }
    const size_t copyLen = (len < cap - 1) ? len : (cap - 1);
    memcpy(out, start, copyLen);
    out[copyLen] = '\0';
}

bool getEnvUtf8(const wchar_t* name, char* out, size_t cap) {
    if (!out || cap == 0) return false;
    out[0] = '\0';
    wchar_t wbuf[1024] = {};
    const DWORD len = GetEnvironmentVariableW(name, wbuf, static_cast<DWORD>(sizeof(wbuf) / sizeof(wbuf[0])));
    if (len == 0 || len >= sizeof(wbuf) / sizeof(wbuf[0])) return false;
    wideToUtf8(wbuf, out, cap);
    return out[0] != '\0';
}

bool envContainsTokenAscii(const wchar_t* name, const char* token) {
    char buf[256] = {};
    if (!getEnvUtf8(name, buf, sizeof(buf))) return false;
    return containsCaseInsensitiveAscii(buf, token);
}

void detectRenderDocStatus(bool isWine, char* out, size_t cap) {
    if (GetModuleHandleW(L"renderdoc.dll") != nullptr) {
        copyStr(out, cap, "Yes (In-App)");
        return;
    }
    if (isWine) {
        char val[64] = {};
        const bool vulkanCapture =
            (getEnvUtf8(L"ENABLE_VULKAN_RENDERDOC_CAPTURE", val, sizeof(val)) && strcmp(val, "0") != 0) ||
            envContainsTokenAscii(L"DXVK_DEBUG", "markers");
        if (vulkanCapture) {
            copyStr(out, cap, "Yes (Vulkan/DXVK)");
            return;
        }
    }
    copyStr(out, cap, "No");
}

void collectProtonEnv(char* out, size_t cap) {
    static constexpr const wchar_t* kWhitelist[] = {
        L"SteamAppId",
        L"PROTON_ENABLE_NVAPI",
        L"DXVK_ENABLE_NVAPI",
        L"WINEDLLOVERRIDES",
        L"DXVK_DEBUG",
        L"ENABLE_VULKAN_RENDERDOC_CAPTURE",
    };

    size_t pos = 0;
    out[0] = '\0';
    for (const wchar_t* var : kWhitelist) {
        char val[160] = {};
        if (!getEnvUtf8(var, val, sizeof(val))) continue;
        char nameUtf8[64] = {};
        wideToUtf8(var, nameUtf8, sizeof(nameUtf8));
        if (pos > 0) {
            appendFmt(out, cap, pos, " | ");
        }
        appendFmt(out, cap, pos, "%s=%s", nameUtf8, val);
    }
}

void buildVersionSummary(const char* moduleName, char* out, size_t cap) {
    const char* ver = (kVersion && kVersion[0]) ? kVersion : "dev";
    const char* git = (kGitHash && kGitHash[0]) ? kGitHash : "";
    const char* cfg = (kBuildConfig && kBuildConfig[0]) ? kBuildConfig : "Release";
    const char* sdks = (kEnabledSdks && kEnabledSdks[0]) ? kEnabledSdks : "None";

    const bool hasGit = (git[0] != '\0' && strcmp(git, "unknown") != 0);
    const bool verAlreadyHasGit = hasGit && (strstr(ver, git) != nullptr);

    size_t pos = 0;
    out[0] = '\0';
    if (hasGit && !verAlreadyHasGit) {
        appendFmt(out, cap, pos, "%s (%s, %s)", ver, git, cfg);
    } else {
        appendFmt(out, cap, pos, "%s (%s)", ver, cfg);
    }
    appendFmt(out, cap, pos, " [%s]", sdks);
    if (moduleName && moduleName[0] != '\0') {
        appendFmt(out, cap, pos, " via %s", moduleName);
    }
}

size_t sessionHeaderProviderThunk(char* buf, size_t cap) {
    return formatLogSessionHeader(buf, cap);
}

} // namespace

std::string extractProtonNameFromCompatPaths(const char* compatPaths) {
    if (!compatPaths || !compatPaths[0]) return {};

    std::string input(compatPaths);
    size_t start = 0;
    while (start <= input.size()) {
        size_t end = input.find_first_of(":;", start);
        if (end == std::string::npos) end = input.size();

        std::string entry = input.substr(start, end - start);
        while (!entry.empty() && (entry.back() == '/' || entry.back() == '\\')) {
            entry.pop_back();
        }
        if (!entry.empty()) {
            const size_t slash = entry.find_last_of("/\\");
            std::string base = (slash == std::string::npos) ? entry : entry.substr(slash + 1);
            if (containsCaseInsensitiveAscii(base, "proton")) {
                return base;
            }
        }
        if (end == input.size()) break;
        start = end + 1;
    }
    return {};
}

std::string formatNvidiaUserDriverVersion(uint16_t /*hiHi*/, uint16_t /*hiLo*/, uint16_t loHi, uint16_t loLo) {
    if (loHi < 10 || loLo > 9999) return {};
    const unsigned major = static_cast<unsigned>(loHi % 10) * 100u + static_cast<unsigned>(loLo / 100u);
    const unsigned minor = static_cast<unsigned>(loLo % 100u);
    char buf[32] = {};
    snprintf(buf, sizeof(buf), "%u.%02u", major, minor);
    return buf;
}

const char* formatFeatureLevel(uint32_t featureLevel) {
    switch (featureLevel) {
        case 0xc200u: /* D3D_FEATURE_LEVEL_12_2 */ return "12_2";
        case D3D_FEATURE_LEVEL_12_1: return "12_1";
        case D3D_FEATURE_LEVEL_12_0: return "12_0";
        case D3D_FEATURE_LEVEL_11_1: return "11_1";
        case D3D_FEATURE_LEVEL_11_0: return "11_0";
        case D3D_FEATURE_LEVEL_10_1: return "10_1";
        case D3D_FEATURE_LEVEL_10_0: return "10_0";
        case D3D_FEATURE_LEVEL_9_3:  return "9_3";
        case D3D_FEATURE_LEVEL_9_2:  return "9_2";
        case D3D_FEATURE_LEVEL_9_1:  return "9_1";
        default:                     return "Unknown";
    }
}

void formatOsVersionString(uint32_t major, uint32_t minor, uint32_t build, char* out, size_t cap) {
    if (!out || cap == 0) return;
    if (major == 10 && minor == 0) {
        const char* marketing = (build >= 22000) ? "Windows 11" : "Windows 10";
        snprintf(out, cap, "%s %u.%u (Build %u)", marketing, major, minor, build);
    } else {
        snprintf(out, cap, "Windows %u.%u (Build %u)", major, minor, build);
    }
}

void initSystemInfo(HMODULE selfModule) {
    bool expected = false;
    if (!s_phase1Done.compare_exchange_strong(expected, true)) {
        return;
    }

    s_info.pid = GetCurrentProcessId();

    wchar_t exePath[MAX_PATH] = {};
    const DWORD exeLen = GetModuleFileNameW(nullptr, exePath, MAX_PATH);
    if (exeLen > 0 && exeLen < MAX_PATH) {
        const wchar_t* slash = wcsrchr(exePath, L'\\');
        wideToUtf8(slash ? (slash + 1) : exePath, s_info.processName, sizeof(s_info.processName));
    }
    if (s_info.processName[0] == '\0') {
        copyStr(s_info.processName, sizeof(s_info.processName), "unknown");
    }

    HMODULE mod = selfModule;
    if (!mod) {
        GetModuleHandleExW(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCWSTR>(&initSystemInfo),
            &mod);
    }
    if (mod) {
        wchar_t modPath[MAX_PATH] = {};
        const DWORD modLen = GetModuleFileNameW(mod, modPath, MAX_PATH);
        if (modLen > 0 && modLen < MAX_PATH) {
            const wchar_t* slash = wcsrchr(modPath, L'\\');
            wideToUtf8(slash ? (slash + 1) : modPath, s_info.moduleName, sizeof(s_info.moduleName));
        }
    }

    buildVersionSummary(s_info.moduleName, s_info.buildSummary, sizeof(s_info.buildSummary));

    HMODULE hNtdll = GetModuleHandleW(L"ntdll.dll");
    if (hNtdll) {
        using PFN_RtlGetVersion = LONG(NTAPI*)(PRTL_OSVERSIONINFOW);
        auto pfnRtlGetVersion = reinterpret_cast<PFN_RtlGetVersion>(GetProcAddress(hNtdll, "RtlGetVersion"));
        if (pfnRtlGetVersion) {
            RTL_OSVERSIONINFOW vi{};
            vi.dwOSVersionInfoSize = sizeof(vi);
            if (pfnRtlGetVersion(&vi) == 0) {
                formatOsVersionString(vi.dwMajorVersion, vi.dwMinorVersion, vi.dwBuildNumber,
                                      s_info.osVersion, sizeof(s_info.osVersion));
            }
        }
    }
    if (s_info.osVersion[0] == '\0') {
        copyStr(s_info.osVersion, sizeof(s_info.osVersion), "Windows (Unknown)");
    }

    if (hNtdll) {
        using PFN_wine_get_version = const char*(CDECL*)(void);
        using PFN_wine_get_host_version = void(CDECL*)(const char**, const char**);
        auto pfnWineVer = reinterpret_cast<PFN_wine_get_version>(GetProcAddress(hNtdll, "wine_get_version"));
        if (pfnWineVer) {
            s_info.isWine = true;
            const char* wineVer = pfnWineVer();
            if (!wineVer || !wineVer[0]) wineVer = "unknown";

            const char* hostSys = nullptr;
            const char* hostRel = nullptr;
            auto pfnHostVer = reinterpret_cast<PFN_wine_get_host_version>(GetProcAddress(hNtdll, "wine_get_host_version"));
            if (pfnHostVer) {
                pfnHostVer(&hostSys, &hostRel);
            }

            char compatPaths[1024] = {};
            std::string protonName;
            if (getEnvUtf8(L"STEAM_COMPAT_TOOL_PATHS", compatPaths, sizeof(compatPaths))) {
                protonName = extractProtonNameFromCompatPaths(compatPaths);
            }
            char compatClient[256] = {};
            const bool hasSteamCompat = !protonName.empty() ||
                                        getEnvUtf8(L"STEAM_COMPAT_CLIENT_INSTALL_PATH", compatClient, sizeof(compatClient)) ||
                                        getEnvUtf8(L"PROTON_VERSION", compatClient, sizeof(compatClient));
            if (hasSteamCompat) {
                s_info.isProton = true;
            }

            size_t rpos = 0;
            if (s_info.isProton) {
                if (!protonName.empty()) {
                    appendFmt(s_info.runtime, sizeof(s_info.runtime), rpos, "Proton (%s) | Wine %s",
                              protonName.c_str(), wineVer);
                } else {
                    appendFmt(s_info.runtime, sizeof(s_info.runtime), rpos, "Proton | Wine %s", wineVer);
                }
            } else {
                appendFmt(s_info.runtime, sizeof(s_info.runtime), rpos, "Wine %s", wineVer);
            }
            if (hostSys && hostSys[0]) {
                if (hostRel && hostRel[0]) {
                    appendFmt(s_info.runtime, sizeof(s_info.runtime), rpos, " | Host: %s %s", hostSys, hostRel);
                } else {
                    appendFmt(s_info.runtime, sizeof(s_info.runtime), rpos, " | Host: %s", hostSys);
                }
            }

            collectProtonEnv(s_info.protonEnv, sizeof(s_info.protonEnv));
        }
    }
    if (!s_info.isWine) {
        copyStr(s_info.runtime, sizeof(s_info.runtime), "Native Windows");
    }

    queryCpuBrand(s_info.cpuName, sizeof(s_info.cpuName));
    SYSTEM_INFO sysInfo{};
    GetSystemInfo(&sysInfo);
    s_info.cpuThreads = sysInfo.dwNumberOfProcessors;

    MEMORYSTATUSEX mem{};
    mem.dwLength = sizeof(mem);
    if (GlobalMemoryStatusEx(&mem)) {
        s_info.ramTotalMB = mem.ullTotalPhys / (1024ULL * 1024ULL);
        s_info.ramAvailMB = mem.ullAvailPhys / (1024ULL * 1024ULL);
    }

    copyStr(s_info.gpuName, sizeof(s_info.gpuName), "Pending (pre-D3D11)");
    copyStr(s_info.gpuVendor, sizeof(s_info.gpuVendor), "Unknown");
    copyStr(s_info.driverVersion, sizeof(s_info.driverVersion), "Pending (pre-D3D11)");
    copyStr(s_info.featureLevel, sizeof(s_info.featureLevel), "Pending");
    detectRenderDocStatus(s_info.isWine, s_info.renderDocStatus, sizeof(s_info.renderDocStatus));

    s_info.initialized = true;
    EdpeLogSetSessionHeaderProvider(&sessionHeaderProviderThunk);
}

void updateSystemGpuInfo(IDXGISwapChain* swapChain) {
    if (!swapChain) return;
    ID3D11Device* device = nullptr;
    if (SUCCEEDED(swapChain->GetDevice(IID_PPV_ARGS(&device))) && device) {
        updateSystemGpuInfoFromDevice(device);
        device->Release();
    }
}

void updateSystemGpuInfoFromDevice(ID3D11Device* device) {
    if (!device) return;
    if (!s_info.initialized) {
        initSystemInfo(nullptr);
    }

    copyStr(s_info.featureLevel, sizeof(s_info.featureLevel),
            formatFeatureLevel(static_cast<uint32_t>(device->GetFeatureLevel())));
    detectRenderDocStatus(s_info.isWine, s_info.renderDocStatus, sizeof(s_info.renderDocStatus));

    IDXGIDevice* dxgiDevice = nullptr;
    if (SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&dxgiDevice))) && dxgiDevice) {
        IDXGIAdapter* adapter = nullptr;
        if (SUCCEEDED(dxgiDevice->GetAdapter(&adapter)) && adapter) {
            DXGI_ADAPTER_DESC desc{};
            GpuVendor vendor = GpuVendor::Unknown;
            if (SUCCEEDED(adapter->GetDesc(&desc))) {
                wideToUtf8(desc.Description, s_info.gpuName, sizeof(s_info.gpuName));
                s_info.pciVendorId = desc.VendorId;
                s_info.pciDeviceId = desc.DeviceId;
                s_info.vramMB = static_cast<uint64_t>(desc.DedicatedVideoMemory) / (1024ULL * 1024ULL);

                vendor = classifyGpuVendor(desc.VendorId, desc.DeviceId, desc.Description, s_info.isWine);
                wideToUtf8(gpuVendorNameW(vendor), s_info.gpuVendor, sizeof(s_info.gpuVendor));

                GpuVendor rawPciVendor = GpuVendor::Other;
                if (desc.VendorId == 0x10DEu) rawPciVendor = GpuVendor::Nvidia;
                else if (desc.VendorId == 0x1002u || desc.VendorId == 0x1022u) rawPciVendor = GpuVendor::Amd;
                else if (desc.VendorId == 0x8086u) rawPciVendor = GpuVendor::Intel;
                s_info.vendorSpoofed = (vendor != GpuVendor::Unknown && vendor != GpuVendor::Other &&
                                        rawPciVendor != GpuVendor::Other && vendor != rawPciVendor);
                s_info.dxvkAmdVendorSpoofed = isDxvkAmdVendorSpoofed(
                    desc.VendorId, desc.DeviceId, desc.Description, s_info.isWine);
            }

            LARGE_INTEGER drvVer{};
            if (SUCCEEDED(adapter->CheckInterfaceSupport(__uuidof(IDXGIDevice), &drvVer))) {
                const uint16_t hiHi = HIWORD(drvVer.HighPart);
                const uint16_t hiLo = LOWORD(drvVer.HighPart);
                const uint16_t loHi = HIWORD(drvVer.LowPart);
                const uint16_t loLo = LOWORD(drvVer.LowPart);

                std::string nvUser;
                if (vendor == GpuVendor::Nvidia && !s_info.isWine) {
                    nvUser = formatNvidiaUserDriverVersion(hiHi, hiLo, loHi, loLo);
                }
                if (!nvUser.empty()) {
                    snprintf(s_info.driverVersion, sizeof(s_info.driverVersion),
                             "%u.%u.%u.%u (NVIDIA %s)", hiHi, hiLo, loHi, loLo, nvUser.c_str());
                } else {
                    snprintf(s_info.driverVersion, sizeof(s_info.driverVersion),
                             "%u.%u.%u.%u", hiHi, hiLo, loHi, loLo);
                }
            } else {
                copyStr(s_info.driverVersion, sizeof(s_info.driverVersion), "Unknown");
            }
            adapter->Release();
        }
        dxgiDevice->Release();
    }

    s_info.gpuInitialized = true;

    bool expected = false;
    if (s_gpuLogged.compare_exchange_strong(expected, true)) {
        char block[1024] = {};
        if (formatLogGpuBlock(block, sizeof(block)) > 0) {
            EdpeLogWriteRaw(block);
        }
    }
}

const SystemInfoSnapshot& getSystemInfo() {
    return s_info;
}

size_t formatLogSessionHeader(char* buf, size_t cap) {
    if (!buf || cap == 0) return 0;
    SYSTEMTIME st{};
    GetLocalTime(&st);

    size_t pos = 0;
    buf[0] = '\0';
    appendFmt(buf, cap, pos, "================================================================================\r\n");
    appendFmt(buf, cap, pos, "EDPE Session Start - %04u-%02u-%02u %02u:%02u:%02u\r\n",
              st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
    appendFmt(buf, cap, pos, "  Build:   %s\r\n", s_info.buildSummary);
    appendFmt(buf, cap, pos, "  Process: %s (PID: %lu)\r\n", s_info.processName, s_info.pid);
    appendFmt(buf, cap, pos, "  OS:      %s\r\n", s_info.osVersion);
    appendFmt(buf, cap, pos, "  Runtime: %s\r\n", s_info.runtime);
    if (s_info.isWine && s_info.protonEnv[0] != '\0') {
        appendFmt(buf, cap, pos, "  Env:     %s\r\n", s_info.protonEnv);
    }
    appendFmt(buf, cap, pos, "  CPU:     %s (%u threads)\r\n", s_info.cpuName, s_info.cpuThreads);
    appendFmt(buf, cap, pos, "  RAM:     %llu MB total (%llu MB avail)\r\n",
              static_cast<unsigned long long>(s_info.ramTotalMB),
              static_cast<unsigned long long>(s_info.ramAvailMB));
    appendFmt(buf, cap, pos, "================================================================================\r\n");
    return pos;
}

size_t formatLogGpuBlock(char* buf, size_t cap) {
    if (!buf || cap == 0) return 0;
    size_t pos = 0;
    buf[0] = '\0';
    appendFmt(buf, cap, pos, "--- GPU & Driver ---\r\n");
    if (s_info.vendorSpoofed) {
        appendFmt(buf, cap, pos, "  GPU:     %s (Vendor: %s [spoofed PCI: %04X:%04X], VRAM: %llu MB)\r\n",
                  s_info.gpuName, s_info.gpuVendor, s_info.pciVendorId, s_info.pciDeviceId,
                  static_cast<unsigned long long>(s_info.vramMB));
    } else {
        appendFmt(buf, cap, pos, "  GPU:     %s (Vendor: %s, PCI: %04X:%04X, VRAM: %llu MB)\r\n",
                  s_info.gpuName, s_info.gpuVendor, s_info.pciVendorId, s_info.pciDeviceId,
                  static_cast<unsigned long long>(s_info.vramMB));
    }
    appendFmt(buf, cap, pos, "  Driver:  %s\r\n", s_info.driverVersion);
    appendFmt(buf, cap, pos, "  D3D11:   FeatureLevel %s | RenderDoc: %s\r\n",
              s_info.featureLevel, s_info.renderDocStatus);
    appendFmt(buf, cap, pos, "--------------------\r\n");
    return pos;
}

size_t formatCrashSystemSection(char* buf, size_t cap) {
    if (!buf || cap == 0) return 0;
    size_t pos = 0;
    buf[0] = '\0';
    appendFmt(buf, cap, pos, "--- System & Hardware ---\r\n");
    appendFmt(buf, cap, pos, "OS Version:     %s\r\n", s_info.osVersion);
    appendFmt(buf, cap, pos, "Runtime:        %s\r\n", s_info.runtime);
    if (s_info.isWine && s_info.protonEnv[0] != '\0') {
        appendFmt(buf, cap, pos, "Proton Env:     %s\r\n", s_info.protonEnv);
    }
    appendFmt(buf, cap, pos, "CPU:            %s (%u threads)\r\n", s_info.cpuName, s_info.cpuThreads);
    appendFmt(buf, cap, pos, "RAM:            %llu MB total (%llu MB avail)\r\n",
              static_cast<unsigned long long>(s_info.ramTotalMB),
              static_cast<unsigned long long>(s_info.ramAvailMB));
    if (s_info.gpuInitialized) {
        if (s_info.vendorSpoofed) {
            appendFmt(buf, cap, pos, "GPU:            %s (Vendor: %s [spoofed PCI: %04X:%04X], VRAM: %llu MB)\r\n",
                      s_info.gpuName, s_info.gpuVendor, s_info.pciVendorId, s_info.pciDeviceId,
                      static_cast<unsigned long long>(s_info.vramMB));
        } else {
            appendFmt(buf, cap, pos, "GPU:            %s (Vendor: %s, PCI: %04X:%04X, VRAM: %llu MB)\r\n",
                      s_info.gpuName, s_info.gpuVendor, s_info.pciVendorId, s_info.pciDeviceId,
                      static_cast<unsigned long long>(s_info.vramMB));
        }
    } else {
        appendFmt(buf, cap, pos, "GPU:            %s\r\n", s_info.gpuName);
    }
    appendFmt(buf, cap, pos, "Driver Version: %s\r\n", s_info.driverVersion);
    appendFmt(buf, cap, pos, "D3D11:          FeatureLevel %s | RenderDoc: %s\r\n\r\n",
              s_info.featureLevel, s_info.renderDocStatus);
    return pos;
}

} // namespace edpe
