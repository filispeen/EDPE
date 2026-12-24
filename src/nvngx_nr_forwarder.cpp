// Minimal open-source C++ forwarder DLL (nvngx.dll_edpe_nr.dll) for user-staged nvngx_dlssnr.dll.
//
// Why this tiny shim exists (verified via OptiScaler_DLSSNR / DLSS5oneclick):
// nvngx_dlssnr.dll inspects its caller's return address via RtlPcToFileHeader and rejects
// any module whose path does not contain "nvngx.dll" with FAIL_PlatformError (0xBAD00002).
// Meanwhile, calling Feature 18 through the driver's _nvngx.dll proxy returns
// FAIL_FeatureNotFound (0xBAD00004) or FAIL_UnableToInitializeFeature (0xBAD0000B) when
// _nvngx.dll was already initialized by D3D11 DLSS SR without the NR snippet path.
//
// Every forwarding call stores its return value in a `volatile int` to prevent tail-call
// optimization (jmp), ensuring RtlPcToFileHeader always resolves this module.
// Never calls FreeLibrary() mid-session (Issue #54).

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <d3d12.h>

namespace {

using PFN_NrInitExt = int(__cdecl*)(unsigned long long appId,
                                    const wchar_t* dataPath,
                                    ID3D12Device* device,
                                    int sdkVersion,
                                    const void* capParams);
using PFN_NrCreate = int(__cdecl*)(ID3D12GraphicsCommandList* cmdList,
                                   int featureId,
                                   const void* params,
                                   void** outHandle);
using PFN_NrEvaluate = int(__cdecl*)(ID3D12GraphicsCommandList* cmdList,
                                     const void* handle,
                                     const void* params,
                                     void* callback);
using PFN_NrRelease = int(__cdecl*)(void* handle);

struct SnippetState {
    HMODULE mod = nullptr;
    PFN_NrInitExt initExt = nullptr;
    PFN_NrCreate createFeature = nullptr;
    PFN_NrEvaluate evaluateFeature = nullptr;
    PFN_NrRelease releaseFeature = nullptr;
};

SnippetState g_snip{};

bool ensureSnippetLoaded(const wchar_t* snippetPath) {
    if (g_snip.mod) {
        return g_snip.createFeature != nullptr && g_snip.evaluateFeature != nullptr;
    }
    if (!snippetPath || snippetPath[0] == L'\0') {
        return false;
    }
    HMODULE mod = LoadLibraryExW(snippetPath, nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!mod) {
        mod = LoadLibraryExW(snippetPath, nullptr, 0);
    }
    if (!mod) {
        return false;
    }
    // Pin module for process lifetime; never FreeLibrary() mid-session (Issue #54).
    g_snip.mod = mod;
    g_snip.initExt = reinterpret_cast<PFN_NrInitExt>(GetProcAddress(mod, "NVSDK_NGX_D3D12_Init_Ext"));
    g_snip.createFeature = reinterpret_cast<PFN_NrCreate>(GetProcAddress(mod, "NVSDK_NGX_D3D12_CreateFeature"));
    g_snip.evaluateFeature = reinterpret_cast<PFN_NrEvaluate>(GetProcAddress(mod, "NVSDK_NGX_D3D12_EvaluateFeature"));
    g_snip.releaseFeature = reinterpret_cast<PFN_NrRelease>(GetProcAddress(mod, "NVSDK_NGX_D3D12_ReleaseFeature"));
    return g_snip.createFeature != nullptr && g_snip.evaluateFeature != nullptr;
}

} // namespace

extern "C" {

__declspec(dllexport) int edpe_nr_fwd_init_ext(const wchar_t* snippetPath,
                                               unsigned long long appId,
                                               const wchar_t* dataPath,
                                               ID3D12Device* device,
                                               int sdkVersion,
                                               const void* capParams) {
    if (!ensureSnippetLoaded(snippetPath) || !g_snip.initExt) {
        return -100;
    }
    volatile int rc = g_snip.initExt(appId, dataPath, device, sdkVersion, capParams);
    return rc;
}

__declspec(dllexport) int edpe_nr_fwd_create_feature(ID3D12GraphicsCommandList* cmdList,
                                                     int featureId,
                                                     const void* params,
                                                     void** outHandle) {
    if (!g_snip.createFeature || !cmdList || !params || !outHandle) {
        return -101;
    }
    volatile int rc = g_snip.createFeature(cmdList, featureId, params, outHandle);
    return rc;
}

__declspec(dllexport) int edpe_nr_fwd_evaluate_feature(ID3D12GraphicsCommandList* cmdList,
                                                       const void* handle,
                                                       const void* params,
                                                       void* callback) {
    if (!g_snip.evaluateFeature || !cmdList || !handle || !params) {
        return -102;
    }
    volatile int rc = g_snip.evaluateFeature(cmdList, handle, params, callback);
    return rc;
}

__declspec(dllexport) int edpe_nr_fwd_release_feature(void* handle) {
    if (!g_snip.releaseFeature || !handle) {
        return 1;
    }
    volatile int rc = g_snip.releaseFeature(handle);
    return rc;
}

} // extern "C"
