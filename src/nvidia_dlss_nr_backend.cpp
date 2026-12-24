#include "nvidia_dlss_nr_backend.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <d3d11_4.h>
#include <d3d12.h>
#include <filesystem>
#include <vector>
#include <wrl/client.h>

#include "d3d12_bridge.h"
#include "gbuffer_unpack_pass.h"
#include "log.h"
#endif

namespace edpe {

namespace {

void copyTruncated(char* dst, size_t dstSize, const char* src) {
    if (!dst || dstSize == 0) return;
    if (!src) {
        dst[0] = '\0';
        return;
    }
    const size_t n = std::strlen(src);
    const size_t toCopy = (n < dstSize - 1) ? n : (dstSize - 1);
    std::memcpy(dst, src, toCopy);
    dst[toCopy] = '\0';
}

#ifdef _WIN32

// Direct NGX D3D12 adapter over driver core (_nvngx.dll) for user-staged nvngx_dlssnr.dll.
// Implements the [VERIFIED-IN-SRC] contract from docs/phase-18-dlss5-nr-abi-spec.md:
// - Feature ID 18, SDK version 0x0000015 (21)
// - Driver capability parameter block vtable setters (VT_SET_ULL=0, VT_SET_UINT=3, dynamic float probe)
// - Feature-only release (never calls NVSDK_NGX_D3D12_Shutdown1 or FreeLibrary mid-session)

constexpr int kNgxVtSetUll = 0;
constexpr int kNgxVtSetUint = 3;
constexpr int kNgxResultSuccess = 1;
constexpr uint64_t kEdpeNgxNrAppId = 0x24480451ull; // Generic non-title-spoofing NGX app ID

using PFN_NgxSetUll = void(__thiscall*)(void*, const char*, unsigned long long);
using PFN_NgxSetFloat = void(__thiscall*)(void*, const char*, float);
using PFN_NgxSetUint = void(__thiscall*)(void*, const char*, unsigned int);
using PFN_NgxGetFloat = int(__thiscall*)(void*, const char*, float*);
using PFN_NgxGetUint = int(__thiscall*)(void*, const char*, unsigned int*);

struct NgxPathListInfo {
    const wchar_t* const* path = nullptr;
    unsigned int length = 0;
};

struct NgxLoggingInfo {
    void* loggingCallback = nullptr;
    int minimumLoggingLevel = 0;
    bool disableOtherLoggingSinks = false;
};

struct NgxFeatureCommonInfo {
    NgxPathListInfo pathListInfo{};
    NgxLoggingInfo loggingInfo{};
};

using PFN_NgxD3D12InitExt = int(__cdecl*)(unsigned long long appId,
                                          const wchar_t* appDataPath,
                                          ID3D12Device* device,
                                          int sdkVersion,
                                          const NgxFeatureCommonInfo* featureInfo);
using PFN_NgxD3D12GetCapabilityParams = int(__cdecl*)(void** outParams);
using PFN_NgxD3D12CreateFeature = int(__cdecl*)(ID3D12GraphicsCommandList* cmdList,
                                                int featureId,
                                                void* params,
                                                void** outHandle);
using PFN_NgxD3D12EvaluateFeature = int(__cdecl*)(ID3D12GraphicsCommandList* cmdList,
                                                  const void* handle,
                                                  const void* params,
                                                  void* progressCallback);
using PFN_NgxD3D12ReleaseFeature = int(__cdecl*)(void* handle);

std::wstring utf8ToWide(const std::string& utf8) {
    if (utf8.empty()) return {};
    const int needed = MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), -1, nullptr, 0);
    if (needed <= 1) return {};
    std::wstring out(static_cast<size_t>(needed - 1), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), -1, out.data(), needed);
    return out;
}

std::string wideToUtf8(const std::wstring& wide) {
    if (wide.empty()) return {};
    const int needed = WideCharToMultiByte(CP_UTF8, 0, wide.c_str(), -1, nullptr, 0, nullptr, nullptr);
    if (needed <= 1) return {};
    std::string out(static_cast<size_t>(needed - 1), '\0');
    WideCharToMultiByte(CP_UTF8, 0, wide.c_str(), -1, out.data(), needed, nullptr, nullptr);
    return out;
}

std::filesystem::path getExecutableDirectory() {
    wchar_t exePath[MAX_PATH]{};
    const DWORD len = GetModuleFileNameW(nullptr, exePath, MAX_PATH);
    if (len > 0 && len < MAX_PATH) {
        return std::filesystem::path(exePath).parent_path();
    }
    return std::filesystem::current_path();
}

std::filesystem::path getCurrentModuleDirectory() {
    HMODULE selfMod = nullptr;
    if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                               GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCWSTR>(&getCurrentModuleDirectory),
                           &selfMod) && selfMod) {
        wchar_t modPath[MAX_PATH]{};
        const DWORD len = GetModuleFileNameW(selfMod, modPath, MAX_PATH);
        if (len > 0 && len < MAX_PATH) {
            return std::filesystem::path(modPath).parent_path();
        }
    }
    return getExecutableDirectory();
}

std::wstring resolveUserStagedNrDllPath(const std::string& requestedPath) {
    if (!requestedPath.empty()) {
        return utf8ToWide(requestedPath);
    }
    const auto exeDir = getExecutableDirectory();
    const std::filesystem::path candidates[] = {
        exeDir / L"nvngx_dlssnr.dll",
        exeDir / L"dlssnr" / L"nvngx_dlssnr.dll",
        exeDir / L"sl.dlss_nr.dll",
    };
    for (const auto& c : candidates) {
        std::error_code ec;
        if (std::filesystem::is_regular_file(c, ec)) {
            return c.wstring();
        }
    }
    return (exeDir / L"nvngx_dlssnr.dll").wstring();
}

std::string queryDllFileVersion(const std::wstring& path) {
    using PFN_GetSize = DWORD(WINAPI*)(LPCWSTR, LPDWORD);
    using PFN_GetInfo = BOOL(WINAPI*)(LPCWSTR, DWORD, DWORD, LPVOID);
    using PFN_VerQuery = BOOL(WINAPI*)(LPCVOID, LPCWSTR, LPVOID*, PUINT);

    HMODULE verMod = GetModuleHandleW(L"version.dll");
    if (!verMod) {
        verMod = LoadLibraryW(L"version.dll");
    }
    if (!verMod) return {};

    auto pGetSize = reinterpret_cast<PFN_GetSize>(GetProcAddress(verMod, "GetFileVersionInfoSizeW"));
    auto pGetInfo = reinterpret_cast<PFN_GetInfo>(GetProcAddress(verMod, "GetFileVersionInfoW"));
    auto pVerQuery = reinterpret_cast<PFN_VerQuery>(GetProcAddress(verMod, "VerQueryValueW"));
    if (!pGetSize || !pGetInfo || !pVerQuery) return {};

    DWORD dummyHandle = 0;
    const DWORD sz = pGetSize(path.c_str(), &dummyHandle);
    if (sz == 0) return {};

    std::vector<uint8_t> buf(sz);
    if (!pGetInfo(path.c_str(), 0, sz, buf.data())) return {};

    const wchar_t* subBlocks[] = {
        L"\\StringFileInfo\\040904B0\\FileVersion",
        L"\\StringFileInfo\\000004B0\\FileVersion",
        L"\\StringFileInfo\\040904E4\\FileVersion",
    };
    for (const wchar_t* sb : subBlocks) {
        void* valPtr = nullptr;
        UINT valLen = 0;
        if (pVerQuery(buf.data(), sb, &valPtr, &valLen) && valPtr && valLen > 0) {
            std::wstring ws(reinterpret_cast<const wchar_t*>(valPtr), valLen);
            while (!ws.empty() && ws.back() == L'\0') ws.pop_back();
            if (!ws.empty()) {
                return wideToUtf8(ws);
            }
        }
    }
    return {};
}

bool queryNgxCoreDirectory(std::wstring& outDir) {
    outDir.clear();
    HKEY key = nullptr;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE,
                      L"SOFTWARE\\NVIDIA Corporation\\Global\\NGXCore",
                      0, KEY_READ, &key) != ERROR_SUCCESS) {
        return false;
    }

    DWORD installed = 0;
    DWORD installedSize = sizeof(installed);
    DWORD type = 0;
    const LONG rcInst = RegQueryValueExW(key, L"Installed", nullptr, &type,
                                         reinterpret_cast<LPBYTE>(&installed), &installedSize);

    wchar_t pathBuf[512]{};
    DWORD pathBytes = sizeof(pathBuf);
    const LONG rcPath = RegQueryValueExW(key, L"FullPath", nullptr, &type,
                                         reinterpret_cast<LPBYTE>(pathBuf), &pathBytes);
    RegCloseKey(key);

    if (rcInst != ERROR_SUCCESS || installed != 1 || rcPath != ERROR_SUCCESS || pathBuf[0] == L'\0') {
        return false;
    }
    outDir = pathBuf;
    return true;
}

const char* ngxResultName(int32_t rc) noexcept {
    switch (static_cast<uint32_t>(rc)) {
    case 0x00000001u: return "Success";
    case 0xBAD00001u: return "FAIL_FeatureNotSupported";
    case 0xBAD00002u: return "FAIL_PlatformError";
    case 0xBAD00003u: return "FAIL_FeatureAlreadyExists";
    case 0xBAD00004u: return "FAIL_FeatureNotFound";
    case 0xBAD00005u: return "FAIL_InvalidParameter";
    case 0xBAD00006u: return "FAIL_ScratchBufferTooSmall";
    case 0xBAD00007u: return "FAIL_NotInitialized";
    case 0xBAD00008u: return "FAIL_UnsupportedInputFormat";
    case 0xBAD00009u: return "FAIL_RWFlagMissing";
    case 0xBAD0000Au: return "FAIL_MissingInput";
    case 0xBAD0000Bu: return "FAIL_UnableToInitializeFeature";
    case 0xBAD0000Cu: return "FAIL_OutOfDate";
    case 0xBAD0000Du: return "FAIL_OutOfGPUMemory";
    case 0xBAD0000Eu: return "FAIL_UnsupportedFormat";
    case 0xBAD0000Fu: return "FAIL_UnableToWriteToAppDataPath";
    case 0xBAD00010u: return "FAIL_UnsupportedParameter";
    case 0xBAD00011u: return "FAIL_Denied";
    default: return "Unknown";
    }
}

using PFN_FwdInitExt = int(__cdecl*)(const wchar_t*, unsigned long long, const wchar_t*, ID3D12Device*, int, const void*);
using PFN_FwdCreate = int(__cdecl*)(ID3D12GraphicsCommandList*, int, const void*, void**);
using PFN_FwdEvaluate = int(__cdecl*)(ID3D12GraphicsCommandList*, const void*, const void*, void*);
using PFN_FwdRelease = int(__cdecl*)(void*);

struct DirectNgxNrContext {
    HMODULE nvngxCoreMod = nullptr; // Pinned for process lifetime; never FreeLibrary'd mid-session
    PFN_NgxD3D12InitExt initExt = nullptr;
    PFN_NgxD3D12GetCapabilityParams getCapParams = nullptr;
    PFN_NgxD3D12CreateFeature createFeature = nullptr;
    PFN_NgxD3D12EvaluateFeature evaluateFeature = nullptr;
    PFN_NgxD3D12ReleaseFeature releaseFeature = nullptr;

    // Optional open-source forwarder (nvngx.dll_edpe_nr.dll) that invokes user-staged nvngx_dlssnr.dll
    // directly while satisfying its RtlPcToFileHeader "nvngx.dll" caller check.
    PFN_FwdInitExt fwdInitExt = nullptr;
    PFN_FwdCreate fwdCreate = nullptr;
    PFN_FwdEvaluate fwdEvaluate = nullptr;
    PFN_FwdRelease fwdRelease = nullptr;
    bool usingForwarder = false;

    ID3D12Device* device = nullptr;
    ID3D12CommandQueue* queue = nullptr;
    void* capParams = nullptr;     // Driver-owned capability block (never destroyed)
    void* featureHandle = nullptr; // Created on first evaluate with a live D3D12 command list
    int floatSlot = -1;
    uint32_t width = 0;
    uint32_t height = 0;
    bool ngxInited = false;
    std::wstring dllPath;
    std::wstring dllDir;
    DlssNrRuntimeConfig activeConfig{};

    void setUInt(const char* name, uint32_t v) const {
        if (!capParams) return;
        void** vt = *reinterpret_cast<void***>(capParams);
        reinterpret_cast<PFN_NgxSetUint>(vt[kNgxVtSetUint])(capParams, name, v);
    }

    void setResource(const char* name, ID3D12Resource* res) const {
        if (!capParams) return;
        void** vt = *reinterpret_cast<void***>(capParams);
        reinterpret_cast<PFN_NgxSetUll>(vt[kNgxVtSetUll])(
            capParams, name, reinterpret_cast<unsigned long long>(res));
    }

    int getFloatSlotIndex = 14; // MSVC reverses overloaded virtuals: Get(float*) is slot 14

    bool getFloat(const char* name, float* outVal) const {
        if (!capParams || !outVal) return false;
        void** vt = *reinterpret_cast<void***>(capParams);
        return reinterpret_cast<PFN_NgxGetFloat>(vt[getFloatSlotIndex])(capParams, name, outVal) == kNgxResultSuccess;
    }

    bool getUInt(const char* name, uint32_t* outVal) const {
        if (!capParams || !outVal) return false;
        void** vt = *reinterpret_cast<void***>(capParams);
        // Try slot 11 (mirror of VT_SET_UINT=3) then slot 12 (unsigned int)
        unsigned int v = 0;
        if (reinterpret_cast<PFN_NgxGetUint>(vt[kNgxVtSetUint + 8])(capParams, name, &v) == kNgxResultSuccess) {
            *outVal = v;
            return true;
        }
        return false;
    }

    void discoverFloatSlot() {
        if (floatSlot >= 0 || !capParams) return;
        void** vt = *reinterpret_cast<void***>(capParams);
        constexpr float kProbe = 0.3125f;
        // MSVC lays out overloaded virtuals in reverse order within each overload group:
        // Set(float) is slot 6 and Get(float*) is slot 14; non-MSVC / header order is 1 and 9.
        // Probe candidate setter slots while reading back ONLY through the real float getter
        // (never calling Get(void**) or Get(double*) onto a 4-byte float).
        const int getCandidates[2] = { 14, 9 };
        const int setOrder[8] = { 6, 1, 2, 5, 4, 3, 7, 0 };
        for (int getSlot : getCandidates) {
            for (int setSlot : setOrder) {
                alignas(16) float readBackBuf[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
                reinterpret_cast<PFN_NgxSetFloat>(vt[setSlot])(capParams, "DLSSNR.Probe", kProbe);
                if (reinterpret_cast<PFN_NgxGetFloat>(vt[getSlot])(capParams, "DLSSNR.Probe", &readBackBuf[0]) ==
                        kNgxResultSuccess &&
                    readBackBuf[0] == kProbe) {
                    floatSlot = setSlot;
                    getFloatSlotIndex = getSlot;
                    wchar_t msg[160]{};
                    swprintf_s(msg, L"EDPE DLSS-NR: discovered NGX float vtable slots set=%d get=%d",
                               setSlot, getSlot);
                    EdpeLog(msg);
                    return;
                }
            }
        }
        floatSlot = 6;
        getFloatSlotIndex = 14;
        EdpeLog(L"EDPE DLSS-NR: float slot probe fell back to MSVC default set=6 get=14");
    }

    void setFloat(const char* name, float v) const {
        if (!capParams) return;
        void** vt = *reinterpret_cast<void***>(capParams);
        const int slot = (floatSlot >= 0) ? floatSlot : 1;
        reinterpret_cast<PFN_NgxSetFloat>(vt[slot])(capParams, name, v);
    }

    void writeCreationParams(uint32_t w, uint32_t h) {
        discoverFloatSlot();
        setUInt("DLSSNR.Enabled", 1u);
        setUInt("DLSSNR.Width", w);
        setUInt("DLSSNR.Height", h);
        setUInt("CreationNodeMask", 1u);
        setUInt("VisibilityNodeMask", 1u);
        setUInt("DLSSNR.Hint.Render.Preset", activeConfig.preset);
        setFloat("DLSSNR.Intensity", std::clamp(activeConfig.intensity, 0.0f, 2.0f));
        setUInt("DLSSNR.Style", static_cast<uint32_t>(activeConfig.style));
        setFloat("DLSSNR.LocalStructureStrength", std::clamp(activeConfig.localStructureStrength, 0.0f, 2.0f));
        setFloat("DLSSNR.LocalToneStrength", std::clamp(activeConfig.localToneStrength, 0.0f, 2.0f));
        setFloat("DLSSNR.SkinStructureStrength", std::clamp(activeConfig.skinStructureStrength, -1.0f, 2.0f));
        const uint32_t autoMask = (activeConfig.useAutoMask || activeConfig.effectiveDetailStabilityActive()) ? 1u : 0u;
        setUInt("DLSSNR.UseAutoMask", autoMask);
        setUInt("DLSSNR.UICorrection", 0u); // EDPE isolates HUD via UiLayer strictly before composite
    }
};

// Static context storage for direct NGX ops adapter (single active instance).
struct DirectNgxBinding {
    std::wstring dllPath;
    std::wstring dllDir;
    DlssNrRuntimeConfig config{};
    HMODULE nvngxCoreMod = nullptr;
    HMODULE forwarderMod = nullptr;
    // Cached per-device NGX init state so NVSDK_NGX_D3D12_Init_Ext and edpe_nr_fwd_init_ext
    // are invoked at most once per ID3D12Device lifetime (prevents double-init / TDR).
    ID3D12Device* initedDevice = nullptr;
    void* capParams = nullptr;
    int floatSetSlot = -1;
    int floatGetSlot = 14;
    bool forwarderInited = false;
    std::wstring forwarderDllPath;
};

DirectNgxBinding& directNgxBinding() {
    static DirectNgxBinding s_binding;
    return s_binding;
}

HMODULE loadNrForwarderModule(const std::wstring& snippetDir) {
    auto& bind = directNgxBinding();
    if (bind.forwarderMod) return bind.forwarderMod;

    constexpr const wchar_t* kFwdName = L"nvngx.dll_edpe_nr.dll";
    std::error_code ec;
    const std::filesystem::path candidates[] = {
        getCurrentModuleDirectory() / kFwdName,
        getExecutableDirectory() / kFwdName,
        snippetDir.empty() ? std::filesystem::path() : (std::filesystem::path(snippetDir) / kFwdName),
    };
    for (const auto& cand : candidates) {
        if (cand.empty()) continue;
        if (std::filesystem::is_regular_file(cand, ec)) {
            HMODULE m = LoadLibraryExW(cand.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
            if (!m) m = LoadLibraryExW(cand.c_str(), nullptr, 0);
            if (m) {
                // Pin for process lifetime; never FreeLibrary mid-session (Issue #54).
                bind.forwarderMod = m;
                return m;
            }
        }
    }
    return nullptr;
}

uint32_t directNgxGetAbiVersion() {
    return kDlssNrAbiVersion;
}

int32_t directNgxQuerySupported(ID3D12Device* d3d12Device, bool isWineOrProton) {
    if (!d3d12Device) return -1;
    if (isWineOrProton) return -2; // Fail-open on Wine/Proton per invariant #2
    std::wstring coreDir;
    if (!queryNgxCoreDirectory(coreDir)) {
        return -3; // NGX Core missing
    }
    return 0;
}

int32_t directNgxInitFeature(ID3D12Device* d3d12Device,
                             ID3D12CommandQueue* d3d12Queue,
                             bool /*useManualHooking*/,
                             void** outContext) {
    if (!d3d12Device || !d3d12Queue || !outContext) return -1;
    *outContext = nullptr;

    std::wstring coreDir;
    if (!queryNgxCoreDirectory(coreDir)) return -3;

    auto& bind = directNgxBinding();
    if (!bind.nvngxCoreMod) {
        const std::filesystem::path coreDll = std::filesystem::path(coreDir) / L"_nvngx.dll";
        bind.nvngxCoreMod = LoadLibraryExW(coreDll.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
        if (!bind.nvngxCoreMod) {
            bind.nvngxCoreMod = LoadLibraryW(L"_nvngx.dll");
        }
    }
    if (!bind.nvngxCoreMod) return -4;

    auto* ctx = new DirectNgxNrContext();
    ctx->nvngxCoreMod = bind.nvngxCoreMod;
    ctx->initExt = reinterpret_cast<PFN_NgxD3D12InitExt>(
        GetProcAddress(ctx->nvngxCoreMod, "NVSDK_NGX_D3D12_Init_Ext"));
    ctx->getCapParams = reinterpret_cast<PFN_NgxD3D12GetCapabilityParams>(
        GetProcAddress(ctx->nvngxCoreMod, "NVSDK_NGX_D3D12_GetCapabilityParameters"));
    ctx->createFeature = reinterpret_cast<PFN_NgxD3D12CreateFeature>(
        GetProcAddress(ctx->nvngxCoreMod, "NVSDK_NGX_D3D12_CreateFeature"));
    ctx->evaluateFeature = reinterpret_cast<PFN_NgxD3D12EvaluateFeature>(
        GetProcAddress(ctx->nvngxCoreMod, "NVSDK_NGX_D3D12_EvaluateFeature"));
    ctx->releaseFeature = reinterpret_cast<PFN_NgxD3D12ReleaseFeature>(
        GetProcAddress(ctx->nvngxCoreMod, "NVSDK_NGX_D3D12_ReleaseFeature"));

    if (!ctx->initExt || !ctx->getCapParams || !ctx->createFeature ||
        !ctx->evaluateFeature || !ctx->releaseFeature) {
        delete ctx;
        return -5;
    }

    ctx->device = d3d12Device;
    ctx->queue = d3d12Queue;
    ctx->dllPath = bind.dllPath;
    ctx->dllDir = bind.dllDir;
    ctx->activeConfig = bind.config;

    if (bind.initedDevice == d3d12Device && bind.capParams != nullptr) {
        ctx->ngxInited = true;
        ctx->capParams = bind.capParams;
        ctx->floatSlot = bind.floatSetSlot;
        ctx->getFloatSlotIndex = bind.floatGetSlot;
    } else {
        const wchar_t* searchPaths[1] = { ctx->dllDir.c_str() };
        NgxFeatureCommonInfo commonInfo{};
        commonInfo.pathListInfo.path = searchPaths;
        commonInfo.pathListInfo.length = ctx->dllDir.empty() ? 0u : 1u;

        const int initRc = ctx->initExt(kEdpeNgxNrAppId, L".", d3d12Device,
                                        static_cast<int>(kDlssNrNgxSdkVersion), &commonInfo);
        if (initRc != kNgxResultSuccess) {
            delete ctx;
            return initRc;
        }
        ctx->ngxInited = true;

        const int capRc = ctx->getCapParams(&ctx->capParams);
        if (capRc != kNgxResultSuccess || !ctx->capParams) {
            delete ctx;
            return (capRc != 0) ? capRc : -6;
        }
        bind.initedDevice = d3d12Device;
        bind.capParams = ctx->capParams;
        bind.floatSetSlot = -1;
        bind.floatGetSlot = 14;
        bind.forwarderInited = false;
        bind.forwarderDllPath.clear();
    }

    if (bind.floatSetSlot < 0) {
        ctx->discoverFloatSlot();
        bind.floatSetSlot = ctx->floatSlot;
        bind.floatGetSlot = ctx->getFloatSlotIndex;
    }

    // Prefer our open-source forwarder DLL (nvngx.dll_edpe_nr.dll) so nvngx_dlssnr.dll is
    // initialized and invoked directly (bypassing _nvngx.dll Feature 18 routing 0xBAD00004).
    if (HMODULE fwdMod = loadNrForwarderModule(ctx->dllDir)) {
        auto pInit = reinterpret_cast<PFN_FwdInitExt>(GetProcAddress(fwdMod, "edpe_nr_fwd_init_ext"));
        auto pCreate = reinterpret_cast<PFN_FwdCreate>(GetProcAddress(fwdMod, "edpe_nr_fwd_create_feature"));
        auto pEval = reinterpret_cast<PFN_FwdEvaluate>(GetProcAddress(fwdMod, "edpe_nr_fwd_evaluate_feature"));
        auto pRel = reinterpret_cast<PFN_FwdRelease>(GetProcAddress(fwdMod, "edpe_nr_fwd_release_feature"));
        if (pInit && pCreate && pEval && pRel) {
            if (!bind.forwarderInited || bind.forwarderDllPath != ctx->dllPath) {
                const int fwdInitRc = pInit(ctx->dllPath.c_str(), kEdpeNgxNrAppId, L".",
                                            d3d12Device, static_cast<int>(kDlssNrNgxSdkVersion),
                                            ctx->capParams);
                if (fwdInitRc != kNgxResultSuccess) {
                    wchar_t msg[256]{};
                    swprintf_s(msg, L"EDPE DLSS-NR: nvngx_dlssnr.dll Init_Ext via forwarder failed 0x%08X (%hs)",
                               static_cast<unsigned int>(fwdInitRc), ngxResultName(fwdInitRc));
                    EdpeLog(msg);
                    delete ctx;
                    return fwdInitRc;
                }
                bind.forwarderInited = true;
                bind.forwarderDllPath = ctx->dllPath;
                EdpeLog(L"EDPE DLSS-NR: initialized nvngx_dlssnr.dll via nvngx.dll_edpe_nr.dll forwarder");
            }
            ctx->fwdInitExt = pInit;
            ctx->fwdCreate = pCreate;
            ctx->fwdEvaluate = pEval;
            ctx->fwdRelease = pRel;
            ctx->usingForwarder = true;
        }
    }

    *outContext = ctx;
    return 0;
}

int32_t directNgxAllocateResources(void* context, uint32_t width, uint32_t height) {
    auto* ctx = static_cast<DirectNgxNrContext*>(context);
    if (!ctx || width == 0 || height == 0) return -1;
    if (ctx->featureHandle && (ctx->width != width || ctx->height != height)) {
        if (ctx->usingForwarder && ctx->fwdRelease) {
            ctx->fwdRelease(ctx->featureHandle);
        } else if (ctx->releaseFeature) {
            ctx->releaseFeature(ctx->featureHandle);
        }
        ctx->featureHandle = nullptr;
    }
    ctx->width = width;
    ctx->height = height;
    // Feature handle creation records initialization work onto a live D3D12 command list,
    // so it is created lazily on the first evaluate() call with desc->d3d12CmdList.
    return 0;
}

int32_t directNgxEvaluate(void* context, const DlssNrEvalDesc* desc) {
    auto* ctx = static_cast<DirectNgxNrContext*>(context);
    if (!ctx || !desc || !desc->d3d12CmdList ||
        !desc->colorIn || !desc->colorOut || !desc->depthIn || !desc->motionIn) {
        return -1;
    }

    if (!ctx->featureHandle) {
        ctx->writeCreationParams(desc->renderWidth, desc->renderHeight);
        void* handle = nullptr;
        const int createRc = ctx->usingForwarder
            ? ctx->fwdCreate(desc->d3d12CmdList, static_cast<int>(kDlssNrNgxFeatureId), ctx->capParams, &handle)
            : ctx->createFeature(desc->d3d12CmdList, static_cast<int>(kDlssNrNgxFeatureId), ctx->capParams, &handle);
        if (createRc != kNgxResultSuccess || !handle) {
            wchar_t msg[256]{};
            swprintf_s(msg, L"EDPE DLSS-NR: CreateFeature(18) via %ls failed 0x%08X (%hs)",
                       ctx->usingForwarder ? L"forwarder" : L"_nvngx proxy",
                       static_cast<unsigned int>(createRc), ngxResultName(createRc));
            EdpeLog(msg);
            return (createRc != 0) ? createRc : -7;
        }
        ctx->featureHandle = handle;
        ctx->width = desc->renderWidth;
        ctx->height = desc->renderHeight;

        float rbIntensity = -1.0f, rbStruct = -1.0f, rbTone = -1.0f;
        uint32_t rbStyle = 99u;
        ctx->getFloat("DLSSNR.Intensity", &rbIntensity);
        ctx->getFloat("DLSSNR.LocalStructureStrength", &rbStruct);
        ctx->getFloat("DLSSNR.LocalToneStrength", &rbTone);
        ctx->getUInt("DLSSNR.Style", &rbStyle);
        wchar_t msg[320]{};
        swprintf_s(msg,
                   L"EDPE DLSS-NR: CreateFeature(18) OK %ux%u | readback Intensity=%.2f Struct=%.2f Tone=%.2f Style=%u (floatSet=%d)",
                   desc->renderWidth, desc->renderHeight,
                   rbIntensity, rbStruct, rbTone, rbStyle, ctx->floatSlot);
        EdpeLog(msg);
    }

    const uint32_t gw = desc->effectiveGuideWidth();
    const uint32_t gh = desc->effectiveGuideHeight();

    ctx->setResource("DLSSNR.Color", desc->colorIn);
    ctx->setResource("DLSSNR.Depth", desc->depthIn);
    ctx->setResource("DLSSNR.MVec", desc->motionIn);
    ctx->setResource("DLSSNR.Output", desc->colorOut);

    // Explicitly null UI pointers because EDPE isolates UiLayer strictly after NR.
    ctx->setResource("DLSSNR.UI", nullptr);
    ctx->setResource("DLSSNR.UIAlpha", nullptr);
    ctx->setResource("DLSSNR.Backbuffer", nullptr);
    ctx->setUInt("DLSSNR.UISubrectBaseX", 0u);
    ctx->setUInt("DLSSNR.UISubrectBaseY", 0u);
    ctx->setUInt("DLSSNR.UISubrectWidth", 0u);
    ctx->setUInt("DLSSNR.UISubrectHeight", 0u);
    ctx->setUInt("DLSSNR.UIAlphaSubrectBaseX", 0u);
    ctx->setUInt("DLSSNR.UIAlphaSubrectBaseY", 0u);
    ctx->setUInt("DLSSNR.UIAlphaSubrectWidth", 0u);
    ctx->setUInt("DLSSNR.UIAlphaSubrectHeight", 0u);
    ctx->setUInt("DLSSNR.BackbufferSubrectBaseX", 0u);
    ctx->setUInt("DLSSNR.BackbufferSubrectBaseY", 0u);
    ctx->setUInt("DLSSNR.BackbufferSubrectWidth", 0u);
    ctx->setUInt("DLSSNR.BackbufferSubrectHeight", 0u);

    ctx->setUInt("DLSSNR.Enabled", 1u);
    ctx->setUInt("DLSSNR.Width", desc->renderWidth);
    ctx->setUInt("DLSSNR.Height", desc->renderHeight);
    ctx->setUInt("DLSSNR.DepthInverted", desc->depthInverted ? 1u : 0u);
    ctx->setUInt("DLSSNR.Reset", desc->reset ? 1u : 0u);

    ctx->setUInt("DLSSNR.ColorSubrectBaseX", 0u);
    ctx->setUInt("DLSSNR.ColorSubrectBaseY", 0u);
    ctx->setUInt("DLSSNR.ColorSubrectWidth", desc->renderWidth);
    ctx->setUInt("DLSSNR.ColorSubrectHeight", desc->renderHeight);
    ctx->setUInt("DLSSNR.OutputSubrectBaseX", 0u);
    ctx->setUInt("DLSSNR.OutputSubrectBaseY", 0u);
    ctx->setUInt("DLSSNR.OutputSubrectWidth", desc->renderWidth);
    ctx->setUInt("DLSSNR.OutputSubrectHeight", desc->renderHeight);
    ctx->setUInt("DLSSNR.DepthSubrectBaseX", 0u);
    ctx->setUInt("DLSSNR.DepthSubrectBaseY", 0u);
    ctx->setUInt("DLSSNR.DepthSubrectWidth", gw);
    ctx->setUInt("DLSSNR.DepthSubrectHeight", gh);
    ctx->setUInt("DLSSNR.MVecSubrectBaseX", 0u);
    ctx->setUInt("DLSSNR.MVecSubrectBaseY", 0u);
    ctx->setUInt("DLSSNR.MVecSubrectWidth", gw);
    ctx->setUInt("DLSSNR.MVecSubrectHeight", gh);

    ctx->setFloat("DLSSNR.MVecScaleX", desc->mvScaleX);
    ctx->setFloat("DLSSNR.MVecScaleY", desc->mvScaleY);

    ctx->activeConfig = directNgxBinding().config;
    ctx->setFloat("DLSSNR.Intensity", std::clamp(ctx->activeConfig.intensity, 0.0f, 2.0f));
    ctx->setUInt("DLSSNR.Style", static_cast<uint32_t>(ctx->activeConfig.style));
    ctx->setFloat("DLSSNR.LocalStructureStrength", std::clamp(ctx->activeConfig.localStructureStrength, 0.0f, 2.0f));
    ctx->setFloat("DLSSNR.LocalToneStrength", std::clamp(ctx->activeConfig.localToneStrength, 0.0f, 2.0f));
    ctx->setFloat("DLSSNR.SkinStructureStrength", std::clamp(ctx->activeConfig.skinStructureStrength, -1.0f, 2.0f));
    const uint32_t autoMask = (ctx->activeConfig.useAutoMask || ctx->activeConfig.effectiveDetailStabilityActive()) ? 1u : 0u;
    ctx->setUInt("DLSSNR.UseAutoMask", autoMask);

    const int evalRc = ctx->usingForwarder
        ? ctx->fwdEvaluate(desc->d3d12CmdList, ctx->featureHandle, ctx->capParams, nullptr)
        : ctx->evaluateFeature(desc->d3d12CmdList, ctx->featureHandle, ctx->capParams, nullptr);
    if (evalRc != kNgxResultSuccess) {
        wchar_t msg[256]{};
        swprintf_s(msg, L"EDPE DLSS-NR: EvaluateFeature via %ls failed 0x%08X (%hs)",
                   ctx->usingForwarder ? L"forwarder" : L"_nvngx proxy",
                   static_cast<unsigned int>(evalRc), ngxResultName(evalRc));
        EdpeLog(msg);
    }
    return (evalRc == kNgxResultSuccess) ? 0 : evalRc;
}

void directNgxReleaseResources(void* context) {
    auto* ctx = static_cast<DirectNgxNrContext*>(context);
    if (!ctx) return;
    if (ctx->featureHandle) {
        if (ctx->usingForwarder && ctx->fwdRelease) {
            ctx->fwdRelease(ctx->featureHandle);
        } else if (ctx->releaseFeature) {
            ctx->releaseFeature(ctx->featureHandle);
        }
        ctx->featureHandle = nullptr;
    }
    ctx->width = 0;
    ctx->height = 0;
}

void directNgxUnloadFeature(void* context) {
    auto* ctx = static_cast<DirectNgxNrContext*>(context);
    if (!ctx) return;
    // Feature-only release; NEVER invoke NVSDK_NGX_D3D12_Shutdown1 or FreeLibrary mid-session (Issue #54).
    directNgxReleaseResources(ctx);
    delete ctx;
}

DlssNrOps makeDirectNgxOps() {
    DlssNrOps ops{};
    ops.getAbiVersion = &directNgxGetAbiVersion;
    ops.querySupported = &directNgxQuerySupported;
    ops.initFeature = &directNgxInitFeature;
    ops.allocateResources = &directNgxAllocateResources;
    ops.evaluate = &directNgxEvaluate;
    ops.releaseResources = &directNgxReleaseResources;
    ops.unloadFeature = &directNgxUnloadFeature;
    return ops;
}

#endif // _WIN32

} // namespace

struct NvidiaDlssNrBackend::D3D11BridgeHost {
#ifdef _WIN32
    ID3D11Device* boundDevice = nullptr;
    D3D11D3D12Bridge bridge;
    GBufferUnpackPass unpackPass;
    bool unpackInited = false;
    bool loggedFaultOnce = false;

    void reset() {
        unpackPass.shutdown();
        unpackInited = false;
        bridge.shutdown();
        boundDevice = nullptr;
    }
#endif
};

NvidiaDlssNrBackend::NvidiaDlssNrBackend() = default;

NvidiaDlssNrBackend& NvidiaDlssNrBackend::instance() {
    static NvidiaDlssNrBackend s_instance;
    return s_instance;
}

NvidiaDlssNrBackend::~NvidiaDlssNrBackend() {
    if (!processExiting_.load(std::memory_order_acquire)) {
        shutdown();
    }
}

void NvidiaDlssNrBackend::setUnavailableReasonLocked(const char* reason) {
    copyTruncated(unavailableReason_, sizeof(unavailableReason_), reason);
}

void NvidiaDlssNrBackend::updateCachedAvailabilityLocked(const DlssNrAvailabilityInfo& info) const {
    cachedAvailability_ = info;
    libraryAvailableCached_.store(info.available, std::memory_order_release);
    availabilityCached_.store(true, std::memory_order_release);
}

DlssNrAvailabilityInfo NvidiaDlssNrBackend::probeAndStoreAvailabilityLocked(
    const std::string& requestedPath,
    bool isWineOrProton,
    bool allowInfoLog) const {
    DlssNrAvailabilityInfo info{};
    if (isWineOrProton) {
        info = makeDlssNrAvailabilityInfo(
            DlssNrAvailabilityStatus::UnsupportedPlatform,
            nullptr, nullptr, "Wine/Proton runtime");
    } else {
        std::string resolved;
        std::string version;
        const bool found = probeUserStagedLibrary(requestedPath, &resolved, &version);
        if (found) {
            info = makeDlssNrAvailabilityInfo(
                DlssNrAvailabilityStatus::Available,
                resolved.c_str(),
                version.empty() ? nullptr : version.c_str(),
                nullptr);
        } else {
            info = makeDlssNrAvailabilityInfo(
                DlssNrAvailabilityStatus::MissingDll,
                resolved.c_str(),
                nullptr,
                nullptr);
        }
    }
    updateCachedAvailabilityLocked(info);
#ifdef _WIN32
    if (allowInfoLog && !loggedAvailabilityOnce_) {
        loggedAvailabilityOnce_ = true;
        if (info.available) {
            EdpeLog((L"EDPE DLSS-NR: detected user-staged nvngx_dlssnr.dll (" +
                     utf8ToWide(info.resolvedPath) + L")").c_str());
        } else {
            EdpeLog((L"EDPE DLSS-NR: " + utf8ToWide(info.unavailableReason)).c_str());
        }
    }
#else
    (void)allowInfoLog;
#endif
    return info;
}

DlssNrAvailabilityInfo NvidiaDlssNrBackend::ensureAvailabilityCached(
    const std::string& requestedPath,
    bool isWineOrProton) const {
    if (availabilityCached_.load(std::memory_order_acquire)) {
        std::lock_guard<std::mutex> lock(availabilityMutex_);
        return cachedAvailability_;
    }
    std::lock_guard<std::mutex> lock(availabilityMutex_);
    if (availabilityCached_.load(std::memory_order_acquire)) {
        return cachedAvailability_;
    }
    return probeAndStoreAvailabilityLocked(requestedPath, isWineOrProton, /*allowInfoLog=*/true);
}

DlssNrAvailabilityInfo NvidiaDlssNrBackend::refreshAvailabilityCache(
    const std::string& requestedPath,
    bool isWineOrProton) const {
    std::lock_guard<std::mutex> lock(availabilityMutex_);
    return probeAndStoreAvailabilityLocked(requestedPath, isWineOrProton, /*allowInfoLog=*/false);
}

DlssNrAvailabilityInfo NvidiaDlssNrBackend::cachedAvailability() const {
    std::lock_guard<std::mutex> lock(availabilityMutex_);
    return cachedAvailability_;
}

bool NvidiaDlssNrBackend::isAvailabilityCached() const noexcept {
    return availabilityCached_.load(std::memory_order_acquire);
}

bool NvidiaDlssNrBackend::isLibraryAvailableFast() const noexcept {
    return libraryAvailableCached_.load(std::memory_order_acquire);
}

void NvidiaDlssNrBackend::setCachedAvailabilityForTesting(const DlssNrAvailabilityInfo& info) {
    std::lock_guard<std::mutex> lock(availabilityMutex_);
    updateCachedAvailabilityLocked(info);
}

void NvidiaDlssNrBackend::releaseActiveFeatureLocked() {
    // Feature-only unload: never invoke global mid-session slShutdown() or FreeLibrary().
    if (resourcesAllocated_ && featureContext_ != nullptr && ops_.releaseResources != nullptr) {
        ops_.releaseResources(featureContext_);
    }
    if (featureContext_ != nullptr && ops_.unloadFeature != nullptr) {
        ops_.unloadFeature(featureContext_);
    }
    featureContext_ = nullptr;
    resourcesAllocated_ = false;
    activeWidth_ = 0;
    activeHeight_ = 0;
    initialized_.store(false, std::memory_order_release);
}

void NvidiaDlssNrBackend::cleanupPartialInitLocked(bool contextCreated, bool resourcesAllocated) {
    ++partialInitCleanups_;
    if (resourcesAllocated && featureContext_ != nullptr && ops_.releaseResources != nullptr) {
        ops_.releaseResources(featureContext_);
    }
    if (contextCreated && featureContext_ != nullptr && ops_.unloadFeature != nullptr) {
        ops_.unloadFeature(featureContext_);
    }
    featureContext_ = nullptr;
    resourcesAllocated_ = false;
    activeWidth_ = 0;
    activeHeight_ = 0;
    initialized_.store(false, std::memory_order_release);
}

bool NvidiaDlssNrBackend::probeUserStagedLibrary(const std::string& requestedPath,
                                                 std::string* outResolvedPath,
                                                 std::string* outVersion) const {
#ifdef _WIN32
    const std::wstring widePath = resolveUserStagedNrDllPath(requestedPath);
    if (outResolvedPath) {
        *outResolvedPath = wideToUtf8(widePath);
    }
    std::error_code ec;
    const bool exists = std::filesystem::is_regular_file(std::filesystem::path(widePath), ec);
    if (outVersion) {
        *outVersion = exists ? queryDllFileVersion(widePath) : std::string();
    }
    return exists;
#else
    if (outResolvedPath) {
        *outResolvedPath = requestedPath.empty() ? "nvngx_dlssnr.dll" : requestedPath;
    }
    if (outVersion) {
        outVersion->clear();
    }
    return false;
#endif
}

bool NvidiaDlssNrBackend::loadUserStagedLibraryLocked(const std::string& requestedPath) {
#ifdef _WIN32
    const std::wstring widePath = resolveUserStagedNrDllPath(requestedPath);
    const std::string utf8Path = wideToUtf8(widePath);
    copyTruncated(resolvedPath_, sizeof(resolvedPath_), utf8Path.c_str());

    if (dllHandle_ != nullptr && ops_.isComplete()) {
        if (usingDirectNgx_) {
            directNgxBinding().config = config_;
        }
        libraryLoaded_ = true;
        return true;
    }

    std::error_code ec;
    const std::filesystem::path fsPath(widePath);
    if (!std::filesystem::is_regular_file(fsPath, ec)) {
        libraryLoaded_ = false;
        usingDirectNgx_ = false;
        const auto info = makeDlssNrAvailabilityInfo(
            DlssNrAvailabilityStatus::MissingDll, utf8Path.c_str(), nullptr, nullptr);
        {
            std::lock_guard<std::mutex> availLock(availabilityMutex_);
            updateCachedAvailabilityLocked(info);
        }
        setUnavailableReasonLocked(info.unavailableReason);
        return false;
    }

    const std::string ver = queryDllFileVersion(widePath);
    copyTruncated(detectedDllVersion_, sizeof(detectedDllVersion_),
                  ver.empty() ? "unknown" : ver.c_str());

    DWORD loadFlags = 0;
    if (fsPath.is_absolute()) {
        loadFlags = LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS;
    }

    HMODULE mod = LoadLibraryExW(widePath.c_str(), nullptr, loadFlags);
    if (!mod && loadFlags != 0) {
        mod = LoadLibraryExW(widePath.c_str(), nullptr, 0);
    }
    if (!mod) {
        libraryLoaded_ = false;
        usingDirectNgx_ = false;
        const auto info = makeDlssNrAvailabilityInfo(
            DlssNrAvailabilityStatus::LoadOrInitFailed,
            utf8Path.c_str(),
            ver.empty() ? nullptr : ver.c_str(),
            "LoadLibraryExW failed");
        {
            std::lock_guard<std::mutex> availLock(availabilityMutex_);
            updateCachedAvailabilityLocked(info);
        }
        setUnavailableReasonLocked(info.unavailableReason);
        return false;
    }

    // Keep module pinned for process lifetime (never FreeLibrary mid-session; Issue #54).
    dllHandle_ = static_cast<void*>(mod);
    libraryLoaded_ = true;

    // 1. Check for real NVIDIA DLSS 5 NGX snippet exports (nvngx_dlssnr.dll).
    if (GetProcAddress(mod, "NVSDK_NGX_D3D12_CreateFeature") != nullptr &&
        GetProcAddress(mod, "NVSDK_NGX_D3D12_EvaluateFeature") != nullptr) {
        auto& bind = directNgxBinding();
        bind.dllPath = widePath;
        bind.dllDir = fsPath.parent_path().wstring();
        bind.config = config_;
        usingDirectNgx_ = true;
        ops_ = makeDirectNgxOps();
        {
            std::lock_guard<std::mutex> availLock(availabilityMutex_);
            updateCachedAvailabilityLocked(makeDlssNrAvailabilityInfo(
                DlssNrAvailabilityStatus::Available,
                utf8Path.c_str(),
                ver.empty() ? nullptr : ver.c_str(),
                nullptr));
        }
        return true;
    }

    // 2. Fallback: legacy EDPE community C-ABI adapter exports (sl.dlss_nr.dll).
    DlssNrOps loaded{};
    loaded.getAbiVersion = reinterpret_cast<decltype(loaded.getAbiVersion)>(
        GetProcAddress(mod, "edpe_dlss_nr_get_abi_version"));
    loaded.querySupported = reinterpret_cast<decltype(loaded.querySupported)>(
        GetProcAddress(mod, "edpe_dlss_nr_query_supported"));
    loaded.initFeature = reinterpret_cast<decltype(loaded.initFeature)>(
        GetProcAddress(mod, "edpe_dlss_nr_init_feature"));
    loaded.allocateResources = reinterpret_cast<decltype(loaded.allocateResources)>(
        GetProcAddress(mod, "edpe_dlss_nr_allocate_resources"));
    loaded.evaluate = reinterpret_cast<decltype(loaded.evaluate)>(
        GetProcAddress(mod, "edpe_dlss_nr_evaluate"));
    loaded.releaseResources = reinterpret_cast<decltype(loaded.releaseResources)>(
        GetProcAddress(mod, "edpe_dlss_nr_release_resources"));
    loaded.unloadFeature = reinterpret_cast<decltype(loaded.unloadFeature)>(
        GetProcAddress(mod, "edpe_dlss_nr_unload_feature"));

    if (!loaded.isComplete()) {
        ops_ = {};
        usingDirectNgx_ = false;
        const auto info = makeDlssNrAvailabilityInfo(
            DlssNrAvailabilityStatus::LoadOrInitFailed,
            utf8Path.c_str(),
            ver.empty() ? nullptr : ver.c_str(),
            "missing NVSDK_NGX_D3D12_* and edpe_dlss_nr_* exports");
        {
            std::lock_guard<std::mutex> availLock(availabilityMutex_);
            updateCachedAvailabilityLocked(info);
        }
        setUnavailableReasonLocked(info.unavailableReason);
        return false;
    }

    usingDirectNgx_ = false;
    ops_ = loaded;
    {
        std::lock_guard<std::mutex> availLock(availabilityMutex_);
        updateCachedAvailabilityLocked(makeDlssNrAvailabilityInfo(
            DlssNrAvailabilityStatus::Available,
            utf8Path.c_str(),
            ver.empty() ? nullptr : ver.c_str(),
            nullptr));
    }
    return true;
#else
    const char* pathStr = requestedPath.empty() ? "nvngx_dlssnr.dll" : requestedPath.c_str();
    copyTruncated(resolvedPath_, sizeof(resolvedPath_), pathStr);
    libraryLoaded_ = false;
    usingDirectNgx_ = false;
    const auto info = makeDlssNrAvailabilityInfo(
        DlssNrAvailabilityStatus::MissingDll, pathStr, nullptr, nullptr);
    {
        std::lock_guard<std::mutex> availLock(availabilityMutex_);
        updateCachedAvailabilityLocked(info);
    }
    setUnavailableReasonLocked(info.unavailableReason);
    return false;
#endif
}

bool NvidiaDlssNrBackend::initializeWithLoadedOpsLocked(ID3D12Device* d3d12Device,
                                                        ID3D12CommandQueue* d3d12Queue,
                                                        uint32_t renderWidth,
                                                        uint32_t renderHeight) {
    detectedAbiVersion_ = ops_.getAbiVersion();
    abiCompatible_ = (detectedAbiVersion_ == kDlssNrAbiVersion);
    if (!abiCompatible_) {
        char buf[256]{};
        std::snprintf(buf, sizeof(buf),
                      "DLSS-NR ABI mismatch: library v%u != expected v%u (fail-open)",
                      detectedAbiVersion_, kDlssNrAbiVersion);
        setUnavailableReasonLocked(buf);
        initialized_.store(false, std::memory_order_release);
        return false;
    }

    const int32_t supportRc = ops_.querySupported(d3d12Device, config_.isWineOrProton);
    if (supportRc != 0) {
        char buf[256]{};
        std::snprintf(buf, sizeof(buf),
                      config_.isWineOrProton
                          ? "DLSS-NR unsupported under Wine/Proton (code %d, fail-open)"
                          : "DLSS-NR unsupported on current GPU/driver (code %d, fail-open)",
                      supportRc);
        setUnavailableReasonLocked(buf);
        initialized_.store(false, std::memory_order_release);
        return false;
    }

    void* ctx = nullptr;
    const int32_t initRc = ops_.initFeature(d3d12Device, d3d12Queue, config_.useManualHooking, &ctx);
    if (initRc != 0 || ctx == nullptr) {
        char buf[256]{};
        std::snprintf(buf, sizeof(buf),
                      "DLSS-NR initFeature failed (0x%08X %s, fail-open)",
                      static_cast<unsigned int>(initRc),
#ifdef _WIN32
                      ngxResultName(initRc)
#else
                      "error"
#endif
                      );
        setUnavailableReasonLocked(buf);
        featureContext_ = ctx;
        cleanupPartialInitLocked(ctx != nullptr, false);
        return false;
    }

    featureContext_ = ctx;
    const int32_t allocRc = ops_.allocateResources(featureContext_, renderWidth, renderHeight);
    if (allocRc != 0) {
        char buf[256]{};
        std::snprintf(buf, sizeof(buf),
                      "DLSS-NR allocateResources failed (code %d, partial init cleaned up)", allocRc);
        setUnavailableReasonLocked(buf);
        cleanupPartialInitLocked(true, false);
        return false;
    }

    resourcesAllocated_ = true;
    activeWidth_ = renderWidth;
    activeHeight_ = renderHeight;
    pendingReset_.store(true, std::memory_order_release);
    setUnavailableReasonLocked("");
    initialized_.store(true, std::memory_order_release);
    return true;
}

bool NvidiaDlssNrBackend::initialize(ID3D12Device* d3d12Device,
                                     ID3D12CommandQueue* d3d12Queue,
                                     uint32_t renderWidth,
                                     uint32_t renderHeight,
                                     const DlssNrRuntimeConfig& config) {
    if (processExiting_.load(std::memory_order_acquire)) {
        return false;
    }

    std::lock_guard<std::mutex> lock(mutex_);
    releaseActiveFeatureLocked();
    config_ = config;
    config_.passes = 1u; // Clamped to 1 per ABI spec
    faulted_.store(false, std::memory_order_release);

    if (!config.enabled) {
        setUnavailableReasonLocked("DLSS-NR disabled (opt-in [NeuralRendering] Enabled=0)");
        return false;
    }

    if (config.isWineOrProton) {
        setUnavailableReasonLocked("DLSS-NR unsupported under Wine/Proton (fail-open)");
        return false;
    }

    if (d3d12Device == nullptr || d3d12Queue == nullptr) {
        setUnavailableReasonLocked("D3D11D3D12Bridge device/queue unavailable (fail-open)");
        return false;
    }

    if (renderWidth == 0 || renderHeight == 0) {
        setUnavailableReasonLocked("Invalid render dimensions for DLSS-NR (fail-open)");
        return false;
    }

    if (!loadUserStagedLibraryLocked(config.libraryPath)) {
        return false;
    }

    return initializeWithLoadedOpsLocked(d3d12Device, d3d12Queue, renderWidth, renderHeight);
}

bool NvidiaDlssNrBackend::initializeWithOps(ID3D12Device* d3d12Device,
                                            ID3D12CommandQueue* d3d12Queue,
                                            uint32_t renderWidth,
                                            uint32_t renderHeight,
                                            const DlssNrRuntimeConfig& config,
                                            const DlssNrOps& ops,
                                            const char* libraryLabel) {
    if (processExiting_.load(std::memory_order_acquire)) {
        return false;
    }

    std::lock_guard<std::mutex> lock(mutex_);
    releaseActiveFeatureLocked();
    config_ = config;
    config_.passes = 1u;
    ops_ = ops;
    usingDirectNgx_ = false;
    faulted_.store(false, std::memory_order_release);
    copyTruncated(resolvedPath_, sizeof(resolvedPath_), libraryLabel ? libraryLabel : "mock:nvngx_dlssnr");

    if (!config.enabled) {
        setUnavailableReasonLocked("DLSS-NR disabled (opt-in [NeuralRendering] Enabled=0)");
        return false;
    }

    if (d3d12Device == nullptr || d3d12Queue == nullptr) {
        setUnavailableReasonLocked("D3D11D3D12Bridge device/queue unavailable (fail-open)");
        return false;
    }

    if (renderWidth == 0 || renderHeight == 0) {
        setUnavailableReasonLocked("Invalid render dimensions for DLSS-NR (fail-open)");
        return false;
    }

    if (!ops_.isComplete()) {
        libraryLoaded_ = false;
        setUnavailableReasonLocked("DLSS-NR ops table incomplete or missing exports (fail-open)");
        return false;
    }

    libraryLoaded_ = true;
    return initializeWithLoadedOpsLocked(d3d12Device, d3d12Queue, renderWidth, renderHeight);
}

bool NvidiaDlssNrBackend::evaluate(const DlssNrEvalDesc& desc) {
    if (processExiting_.load(std::memory_order_acquire) ||
        !initialized_.load(std::memory_order_acquire) ||
        faulted_.load(std::memory_order_acquire)) {
        return false;
    }

    std::lock_guard<std::mutex> lock(mutex_);
    if (processExiting_.load(std::memory_order_acquire) ||
        !initialized_.load(std::memory_order_acquire) ||
        faulted_.load(std::memory_order_acquire) ||
        featureContext_ == nullptr ||
        ops_.evaluate == nullptr) {
        return false;
    }

    if (desc.pauseOrMenuActive) {
        pendingReset_.store(true, std::memory_order_release);
        ++skippedInvalidFrames_;
        return false;
    }

    if (!desc.isValid() ||
        desc.renderWidth != activeWidth_ ||
        desc.renderHeight != activeHeight_) {
        ++skippedInvalidFrames_;
        return false;
    }

    DlssNrEvalDesc effectiveDesc = desc;
    if (pendingReset_.load(std::memory_order_acquire)) {
        effectiveDesc.reset = true;
    }

    const auto t0 = std::chrono::high_resolution_clock::now();
    const int32_t rc = ops_.evaluate(featureContext_, &effectiveDesc);
    const auto t1 = std::chrono::high_resolution_clock::now();
    if (rc != 0) {
        faulted_.store(true, std::memory_order_release);
        char buf[256]{};
        std::snprintf(buf, sizeof(buf),
                      "DLSS-NR evaluate faulted (0x%08X %s); failing open to standard upscaler",
                      static_cast<unsigned int>(rc),
#ifdef _WIN32
                      ngxResultName(rc)
#else
                      "error"
#endif
                      );
        setUnavailableReasonLocked(buf);
        return false;
    }

    lastGpuTimeMs_ = std::chrono::duration<float, std::milli>(t1 - t0).count();
    pendingReset_.store(false, std::memory_order_release);
    ++evaluatedFrames_;
    return true;
}

bool NvidiaDlssNrBackend::executeD3D11Pass(const DlssNrD3D11PassInputs& inputs,
                                           const DlssNrRuntimeConfig& config,
                                           ID3D11Texture2D** outColorTex,
                                           ID3D11ShaderResourceView** outColorSrv) {
    if (outColorTex) *outColorTex = nullptr;
    if (outColorSrv) *outColorSrv = nullptr;

    if (!config.enabled ||
        processExiting_.load(std::memory_order_acquire) ||
        faulted_.load(std::memory_order_acquire)) {
        return false;
    }

    // Fail-open before any D3D12 bridge or G-Buffer unpack allocation when nvngx_dlssnr.dll is absent.
    const auto avail = ensureAvailabilityCached(config.libraryPath, config.isWineOrProton);
    if (!avail.available) {
        return false;
    }

#ifdef _WIN32
    if (inputs.pauseOrMenuActive) {
        requestReset();
        std::lock_guard<std::mutex> lock(mutex_);
        ++skippedInvalidFrames_;
        return false;
    }

    if (!inputs.device || !inputs.context ||
        !inputs.colorIn || !inputs.depthIn || !inputs.motionIn ||
        inputs.workWidth == 0 || inputs.workHeight == 0 ||
        inputs.guideWidth == 0 || inputs.guideHeight == 0 ||
        !inputs.uiLayerIsolated ||
        !inputs.gbuffer.isValidForFrame(inputs.frameIndex, inputs.guideWidth, inputs.guideHeight)) {
        std::lock_guard<std::mutex> lock(mutex_);
        ++skippedInvalidFrames_;
        return false;
    }

    Microsoft::WRL::ComPtr<ID3D11DeviceContext4> ctx4;
    if (FAILED(inputs.context->QueryInterface(IID_PPV_ARGS(&ctx4))) || !ctx4) {
        std::lock_guard<std::mutex> lock(mutex_);
        setUnavailableReasonLocked("ID3D11DeviceContext4 unavailable for DLSS-NR fence sync (fail-open)");
        return false;
    }

    if (!d3d11Host_) {
        d3d11Host_ = std::make_unique<D3D11BridgeHost>();
    }

    if (d3d11Host_->boundDevice != inputs.device || !d3d11Host_->bridge.isInitialized()) {
        d3d11Host_->reset();
        const std::wstring agilityDir = D3D11D3D12Bridge::stagedAgilitySdkDir();
        if (!d3d11Host_->bridge.initialize(inputs.device, agilityDir.empty() ? nullptr : agilityDir.c_str())) {
            std::lock_guard<std::mutex> lock(mutex_);
            faulted_.store(true, std::memory_order_release);
            setUnavailableReasonLocked("D3D11D3D12Bridge initialization failed for DLSS-NR (fail-open)");
            return false;
        }
        d3d11Host_->boundDevice = inputs.device;
        d3d11Host_->unpackInited = d3d11Host_->unpackPass.initialize(inputs.device, inputs.context);
    }

    const bool needReinit = !isInitialized() ||
                            activeWidth_ != inputs.workWidth ||
                            activeHeight_ != inputs.workHeight ||
                            config_.requiresReinitFrom(config);
    if (!needReinit && config_.tuningDiffersFrom(config)) {
        std::lock_guard<std::mutex> lock(mutex_);
        config_ = config;
        config_.passes = 1u;
        if (usingDirectNgx_) {
            directNgxBinding().config = config_;
        }
    }
    if (needReinit) {
        if (d3d11Host_->bridge.isInitialized()) {
            d3d11Host_->bridge.waitGpuIdle();
        }
        if (!initialize(d3d11Host_->bridge.d3d12Device(),
                        d3d11Host_->bridge.commandQueue(),
                        inputs.workWidth,
                        inputs.workHeight,
                        config)) {
            faulted_.store(true, std::memory_order_release);
            if (!d3d11Host_->loggedFaultOnce) {
                d3d11Host_->loggedFaultOnce = true;
                const auto snap = statusSnapshot();
                EdpeLog((L"EDPE DLSS-NR: init failed -> fail-open (" +
                         utf8ToWide(snap.unavailableReason) + L")").c_str());
            }
            return false;
        }
    }

    D3D11_TEXTURE2D_DESC srcColorDesc{};
    D3D11_TEXTURE2D_DESC srcDepthDesc{};
    D3D11_TEXTURE2D_DESC srcMotionDesc{};
    inputs.colorIn->GetDesc(&srcColorDesc);
    inputs.depthIn->GetDesc(&srcDepthDesc);
    inputs.motionIn->GetDesc(&srcMotionDesc);

    if (srcColorDesc.Width != inputs.workWidth || srcColorDesc.Height != inputs.workHeight ||
        srcDepthDesc.Width != inputs.guideWidth || srcDepthDesc.Height != inputs.guideHeight ||
        srcMotionDesc.Width != inputs.guideWidth || srcMotionDesc.Height != inputs.guideHeight ||
        srcDepthDesc.Format != DXGI_FORMAT_R32_FLOAT ||
        srcMotionDesc.Format != DXGI_FORMAT_R16G16_FLOAT) {
        std::lock_guard<std::mutex> lock(mutex_);
        ++skippedInvalidFrames_;
        return false;
    }

    const bool wantGBufferUnpack = d3d11Host_->unpackInited;
    if (!d3d11Host_->bridge.ensureNeuralRenderingSlots(
            inputs.workWidth, inputs.workHeight,
            inputs.guideWidth, inputs.guideHeight,
            wantGBufferUnpack,
            srcColorDesc.Format)) {
        std::lock_guard<std::mutex> lock(mutex_);
        faulted_.store(true, std::memory_order_release);
        setUnavailableReasonLocked("Failed to allocate shared D3D11/D3D12 slots for DLSS-NR (fail-open)");
        return false;
    }

    const auto& slots = d3d11Host_->bridge.neuralRenderingSlots();
    const DXGI_FORMAT normalizedSrcFmt =
        (srcColorDesc.Format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB) ? DXGI_FORMAT_R8G8B8A8_UNORM :
        (srcColorDesc.Format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB) ? DXGI_FORMAT_B8G8R8A8_UNORM :
        srcColorDesc.Format;
    if (normalizedSrcFmt != slots.sceneColorIn.format) {
        std::lock_guard<std::mutex> lock(mutex_);
        ++skippedInvalidFrames_;
        return false;
    }

    const uint32_t nextSlot = d3d11Host_->bridge.nextAllocatorSlot();
    d3d11Host_->bridge.waitSlotOnD3D11(ctx4.Get(), nextSlot);

    // Copy scene color, depth, and motion into single-mip shared D3D11/D3D12 textures.
    inputs.context->CopyResource(slots.sceneColorIn.d3d11.Get(), inputs.colorIn);
    inputs.context->CopyResource(slots.depthGuide.d3d11.Get(), inputs.depthIn);
    inputs.context->CopyResource(slots.motionGuide.d3d11.Get(), inputs.motionIn);

    // Unpack DXBC-verified Cobra 4.5.x G-Buffer into shared D3D12 UAVs if available.
    if (slots.isGBufferReady() && d3d11Host_->unpackInited) {
        GBufferUnpackParams unpackParams{};
        unpackParams.enabled = true;
        unpackParams.transformNormalsToWorld = true;
        std::memcpy(unpackParams.worldFromView, inputs.worldFromView, sizeof(unpackParams.worldFromView));
        d3d11Host_->unpackPass.dispatch(
            inputs.context,
            inputs.gbuffer,
            inputs.frameIndex,
            unpackParams,
            slots.unpackedNormalRoughUav.Get(),
            slots.unpackedAlbedoUav.Get(),
            slots.unpackedMaterialUav.Get());
    }

    uint32_t slotIndex = 0;
    ID3D12GraphicsCommandList* cmdList = d3d11Host_->bridge.beginCommandList(slotIndex);
    if (!cmdList) {
        std::lock_guard<std::mutex> lock(mutex_);
        ++skippedInvalidFrames_;
        return false;
    }

    D3D11D3D12Bridge::transitionResources2(
        cmdList,
        slots.sceneColorIn.d3d12.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
        slots.sceneColorOut.d3d12.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    D3D11D3D12Bridge::transitionResources2(
        cmdList,
        slots.depthGuide.d3d12.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
        slots.motionGuide.d3d12.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);

    DlssNrEvalDesc evalDesc{};
    evalDesc.frameIndex = inputs.frameIndex;
    evalDesc.renderWidth = inputs.workWidth;
    evalDesc.renderHeight = inputs.workHeight;
    evalDesc.guideWidth = inputs.guideWidth;
    evalDesc.guideHeight = inputs.guideHeight;
    evalDesc.hookPoint = config.hookPoint;
    evalDesc.hasCleanHdrColor = true;
    evalDesc.hasMotionVectors = true;
    evalDesc.hasDepth = true;
    evalDesc.depthInverted = inputs.depthInverted;
    evalDesc.reset = inputs.reset;
    evalDesc.pauseOrMenuActive = false;
    evalDesc.uiLayerIsolated = inputs.uiLayerIsolated;
    evalDesc.mvScaleX = inputs.mvScaleX;
    evalDesc.mvScaleY = inputs.mvScaleY;
    evalDesc.gbuffer = inputs.gbuffer;
    evalDesc.d3d12CmdList = cmdList;
    evalDesc.colorIn = slots.sceneColorIn.d3d12.Get();
    evalDesc.colorOut = slots.sceneColorOut.d3d12.Get();
    evalDesc.depthIn = slots.depthGuide.d3d12.Get();
    evalDesc.motionIn = slots.motionGuide.d3d12.Get();
    evalDesc.unpackedNormalRough = slots.unpackedNormalRough.d3d12.Get();
    evalDesc.unpackedAlbedo = slots.unpackedAlbedo.d3d12.Get();
    evalDesc.unpackedMaterial = slots.unpackedMaterial.d3d12.Get();

    const bool ok = evaluate(evalDesc);

    D3D11D3D12Bridge::transitionResources2(
        cmdList,
        slots.sceneColorIn.d3d12.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON,
        slots.sceneColorOut.d3d12.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
    D3D11D3D12Bridge::transitionResources2(
        cmdList,
        slots.depthGuide.d3d12.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON,
        slots.motionGuide.d3d12.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);

    const uint64_t doneFence = d3d11Host_->bridge.submitAfterD3D11Signal(ctx4.Get(), slotIndex, false);
    if (!ok || doneFence == 0) {
        if (!d3d11Host_->loggedFaultOnce) {
            d3d11Host_->loggedFaultOnce = true;
            const auto snap = statusSnapshot();
            EdpeLog((L"EDPE DLSS-NR: evaluate failed -> fail-open (" +
                     utf8ToWide(snap.unavailableReason) + L")").c_str());
        }
        return false;
    }

    // Pure GPU-side wait on D3D11 before the upscaler reads sceneColorOut (zero CPU stall).
    d3d11Host_->bridge.waitOnD3D11(ctx4.Get(), doneFence);

    if (outColorTex) *outColorTex = slots.sceneColorOut.d3d11.Get();
    if (outColorSrv) *outColorSrv = slots.sceneColorOutSrv.Get();
    return true;
#else
    (void)inputs;
    return false;
#endif
}

void NvidiaDlssNrBackend::onResize() {
    if (processExiting_.load(std::memory_order_acquire)) {
        return;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    pendingReset_.store(true, std::memory_order_release);
#ifdef _WIN32
    if (d3d11Host_) {
        if (d3d11Host_->bridge.isInitialized()) {
            d3d11Host_->bridge.waitGpuIdle();
        }
        d3d11Host_->unpackPass.onResize();
        d3d11Host_->bridge.releaseNeuralRenderingSlots();
    }
#endif
    releaseActiveFeatureLocked();
}

void NvidiaDlssNrBackend::requestReset() noexcept {
    pendingReset_.store(true, std::memory_order_release);
}

void NvidiaDlssNrBackend::clearFaultAndRetry() {
    if (processExiting_.load(std::memory_order_acquire)) {
        return;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    faulted_.store(false, std::memory_order_release);
    pendingReset_.store(true, std::memory_order_release);
#ifdef _WIN32
    if (d3d11Host_) {
        d3d11Host_->loggedFaultOnce = false;
    }
#endif
}

void NvidiaDlssNrBackend::deactivateFeature() {
    if (processExiting_.load(std::memory_order_acquire)) {
        return;
    }

    std::lock_guard<std::mutex> lock(mutex_);
    if (processExiting_.load(std::memory_order_acquire)) {
        return;
    }

#ifdef _WIN32
    if (d3d11Host_ && d3d11Host_->bridge.isInitialized()) {
        d3d11Host_->bridge.waitGpuIdle();
    }
#endif
    releaseActiveFeatureLocked();
    pendingReset_.store(true, std::memory_order_release);
    faulted_.store(false, std::memory_order_release);
}

void NvidiaDlssNrBackend::shutdown() {
    if (processExiting_.load(std::memory_order_acquire)) {
        return;
    }

    std::lock_guard<std::mutex> lock(mutex_);
    if (processExiting_.load(std::memory_order_acquire)) {
        return;
    }

#ifdef _WIN32
    if (d3d11Host_ && d3d11Host_->bridge.isInitialized()) {
        d3d11Host_->bridge.waitGpuIdle();
    }
#endif
    releaseActiveFeatureLocked();
#ifdef _WIN32
    if (d3d11Host_) {
        d3d11Host_->reset();
        d3d11Host_.reset();
    }
#endif
    faulted_.store(false, std::memory_order_release);
}

void NvidiaDlssNrBackend::abandonForProcessExit() noexcept {
    // Lock-free exit gate (Issue #54): never wait on mutex or call into driver/Streamline teardown.
    processExiting_.store(true, std::memory_order_release);
    initialized_.store(false, std::memory_order_release);
}

bool NvidiaDlssNrBackend::isInitialized() const noexcept {
    return initialized_.load(std::memory_order_acquire);
}

bool NvidiaDlssNrBackend::isFaulted() const noexcept {
    return faulted_.load(std::memory_order_acquire);
}

bool NvidiaDlssNrBackend::isProcessExiting() const noexcept {
    return processExiting_.load(std::memory_order_acquire);
}

const char* NvidiaDlssNrBackend::unavailableReason() const noexcept {
    return unavailableReason_;
}

DlssNrStatusSnapshot NvidiaDlssNrBackend::statusSnapshot() const {
    DlssNrStatusSnapshot snap{};
    snap.processExiting = processExiting_.load(std::memory_order_acquire);
    snap.initialized = initialized_.load(std::memory_order_acquire);
    snap.faulted = faulted_.load(std::memory_order_acquire);

    if (snap.processExiting) {
        copyTruncated(snap.unavailableReason, sizeof(snap.unavailableReason),
                      "Process exiting (DLSS-NR abandoned)");
        return snap;
    }

    std::lock_guard<std::mutex> lock(mutex_);
    snap.enabled = config_.enabled;
    snap.libraryLoaded = libraryLoaded_;
    snap.abiCompatible = abiCompatible_;
    snap.usingDirectNgx = usingDirectNgx_;
    snap.detectedAbiVersion = detectedAbiVersion_;
    snap.activeWidth = activeWidth_;
    snap.activeHeight = activeHeight_;
    snap.hookPoint = config_.hookPoint;
    snap.detailStability = config_.detailStability;
    snap.lastGpuTimeMs = lastGpuTimeMs_;
    snap.evaluatedFrames = evaluatedFrames_;
    snap.skippedInvalidFrames = skippedInvalidFrames_;
    snap.partialInitCleanups = partialInitCleanups_;
    copyTruncated(snap.detectedDllVersion, sizeof(snap.detectedDllVersion), detectedDllVersion_);
    copyTruncated(snap.resolvedPath, sizeof(snap.resolvedPath), resolvedPath_);
    copyTruncated(snap.unavailableReason, sizeof(snap.unavailableReason), unavailableReason_);
    return snap;
}

} // namespace edpe
