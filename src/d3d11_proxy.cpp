#include "d3d11_proxy.h"
#include "crash_logger.h"
#include "context_census.h"
#include "config.h"
#include "dxbc_fanout.h"
#include "input_hook.h"
#include "log.h"
#include "mod_compat.h"
#include "sampler_bias_manager.h"
#include "shader_probe.h"
#include "system_dll.h"
#include "vtable_hook.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cwchar>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <wrl/client.h>
#include <string>
#include <mutex>
#include <set>
#include <tuple>
#include <windows.h>
#include <tlhelp32.h>
#include <dxgi.h>
#include <vector>
#include <intrin.h>

namespace {
using CreateBufferFn = HRESULT(STDMETHODCALLTYPE*)(ID3D11Device*, const D3D11_BUFFER_DESC*,
    const D3D11_SUBRESOURCE_DATA*, ID3D11Buffer**);
using CreateTexture2DFn = HRESULT(STDMETHODCALLTYPE*)(ID3D11Device*, const D3D11_TEXTURE2D_DESC*,
    const D3D11_SUBRESOURCE_DATA*, ID3D11Texture2D**);
using CreateVertexShaderFn = HRESULT(STDMETHODCALLTYPE*)(ID3D11Device*, const void*,
    SIZE_T, ID3D11ClassLinkage*, ID3D11VertexShader**);
using CreatePixelShaderFn = HRESULT(STDMETHODCALLTYPE*)(ID3D11Device*, const void*,
    SIZE_T, ID3D11ClassLinkage*, ID3D11PixelShader**);
using CreateSamplerStateFn = HRESULT(STDMETHODCALLTYPE*)(ID3D11Device*,
    const D3D11_SAMPLER_DESC*, ID3D11SamplerState**);
using CreateDeferredContextFn = HRESULT(STDMETHODCALLTYPE*)(ID3D11Device*, UINT, ID3D11DeviceContext**);

// Per-vtable original method table so wrapped devices (e.g. EDHM/3Dmigoto HackerDevice)
// and underlying native System32 ID3D11Device never overwrite each other's original pointers.
struct DeviceVTableEntry {
    void** vtable = nullptr;
    std::atomic<CreateBufferFn> create_buffer{nullptr};
    std::atomic<CreateTexture2DFn> create_texture2d{nullptr};
    std::atomic<CreateVertexShaderFn> create_vertex_shader{nullptr};
    std::atomic<CreatePixelShaderFn> create_pixel_shader{nullptr};
    std::atomic<CreateSamplerStateFn> create_sampler_state{nullptr};
    std::atomic<CreateDeferredContextFn> create_deferred_context{nullptr};
};

constexpr size_t kMaxDeviceVTables = 16;
std::mutex s_device_vtable_mutex;
DeviceVTableEntry s_device_vtables[kMaxDeviceVTables];
std::atomic<size_t> s_device_vtable_count{0};

const DeviceVTableEntry* findDeviceVTableEntry(ID3D11Device* device) noexcept {
    if (!device) return nullptr;
    void** vt = *reinterpret_cast<void***>(device);
    const size_t count = s_device_vtable_count.load(std::memory_order_acquire);
    for (size_t i = 0; i < count; ++i) {
        if (s_device_vtables[i].vtable == vt) {
            return &s_device_vtables[i];
        }
    }
    return (count > 0) ? &s_device_vtables[0] : nullptr;
}

HRESULT STDMETHODCALLTYPE invokeOriginalCreateSamplerState(ID3D11Device* device,
    const D3D11_SAMPLER_DESC* desc, ID3D11SamplerState** sampler) {
    const auto* entry = findDeviceVTableEntry(device);
    const auto forward = entry ? entry->create_sampler_state.load(std::memory_order_acquire) : nullptr;
    return forward ? forward(device, desc, sampler) : E_FAIL;
}

HRESULT STDMETHODCALLTYPE observedCreateBuffer(ID3D11Device* device,
    const D3D11_BUFFER_DESC* desc, const D3D11_SUBRESOURCE_DATA* initialData,
    ID3D11Buffer** buffer) {
    const auto* entry = findDeviceVTableEntry(device);
    const auto forward = entry ? entry->create_buffer.load(std::memory_order_acquire) : nullptr;
    const HRESULT result = forward ? forward(device, desc, initialData, buffer) : E_FAIL;
    if (SUCCEEDED(result) && buffer && *buffer) {
        ContextCensusOnResourceCreated(*buffer);
    }
    return result;
}

HRESULT STDMETHODCALLTYPE observedCreateTexture2D(ID3D11Device* device,
    const D3D11_TEXTURE2D_DESC* desc, const D3D11_SUBRESOURCE_DATA* initialData,
    ID3D11Texture2D** texture) {
    const auto* entry = findDeviceVTableEntry(device);
    const auto forward = entry ? entry->create_texture2d.load(std::memory_order_acquire) : nullptr;
    const HRESULT result = forward ? forward(device, desc, initialData, texture) : E_FAIL;
    if (SUCCEEDED(result) && texture && *texture) {
        ContextCensusOnResourceCreated(*texture);
    }
    return result;
}
std::atomic<void**> hooked_device_table{nullptr};
std::atomic<bool> retain_vertex_bytecode{false};
std::atomic<bool> s_smooth_motion_detected{false};

HRESULT STDMETHODCALLTYPE observedCreateVertexShader(ID3D11Device* device,
    const void* bytecode, SIZE_T size, ID3D11ClassLinkage* linkage,
    ID3D11VertexShader** shader) {
    const auto* entry = findDeviceVTableEntry(device);
    const auto forward = entry ? entry->create_vertex_shader.load(std::memory_order_acquire) : nullptr;
    if (!forward) return E_FAIL;
    const HRESULT result = forward(device, bytecode, size, linkage, shader);
    if (SUCCEEDED(result) && shader && *shader && bytecode && size) {
        if (size >= 20 && std::memcmp(bytecode, "DXBC", 4) == 0) {
            (*shader)->SetPrivateData(
                kEdpeDxbcDigestGuid, 16u, static_cast<const uint8_t*>(bytecode) + 4);
        }
        if (const uint8_t holoVsTag = EdpeClassifyLoadingHoloVs(bytecode, size); holoVsTag != 0u) {
            (*shader)->SetPrivateData(kEdpeLoadingHoloVsGuid, sizeof(holoVsTag), &holoVsTag);
        }
        if (size <= 65536) {
            // Always retain VS bytecode (<= 64 KiB, same as PS) so WeaponMotionTracker can
            // lazily build Stream-Output geometry shaders for stencil-0x10 weapon draws.
            (*shader)->SetPrivateData(kEdpeVertexBytecodeGuid, static_cast<UINT>(size), bytecode);
            const auto hash = EdpeShaderHash(bytecode, size);
            (*shader)->SetPrivateData(kEdpeShaderHashGuid, sizeof(hash), &hash);
            const auto projCb = edpe::classifyVsProjectionCb(bytecode, size);
            (*shader)->SetPrivateData(kEdpeVsProjCbGuid, sizeof(projCb), &projCb);
            const uint8_t readsDepthT0 = edpe::isDepthOcclusionFlareVertexShader(bytecode, size) ? 1u : 0u;
            (*shader)->SetPrivateData(kEdpeVsReadsDepthT0Guid, sizeof(readsDepthT0), &readsDepthT0);
        }
        ContextCensusOnVertexShaderCreated();
    }
    return result;
}

std::atomic<bool> s_d3d11_chained_active{false};

// 3Dmigoto / EDHM forwards IDXGIDevice to the real device, whose identity is the real ID3D11Device.
// Wrappers that also wrap IDXGIDevice (e.g. ReShade) return themselves and keep per-vtable hooking.
Microsoft::WRL::ComPtr<ID3D11Device> unwrapD3D11Device(ID3D11Device* device) {
    Microsoft::WRL::ComPtr<ID3D11Device> real(device);
    if (!device || !s_d3d11_chained_active.load(std::memory_order_acquire)) return real;
    Microsoft::WRL::ComPtr<IDXGIDevice> dxgi;
    Microsoft::WRL::ComPtr<ID3D11Device> inner;
    if (SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&dxgi))) && dxgi &&
        SUCCEEDED(dxgi.As(&inner)) && inner) {
        real = inner;
    }
    return real;
}

// EDHM substitutes HUD pixel shaders. Remember the hash of the shader the game asked for so
// HUD classification still recognises it; bytecode and digest tags stay the real ones.
thread_local std::uint64_t t_game_pixel_shader_hash = 0;

struct ScopedGamePixelShaderHash {
    std::uint64_t previous;
    explicit ScopedGamePixelShaderHash(std::uint64_t hash) noexcept
        : previous(t_game_pixel_shader_hash) {
        t_game_pixel_shader_hash = hash;
    }
    ~ScopedGamePixelShaderHash() noexcept {
        t_game_pixel_shader_hash = previous;
    }
};

struct WrapperPsVTableEntry {
    void** vtable = nullptr;
    std::atomic<CreatePixelShaderFn> create_pixel_shader{nullptr};
};

WrapperPsVTableEntry s_wrapper_ps_vtables[kMaxDeviceVTables];
std::atomic<size_t> s_wrapper_ps_vtable_count{0};

CreatePixelShaderFn findWrapperCreatePixelShader(ID3D11Device* device) noexcept {
    if (!device) return nullptr;
    void** vt = *reinterpret_cast<void***>(device);
    const size_t count = s_wrapper_ps_vtable_count.load(std::memory_order_acquire);
    for (size_t i = 0; i < count; ++i) {
        if (s_wrapper_ps_vtables[i].vtable == vt) {
            return s_wrapper_ps_vtables[i].create_pixel_shader.load(std::memory_order_acquire);
        }
    }
    return nullptr;
}

HRESULT STDMETHODCALLTYPE wrapperCreatePixelShader(ID3D11Device* device,
    const void* bytecode, SIZE_T size, ID3D11ClassLinkage* linkage,
    ID3D11PixelShader** shader) {
    const auto forward = findWrapperCreatePixelShader(device);
    if (!forward) return E_FAIL;
    ScopedGamePixelShaderHash scope((bytecode && size) ? EdpeShaderHash(bytecode, size) : 0);
    return forward(device, bytecode, size, linkage, shader);
}

HRESULT STDMETHODCALLTYPE observedCreatePixelShader(ID3D11Device* device,
    const void* bytecode, SIZE_T size, ID3D11ClassLinkage* linkage,
    ID3D11PixelShader** shader) {
    const auto* entry = findDeviceVTableEntry(device);
    const auto forward = entry ? entry->create_pixel_shader.load(std::memory_order_acquire) : nullptr;
    if (!forward) return E_FAIL;
    const HRESULT result = forward(device, bytecode, size, linkage, shader);
    if (SUCCEEDED(result) && shader && *shader && bytecode && size) {
        if (size >= 20 && std::memcmp(bytecode, "DXBC", 4) == 0) {
            (*shader)->SetPrivateData(
                kEdpeDxbcDigestGuid, 16u, static_cast<const uint8_t*>(bytecode) + 4);
        }
        if (EdpeIsLoadingHoloPs(bytecode, size)) {
            const uint8_t tag = 1u;
            (*shader)->SetPrivateData(kEdpeLoadingHoloPsGuid, sizeof(tag), &tag);
        }
        const auto hash = EdpeShaderHash(bytecode, size);
        // HUD classification keys on the shader the game asked for; bytecode/digest tags stay the real ones.
        const std::uint64_t tagHash = t_game_pixel_shader_hash ? t_game_pixel_shader_hash : hash;
        (*shader)->SetPrivateData(kEdpeShaderHashGuid, sizeof(tagHash), &tagHash);
        if (size <= 65536) {
            (*shader)->SetPrivateData(kEdpePixelBytecodeGuid, static_cast<UINT>(size), bytecode);
            const uint8_t frostedBackdrop = edpe::isFrostedBackdropPixelShader(bytecode, size) ? 1u : 0u;
            (*shader)->SetPrivateData(kEdpePsFrostedBackdropGuid, sizeof(frostedBackdrop), &frostedBackdrop);
        }
    }
    return result;
}

void hookWrapperPixelShaderCreation(ID3D11Device* wrapper) {
    if (!wrapper) return;
    void** table = *reinterpret_cast<void***>(wrapper);
    if (!table) return;
    constexpr size_t pixel_slot = 15;

    std::lock_guard lock(s_device_vtable_mutex);
    auto forward = reinterpret_cast<CreatePixelShaderFn>(table[pixel_slot]);
    if (!forward || forward == &wrapperCreatePixelShader || forward == &observedCreatePixelShader) {
        return;
    }

    WrapperPsVTableEntry* entry = nullptr;
    const size_t curCount = s_wrapper_ps_vtable_count.load(std::memory_order_acquire);
    for (size_t i = 0; i < curCount; ++i) {
        if (s_wrapper_ps_vtables[i].vtable == table) {
            entry = &s_wrapper_ps_vtables[i];
            break;
        }
    }
    bool isNewEntry = false;
    if (!entry) {
        if (curCount >= kMaxDeviceVTables) {
            EdpeLog(L"EDPE: wrapper PS vtable table full; skipping additional wrapper hook");
            return;
        }
        entry = &s_wrapper_ps_vtables[curCount];
        entry->vtable = table;
        isNewEntry = true;
    }
    if (!entry->create_pixel_shader.load(std::memory_order_relaxed)) {
        entry->create_pixel_shader.store(forward, std::memory_order_release);
    }
    if (isNewEntry) {
        s_wrapper_ps_vtable_count.store(curCount + 1, std::memory_order_release);
    }

    DWORD old_protection = 0;
    if (!VirtualProtect(table + pixel_slot, sizeof(void*), PAGE_READWRITE, &old_protection)) return;
    InterlockedCompareExchangePointer(
        reinterpret_cast<PVOID volatile*>(table + pixel_slot),
        reinterpret_cast<void*>(&wrapperCreatePixelShader),
        reinterpret_cast<void*>(forward));
    DWORD ignored = 0;
    VirtualProtect(table + pixel_slot, sizeof(void*), old_protection, &ignored);
}

HRESULT STDMETHODCALLTYPE observedCreateSamplerState(ID3D11Device* device,
    const D3D11_SAMPLER_DESC* desc, ID3D11SamplerState** sampler) {
    const auto* entry = findDeviceVTableEntry(device);
    const auto forward = entry ? entry->create_sampler_state.load(std::memory_order_acquire) : nullptr;
    if (!desc || edpe::SamplerBiasManager::isCreatingInternalVariant()) {
        return forward ? forward(device, desc, sampler) : E_FAIL;
    }

    static std::set<std::tuple<UINT, int, int, int>> s_seen_samplers;
    static std::mutex s_sampler_mutex;
    {
        const auto key = std::make_tuple(
            static_cast<UINT>(desc->Filter),
            static_cast<int>(std::lround(desc->MipLODBias * 100.0f)),
            static_cast<int>(std::lround(desc->MinLOD * 100.0f)),
            static_cast<int>(std::lround(std::min(desc->MaxLOD, 1000.0f) * 100.0f)));
        std::lock_guard<std::mutex> lock(s_sampler_mutex);
        if (s_seen_samplers.size() < 128 && s_seen_samplers.insert(key).second) {
            wchar_t msg[160];
            swprintf_s(msg, L"EDPE: CreateSamplerState filter=%u mipBias=%.2f minLOD=%.2f maxLOD=%.2f",
                desc->Filter, desc->MipLODBias, desc->MinLOD, desc->MaxLOD);
            EdpeLog(msg);
        }
    }

    const HRESULT result = forward ? forward(device, desc, sampler) : E_FAIL;
    if (SUCCEEDED(result) && sampler && *sampler) {
        edpe::SamplerBiasManager::instance().registerSampler(device, *desc, *sampler);
    }
    return result;
}

HRESULT STDMETHODCALLTYPE observedCreateDeferredContext(ID3D11Device* device,
    UINT ContextFlags, ID3D11DeviceContext** ppDeferredContext) {
    const auto* entry = findDeviceVTableEntry(device);
    auto forward = entry ? entry->create_deferred_context.load(std::memory_order_acquire) : nullptr;
    const HRESULT result = forward ? forward(device, ContextFlags, ppDeferredContext) : E_FAIL;
    if (SUCCEEDED(result) && ppDeferredContext && *ppDeferredContext) {
        ContextCensusHookDeferredContext(*ppDeferredContext);
    }
    return result;
}

std::mutex s_device_track_mutex;
// Non-owning identity pointers (never AddRef/Release during DLL_PROCESS_DETACH).
std::atomic<ID3D11Device*> s_primary_device{nullptr};
std::atomic<ID3D11DeviceContext*> s_primary_context{nullptr};
LUID s_primary_luid{};
bool s_has_primary_device = false;
std::atomic<unsigned> s_device_create_call_count{0};

HMODULE resolveRealSystemD3D11() {
    static HMODULE s_system_d3d11 = nullptr;
    if (s_system_d3d11) return s_system_d3d11;
    HMODULE raw = LoadSystemDll(L"d3d11.dll");
    HMODULE chosen = chooseSystemD3D11(raw);
    if (chosen && chosen != raw) {
        wchar_t rawPath[MAX_PATH]{};
        wchar_t chosenPath[MAX_PATH]{};
        GetModuleFileNameW(raw, rawPath, MAX_PATH);
        GetModuleFileNameW(chosen, chosenPath, MAX_PATH);
        wchar_t msg[512];
        swprintf_s(msg, L"EDPE: bypassed redirected d3d11 module (%ls -> %ls)", rawPath, chosenPath);
        EdpeLog(msg);
    }
    s_system_d3d11 = chosen ? chosen : raw;
    return s_system_d3d11;
}

void logDeviceCreationCall(const wchar_t* apiName, IDXGIAdapter* adapter, D3D_DRIVER_TYPE driverType,
    UINT flags, const D3D_FEATURE_LEVEL* featureLevels, UINT featureLevelCount, UINT sdkVersion) {
    const unsigned callNum = ++s_device_create_call_count;
    std::wstring adapterDesc = L"null";
    LUID adpLuid{};
    if (adapter) {
        DXGI_ADAPTER_DESC desc{};
        if (SUCCEEDED(adapter->GetDesc(&desc))) {
            adapterDesc = desc.Description;
            adpLuid = desc.AdapterLuid;
        } else {
            adapterDesc = L"valid-adapter-no-desc";
        }
    }
    std::wstring flStr;
    if (featureLevels && featureLevelCount > 0) {
        for (UINT i = 0; i < featureLevelCount; ++i) {
            wchar_t hex[16];
            swprintf_s(hex, L"0x%X ", static_cast<unsigned>(featureLevels[i]));
            flStr += hex;
        }
    } else {
        flStr = L"[default]";
    }

    void* stack[8]{};
    USHORT frames = CaptureStackBackTrace(1, 8, stack, nullptr);
    std::wstring stackStr;
    for (USHORT i = 0; i < frames; ++i) {
        wchar_t frameHex[24];
        swprintf_s(frameHex, L"%p ", stack[i]);
        stackStr += frameHex;
    }

    wchar_t msg[512];
    swprintf_s(msg,
        L"EDPE: [DeviceCreate #%u] %ls: adapter=%p (\"%ls\" luid=%08x:%08x) driverType=%d flags=0x%X sdk=0x%X featureLevels=[%ls] thread=%u stack=[%ls]",
        callNum, apiName, adapter, adapterDesc.c_str(), adpLuid.HighPart, adpLuid.LowPart,
        static_cast<int>(driverType), flags, sdkVersion, flStr.c_str(), GetCurrentThreadId(), stackStr.c_str());
    EdpeLog(msg);
}

bool armShaderProbe() {
    wchar_t path[MAX_PATH];
    const DWORD length = GetModuleFileNameW(nullptr, path, MAX_PATH);
    if (!length || length >= MAX_PATH) return false;
    wchar_t* name = wcsrchr(path, L'\\');
    if (!name) return false;
    const size_t prefix = name + 1 - path;
    if (prefix + sizeof(L"edpe_shader_probe.once") / sizeof(wchar_t) > MAX_PATH) return false;
    wcscpy_s(name + 1, MAX_PATH - prefix, L"edpe_shader_probe.once");
    return DeleteFileW(path) != 0;
}
}

ID3D11Device* GetPrimaryD3D11Device() {
    return s_primary_device.load(std::memory_order_acquire);
}

void SetPrimaryD3D11Device(ID3D11Device* device, ID3D11DeviceContext* context) {
    if (!device) return;
    if (device == s_primary_device.load(std::memory_order_acquire) &&
        (!context || context == s_primary_context.load(std::memory_order_acquire))) {
        return;
    }
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> immContext;
    if (context) {
        immContext = context;
    } else {
        device->GetImmediateContext(&immContext);
    }
    std::lock_guard lock(s_device_track_mutex);
    s_primary_device.store(device, std::memory_order_release);
    if (immContext) {
        s_primary_context.store(immContext.Get(), std::memory_order_release);
    }
    s_has_primary_device = true;
}

void ResetPrimaryD3D11Device() {
    std::lock_guard lock(s_device_track_mutex);
    s_primary_device.store(nullptr, std::memory_order_release);
    s_primary_context.store(nullptr, std::memory_order_release);
    s_primary_luid = {};
    s_has_primary_device = false;
}

void hookShaderCreation(ID3D11Device* device) {
    if (!device) return;
    HMODULE self = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
            GET_MODULE_HANDLE_EX_FLAG_PIN,
            reinterpret_cast<LPCWSTR>(&observedCreateVertexShader), &self)) {
        EdpeLog(L"EDPE: shader signatures unavailable (proxy lifetime cannot be pinned)");
        return;
    }
    const auto real = unwrapD3D11Device(device);
    if (real.Get() != device) {
        hookWrapperPixelShaderCreation(device);
        device = real.Get();
    }
    void** table = *reinterpret_cast<void***>(device);
    if (!table) return;
    if (!retain_vertex_bytecode.load(std::memory_order_relaxed) && armShaderProbe()) {
        retain_vertex_bytecode.store(true, std::memory_order_relaxed);
    }

    std::lock_guard lock(s_device_vtable_mutex);
    DeviceVTableEntry* entry = nullptr;
    const size_t curCount = s_device_vtable_count.load(std::memory_order_acquire);
    for (size_t i = 0; i < curCount; ++i) {
        if (s_device_vtables[i].vtable == table) {
            entry = &s_device_vtables[i];
            break;
        }
    }
    bool isNewEntry = false;
    if (!entry) {
        if (curCount >= kMaxDeviceVTables) {
            EdpeLog(L"EDPE: device vtable table full; skipping additional device hook");
            return;
        }
        entry = &s_device_vtables[curCount];
        entry->vtable = table;
        isNewEntry = true;
    }

    constexpr size_t buffer_slot = 3;
    constexpr size_t tex2d_slot = 5;
    constexpr size_t slot = 12;
    constexpr size_t pixel_slot = 15;
    constexpr size_t sampler_slot = 23;
    constexpr size_t deferred_slot = 27;

    auto buffer_forward = reinterpret_cast<CreateBufferFn>(table[buffer_slot]);
    auto tex2d_forward = reinterpret_cast<CreateTexture2DFn>(table[tex2d_slot]);
    auto vs_forward = reinterpret_cast<CreateVertexShaderFn>(table[slot]);
    auto pixel_forward = reinterpret_cast<CreatePixelShaderFn>(table[pixel_slot]);
    auto sampler_forward = reinterpret_cast<CreateSamplerStateFn>(table[sampler_slot]);
    auto deferred_forward = reinterpret_cast<CreateDeferredContextFn>(table[deferred_slot]);

    // Store original pointers and publish entry BEFORE patching any vtable slot so
    // concurrent threads entering observedCreate* immediately resolve this vtable.
    if (buffer_forward && buffer_forward != &observedCreateBuffer &&
        !entry->create_buffer.load(std::memory_order_relaxed)) {
        entry->create_buffer.store(buffer_forward, std::memory_order_release);
    }
    if (tex2d_forward && tex2d_forward != &observedCreateTexture2D &&
        !entry->create_texture2d.load(std::memory_order_relaxed)) {
        entry->create_texture2d.store(tex2d_forward, std::memory_order_release);
    }
    if (vs_forward && vs_forward != &observedCreateVertexShader &&
        !entry->create_vertex_shader.load(std::memory_order_relaxed)) {
        entry->create_vertex_shader.store(vs_forward, std::memory_order_release);
    }
    if (pixel_forward && pixel_forward != &observedCreatePixelShader &&
        !entry->create_pixel_shader.load(std::memory_order_relaxed)) {
        entry->create_pixel_shader.store(pixel_forward, std::memory_order_release);
    }
    if (sampler_forward && sampler_forward != &observedCreateSamplerState &&
        !entry->create_sampler_state.load(std::memory_order_relaxed)) {
        entry->create_sampler_state.store(sampler_forward, std::memory_order_release);
    }
    if (deferred_forward && deferred_forward != &observedCreateDeferredContext &&
        !entry->create_deferred_context.load(std::memory_order_relaxed)) {
        entry->create_deferred_context.store(deferred_forward, std::memory_order_release);
    }
    if (isNewEntry) {
        s_device_vtable_count.store(curCount + 1, std::memory_order_release);
    }

    auto patchSlot = [&](size_t sIdx, void* hookFn, void* expectedOrig) -> bool {
        if (!expectedOrig || expectedOrig == hookFn) {
            return expectedOrig == hookFn;
        }
        DWORD old_prot = 0;
        if (!VirtualProtect(table + sIdx, sizeof(void*), PAGE_READWRITE, &old_prot)) {
            return false;
        }
        void* replaced = InterlockedCompareExchangePointer(
            reinterpret_cast<PVOID volatile*>(table + sIdx), hookFn, expectedOrig);
        DWORD ignored = 0;
        VirtualProtect(table + sIdx, sizeof(void*), old_prot, &ignored);
        return (replaced == expectedOrig);
    };

    if (!vs_forward || vs_forward == &observedCreateVertexShader) {
        if (deferred_forward && deferred_forward != &observedCreateDeferredContext) {
            patchSlot(deferred_slot, reinterpret_cast<void*>(&observedCreateDeferredContext),
                      reinterpret_cast<void*>(deferred_forward));
        }
        return;
    }

    if (patchSlot(slot, reinterpret_cast<void*>(&observedCreateVertexShader), reinterpret_cast<void*>(vs_forward))) {
        if (!hooked_device_table.load(std::memory_order_relaxed)) {
            hooked_device_table.store(table, std::memory_order_release);
        }
        const bool pixel_hooked = patchSlot(
            pixel_slot, reinterpret_cast<void*>(&observedCreatePixelShader), reinterpret_cast<void*>(pixel_forward));
        const bool sampler_hooked = patchSlot(
            sampler_slot, reinterpret_cast<void*>(&observedCreateSamplerState), reinterpret_cast<void*>(sampler_forward));
        if (sampler_hooked) {
            edpe::SamplerBiasManager::instance().setOriginalCreateSampler(&invokeOriginalCreateSamplerState);
        }
        const bool deferred_hooked = patchSlot(
            deferred_slot, reinterpret_cast<void*>(&observedCreateDeferredContext), reinterpret_cast<void*>(deferred_forward));
        const bool buffer_hooked = patchSlot(
            buffer_slot, reinterpret_cast<void*>(&observedCreateBuffer), reinterpret_cast<void*>(buffer_forward));
        const bool tex2d_hooked = patchSlot(
            tex2d_slot, reinterpret_cast<void*>(&observedCreateTexture2D), reinterpret_cast<void*>(tex2d_forward));

        EdpeLog(deferred_hooked
            ? L"EDPE: deferred context hook available"
            : L"EDPE: deferred context hook unavailable");
        EdpeLog(pixel_hooked
            ? L"EDPE: vertex/pixel shader signatures available"
            : L"EDPE: vertex shader signatures available; pixel shader hook unavailable");
        ContextCensusSetResourceCreateHooksActive(buffer_hooked && tex2d_hooked);
        EdpeLog(sampler_hooked
            ? L"EDPE: sampler state hook available"
            : L"EDPE: sampler state hook unavailable");
        if (retain_vertex_bytecode.load(std::memory_order_relaxed)) {
            EdpeLog(L"EDPE: one-run vertex shader bytecode probe armed");
        }
    } else {
        EdpeLog(L"EDPE: vertex shader bytecode probe unavailable (slot changed)");
    }
}

void processDeviceCreated(ID3D11Device* device, ID3D11DeviceContext* context, UINT flags, D3D_FEATURE_LEVEL featureLevel) {
    if (!device) return;
    const auto real = unwrapD3D11Device(device);
    if (real.Get() != device) {
        static std::atomic<bool> s_logged_unwrap{false};
        if (!s_logged_unwrap.exchange(true, std::memory_order_acq_rel)) {
            wchar_t unwrapMsg[160]{};
            swprintf_s(unwrapMsg,
                L"EDPE: unwrapped chained D3D11 device wrapper=%p -> real=%p",
                device, real.Get());
            EdpeLog(unwrapMsg);
        }
        hookShaderCreation(device);
        device = real.Get();
        context = nullptr; // caller's context is the wrapper's; hook the real immediate context
    }

    Microsoft::WRL::ComPtr<ID3D11DeviceContext> immContext;
    if (context) {
        immContext = context;
    } else {
        device->GetImmediateContext(&immContext);
    }

    if (ContextCensusIsDeviceRegistered(device)) {
        hookShaderCreation(device);
        if (immContext) ContextCensusHookContext(immContext.Get());
        return;
    }

    bool isPrimary = false;
    ID3D11Device* primaryPtr = nullptr;
    {
        std::lock_guard lock(s_device_track_mutex);
        if (!s_has_primary_device) {
            s_primary_device.store(device, std::memory_order_release);
            s_primary_context.store(immContext.Get(), std::memory_order_release);
            s_has_primary_device = true;
            isPrimary = true;
            primaryPtr = device;
        } else {
            primaryPtr = s_primary_device.load(std::memory_order_acquire);
            isPrimary = (device == primaryPtr);
        }
    }

    std::wstring adapterName = L"Unknown";
    LUID adapterLuid{};
    Microsoft::WRL::ComPtr<IDXGIDevice> dxgiDevice;
    if (SUCCEEDED(device->QueryInterface(__uuidof(IDXGIDevice), reinterpret_cast<void**>(dxgiDevice.GetAddressOf()))) && dxgiDevice) {
        Microsoft::WRL::ComPtr<IDXGIAdapter> dxgiAdapter;
        if (SUCCEEDED(dxgiDevice->GetAdapter(&dxgiAdapter)) && dxgiAdapter) {
            DXGI_ADAPTER_DESC aDesc{};
            if (SUCCEEDED(dxgiAdapter->GetDesc(&aDesc))) {
                adapterName = aDesc.Description;
                adapterLuid = aDesc.AdapterLuid;
            }
        }
    }

    const D3D_FEATURE_LEVEL fl = (featureLevel != 0) ? featureLevel : device->GetFeatureLevel();
    const UINT devFlags = (flags != 0) ? flags : device->GetCreationFlags();

    if (isPrimary) {
        {
            std::lock_guard lock(s_device_track_mutex);
            s_primary_luid = adapterLuid;
        }
        wchar_t message[384];
        swprintf_s(message,
            L"EDPE: D3D11 device created device=%p context=%p adapter=\"%ls\" luid=%08x:%08x featureLevel=0x%04X flags=0x%X thread=%u",
            device, immContext.Get(), adapterName.c_str(),
            adapterLuid.HighPart, adapterLuid.LowPart,
            static_cast<unsigned>(fl), devFlags, GetCurrentThreadId());
        EdpeLog(message);
        EdpeLog(L"EDPE: registered primary D3D11 device");
    } else {
        static std::atomic<uint32_t> s_extra_device_logs{0};
        const uint32_t extra = s_extra_device_logs.fetch_add(1, std::memory_order_relaxed) + 1;
        if (extra <= 4) {
            HMODULE selfMod = nullptr;
            GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                reinterpret_cast<LPCWSTR>(&processDeviceCreated), &selfMod);
            void* stack[8]{};
            const USHORT frames = CaptureStackBackTrace(1, 8, stack, nullptr);
            std::wstring stackStr;
            std::wstring callerMod = L"unknown";
            for (USHORT i = 0; i < frames; ++i) {
                wchar_t frameHex[24];
                swprintf_s(frameHex, L"%p ", stack[i]);
                stackStr += frameHex;
                if (callerMod == L"unknown" && stack[i]) {
                    HMODULE mod = nullptr;
                    if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                            GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCWSTR>(stack[i]), &mod) && mod && mod != selfMod) {
                        wchar_t modPath[MAX_PATH]{};
                        if (GetModuleFileNameW(mod, modPath, MAX_PATH) > 0) {
                            const wchar_t* base = wcsrchr(modPath, L'\\');
                            callerMod = base ? (base + 1) : modPath;
                        }
                    }
                }
            }
            wchar_t extraMsg[512];
            swprintf_s(extraMsg,
                L"EDPE: secondary D3D11 device #%u registered (device=%p, context=%p, primary=%p, adapter=\"%ls\" luid=%08x:%08x, featureLevel=0x%04X, flags=0x%X, caller=%ls, stack=[%ls])",
                extra, device, immContext.Get(), primaryPtr, adapterName.c_str(),
                adapterLuid.HighPart, adapterLuid.LowPart,
                static_cast<unsigned>(fl), devFlags, callerMod.c_str(), stackStr.c_str());
            EdpeLog(extraMsg);
            if (_wcsicmp(callerMod.c_str(), L"NvPresent64.dll") == 0) {
                ContextCensusMarkSmoothMotionDevice(device, immContext.Get());
                if (!s_smooth_motion_detected.exchange(true, std::memory_order_acq_rel)) {
                    EdpeLog(L"EDPE: WARNING: NVIDIA Smooth Motion (NvPresent64.dll) secondary device detected; anchoring temporal pass on scene device and bypassing cross-device KeyedMutex bridge");
                }
            }
        } else if (GetModuleHandleW(L"NvPresent64.dll") != nullptr) {
            ContextCensusMarkSmoothMotionDevice(device, immContext.Get());
            if (!s_smooth_motion_detected.exchange(true, std::memory_order_acq_rel)) {
                EdpeLog(L"EDPE: WARNING: NVIDIA Smooth Motion (NvPresent64.dll) secondary device detected; anchoring temporal pass on scene device and bypassing cross-device KeyedMutex bridge");
            }
        }
    }

    if (ContextCensusIsSmoothMotionDevice(device)) {
        return;
    }

    hookShaderCreation(device);
    ContextCensusRegisterDevice(device, immContext.Get());
    if (immContext) {
        ContextCensusHookContext(immContext.Get());
    }
}

namespace {
std::atomic<void*> s_orig_d3d11_iat{nullptr};
std::atomic<void*> s_orig_d3d11_sc_iat{nullptr};

bool isModuleSystemD3D11(HMODULE mod) {
    if (!mod) return false;
    wchar_t sysDir[MAX_PATH]{};
    const UINT sysLen = GetSystemDirectoryW(sysDir, MAX_PATH);
    wchar_t modPath[MAX_PATH]{};
    const DWORD modLen = GetModuleFileNameW(mod, modPath, MAX_PATH);
    if (sysLen == 0 || modLen == 0 || modLen >= MAX_PATH) return false;
    return edpe::mod_compat::isPathUnderDirectory(
        SystemDllWideToUtf8(std::wstring(modPath, modLen)),
        SystemDllWideToUtf8(std::wstring(sysDir, sysLen)));
}

template <typename Fn>
Fn resolveCooperativeD3D11CreateProc(const char* procName,
                                     void* origIatPtr,
                                     const void* selfFnPtr,
                                     std::wstring* outTargetPath) {
    if (outTargetPath) outTargetPath->clear();
    const std::wstring& cfgVal = edpe::Config::instance().chainD3D11Dll;
    std::string customUtf8;
    const auto mode = edpe::mod_compat::parseChainD3D11Setting(SystemDllWideToUtf8(cfgVal), &customUtf8);
    if (mode == edpe::mod_compat::ChainD3D11Mode::Off) {
        return nullptr;
    }

    HMODULE selfMod = nullptr;
    GetModuleHandleExW(
        GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
        reinterpret_cast<LPCWSTR>(&resolveRealSystemD3D11), &selfMod);

    if (mode == edpe::mod_compat::ChainD3D11Mode::CustomPath && !customUtf8.empty()) {
        static std::wstring s_cachedCustomPath;
        static HMODULE s_cachedCustomMod = [&]() -> HMODULE {
            std::wstring resolvedPath;
            HMODULE mod = LoadChainedOrSystemDll(L"d3d11.dll", cfgVal.c_str(), &resolvedPath);
            if (mod && !resolvedPath.empty()) {
                s_cachedCustomPath = std::move(resolvedPath);
                return mod;
            }
            return nullptr;
        }();
        if (s_cachedCustomMod && !s_cachedCustomPath.empty()) {
            if (auto fn = reinterpret_cast<Fn>(GetProcAddress(s_cachedCustomMod, procName))) {
                if (outTargetPath) *outTargetPath = s_cachedCustomPath;
                return fn;
            }
        }
        return nullptr;
    }

    // Auto mode: forward to saved IAT pointer only if it belongs to a local non-System32,
    // non-RenderDoc, non-EDPE d3d11.dll (e.g. EDHM / 3Dmigoto).
    if (!origIatPtr || origIatPtr == selfFnPtr) {
        return nullptr;
    }
    if (IsAddressInRenderDocModule(origIatPtr)) {
        return nullptr;
    }
    HMODULE ownerMod = nullptr;
    if (!GetModuleHandleExW(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            static_cast<LPCWSTR>(origIatPtr), &ownerMod) || !ownerMod) {
        return nullptr;
    }
    if (ownerMod == selfMod || isModuleSystemD3D11(ownerMod)) {
        return nullptr;
    }
    wchar_t modPath[MAX_PATH]{};
    const DWORD modLen = GetModuleFileNameW(ownerMod, modPath, MAX_PATH);
    if (modLen > 0 && modLen < MAX_PATH && outTargetPath) {
        outTargetPath->assign(modPath, modLen);
    }
    return reinterpret_cast<Fn>(origIatPtr);
}
} // namespace

namespace edpe {
bool isSmoothMotionDetected() {
    static const bool s_nvPresent = (GetModuleHandleW(L"NvPresent64.dll") != nullptr);
    return s_smooth_motion_detected.load(std::memory_order_relaxed) || s_nvPresent;
}
void installD3D11Hooks() {
    if (!edpe::isRunningInEliteProcess()) return;
    static std::atomic<bool> s_installed{false};
    if (s_installed.exchange(true)) return;

    HMODULE gameExe = GetModuleHandleW(nullptr);
    if (!gameExe) return;

    HMODULE selfMod = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
        GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
        reinterpret_cast<LPCWSTR>(&installD3D11Hooks), &selfMod);

    void* origD3d11 = nullptr;
    if (patchIatEntry(gameExe, "d3d11.dll", "D3D11CreateDevice",
            reinterpret_cast<void*>(&EdpeD3D11CreateDevice), &origD3d11)) {
        s_orig_d3d11_iat.store(origD3d11, std::memory_order_release);
        EdpeLog(L"EDPE: D3D11CreateDevice IAT hook installed in main executable");
    }
    void* origD3d11Sc = nullptr;
    if (patchIatEntry(gameExe, "d3d11.dll", "D3D11CreateDeviceAndSwapChain",
            reinterpret_cast<void*>(&EdpeD3D11CreateDeviceAndSwapChain), &origD3d11Sc)) {
        s_orig_d3d11_sc_iat.store(origD3d11Sc, std::memory_order_release);
        EdpeLog(L"EDPE: D3D11CreateDeviceAndSwapChain IAT hook installed in main executable");
    }

    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32, GetCurrentProcessId());
    if (snap != INVALID_HANDLE_VALUE) {
        MODULEENTRY32W me{};
        me.dwSize = sizeof(me);
        if (Module32FirstW(snap, &me)) {
            do {
                if (!me.hModule || me.hModule == gameExe || me.hModule == selfMod) continue;
                if (_wcsicmp(me.szModule, L"d3d11.dll") == 0 ||
                    _wcsicmp(me.szModule, L"dxgi.dll") == 0 ||
                    _wcsicmp(me.szModule, L"ntdll.dll") == 0 ||
                    _wcsicmp(me.szModule, L"kernel32.dll") == 0 ||
                    _wcsicmp(me.szModule, L"kernelbase.dll") == 0 ||
                    _wcsicmp(me.szModule, L"renderdoc.dll") == 0 ||
                    _wcsicmp(me.szModule, L"renderdocshim64.dll") == 0) {
                    continue;
                }
                void* origDev = nullptr;
                if (patchIatEntry(me.hModule, "d3d11.dll", "D3D11CreateDevice",
                        reinterpret_cast<void*>(&EdpeD3D11CreateDevice), &origDev)) {
                    wchar_t msg[256];
                    swprintf_s(msg, L"EDPE: D3D11CreateDevice IAT hook installed in module %ls", me.szModule);
                    EdpeLog(msg);
                }
                void* origSc = nullptr;
                if (patchIatEntry(me.hModule, "d3d11.dll", "D3D11CreateDeviceAndSwapChain",
                        reinterpret_cast<void*>(&EdpeD3D11CreateDeviceAndSwapChain), &origSc)) {
                    wchar_t msg[256];
                    swprintf_s(msg, L"EDPE: D3D11CreateDeviceAndSwapChain IAT hook installed in module %ls", me.szModule);
                    EdpeLog(msg);
                }
            } while (Module32NextW(snap, &me));
        }
        CloseHandle(snap);
    }
}
}

namespace {
thread_local int t_d3d11CreateDepth = 0;

struct ScopedD3D11Depth {
    int& depth;
    explicit ScopedD3D11Depth(int& d) : depth(d) { ++depth; }
    ~ScopedD3D11Depth() { --depth; }
};

bool isReShadePresentForFeatureLevelCap() {
    const auto snap = edpe::mod_compat::getSnapshot();
    if (snap.dxgiChained || snap.reShadeDetected) {
        return true;
    }
    return GetModuleHandleW(L"reshade.dll") != nullptr ||
           GetModuleHandleW(L"ReShade64.dll") != nullptr ||
           GetModuleHandleW(L"dxgi_reshade.dll") != nullptr ||
           GetModuleHandleW(L"d3d11_reshade.dll") != nullptr;
}

void prepareD3D11FeatureLevelsForReShade(const D3D_FEATURE_LEVEL*& levels,
                                         UINT& count,
                                         std::vector<D3D_FEATURE_LEVEL>& storage) {
    if (!levels || count == 0 || !isReShadePresentForFeatureLevelCap()) {
        return;
    }
    std::vector<uint32_t> req(count);
    for (UINT i = 0; i < count; ++i) {
        req[i] = static_cast<uint32_t>(levels[i]);
    }
    std::vector<uint32_t> capped;
    if (!edpe::mod_compat::capD3D11FeatureLevelsForReShade(req.data(), req.size(), true, capped)) {
        return;
    }
    storage.resize(capped.size());
    for (size_t i = 0; i < capped.size(); ++i) {
        storage[i] = static_cast<D3D_FEATURE_LEVEL>(capped[i]);
    }
    levels = storage.data();
    count = static_cast<UINT>(storage.size());
    static std::atomic<bool> s_logged_fl_cap{false};
    if (!s_logged_fl_cap.exchange(true, std::memory_order_acq_rel)) {
        EdpeLog(L"EDPE: capped D3D11 feature level from 12_0 to 11_1 for ReShade D3D11/D3D12 shader cache isolation");
    }
}

template <typename Fn>
Fn resolveD3D11CreateProc(HMODULE systemD3D11, const char* name, bool bypassHooks) {
    if (bypassHooks) {
        if (void* raw = ResolvePeExportRaw(systemD3D11, name)) {
            return reinterpret_cast<Fn>(raw);
        }
    }
    return reinterpret_cast<Fn>(GetProcAddress(systemD3D11, name));
}
} // namespace

extern "C" HRESULT WINAPI EdpeD3D11CreateDevice(
    IDXGIAdapter* adapter,
    D3D_DRIVER_TYPE driver_type,
    HMODULE software,
    UINT flags,
    const D3D_FEATURE_LEVEL* feature_levels,
    UINT feature_level_count,
    UINT sdk_version,
    ID3D11Device** device,
    D3D_FEATURE_LEVEL* feature_level,
    ID3D11DeviceContext** context) {
    const bool fromRenderDoc = (t_d3d11CreateDepth > 0) || IsAddressInRenderDocModule(_ReturnAddress());
    if (t_d3d11CreateDepth == 0) {
        syncConfigOnce();
    }
    const HMODULE system_d3d11 = resolveRealSystemD3D11();
    if (!system_d3d11) return HRESULT_FROM_WIN32(GetLastError());

    const auto create_device = resolveD3D11CreateProc<decltype(&D3D11CreateDevice)>(
        system_d3d11, "D3D11CreateDevice", fromRenderDoc);
    if (!create_device) return HRESULT_FROM_WIN32(ERROR_PROC_NOT_FOUND);

    if (fromRenderDoc) {
        ScopedD3D11Depth guard(t_d3d11CreateDepth);
        return create_device(adapter, driver_type, software, flags,
            feature_levels, feature_level_count, sdk_version, device, feature_level, context);
    }

    std::vector<D3D_FEATURE_LEVEL> cappedFeatureLevels;
    prepareD3D11FeatureLevelsForReShade(feature_levels, feature_level_count, cappedFeatureLevels);

    logDeviceCreationCall(L"D3D11CreateDevice", adapter, driver_type, flags,
        feature_levels, feature_level_count, sdk_version);

    std::wstring chainedD3d11Path;
    auto active_create_device = create_device;
    bool usedChained = false;
    if (t_d3d11CreateDepth == 0) {
        if (auto chainedFn = resolveCooperativeD3D11CreateProc<decltype(&D3D11CreateDevice)>(
                "D3D11CreateDevice",
                s_orig_d3d11_iat.load(std::memory_order_acquire),
                reinterpret_cast<const void*>(&EdpeD3D11CreateDevice),
                &chainedD3d11Path)) {
            active_create_device = chainedFn;
            usedChained = true;
            static std::atomic<bool> s_logged_chain_dev{false};
            if (!s_logged_chain_dev.exchange(true, std::memory_order_acq_rel)) {
                std::wstring msg = L"EDPE: cooperative D3D11CreateDevice forwarding -> " + chainedD3d11Path;
                EdpeLog(msg.c_str());
            }
        }
    }

    HRESULT result = E_FAIL;
    {
        ScopedD3D11Depth guard(t_d3d11CreateDepth);
        result = active_create_device(adapter, driver_type, software, flags,
            feature_levels, feature_level_count, sdk_version, device, feature_level, context);
        if (usedChained && FAILED(result)) {
            EdpeLog(L"EDPE: chained D3D11CreateDevice failed; falling back to system d3d11.dll");
            edpe::mod_compat::recordD3D11Chain(false, chainedD3d11Path, true);
            result = create_device(adapter, driver_type, software, flags,
                feature_levels, feature_level_count, sdk_version, device, feature_level, context);
        } else if (usedChained && SUCCEEDED(result)) {
            s_d3d11_chained_active.store(true, std::memory_order_release);
            edpe::mod_compat::recordD3D11Chain(true, chainedD3d11Path, false);
        }
    }
    if (SUCCEEDED(result) && device && *device) {
        edpe::setLastD3D11HResult(result);
        edpe::updateCrashGpuInfoFromDevice(*device);
        void** methods = *reinterpret_cast<void***>(*device);
        wchar_t message[160];
        swprintf_s(message, L"EDPE: D3D11 device created device=%p vtable=%p dsvMethod=%p",
            *device, methods, methods[10]);
        EdpeLog(message);
        hookShaderCreation(*device);
        processDeviceCreated(*device, (context && *context) ? *context : nullptr, flags,
            (feature_level && *feature_level) ? *feature_level : static_cast<D3D_FEATURE_LEVEL>(0));
        EnsureRenderDocFactoryHooked();
    } else {
        edpe::setLastD3D11HResult(result);
        EdpeLog(SUCCEEDED(result) ? L"EDPE: D3D11 device created without output"
                                  : L"EDPE: D3D11 device creation failed");
    }
    return result;
}

extern "C" HRESULT WINAPI EdpeD3D11CreateDeviceAndSwapChain(
    IDXGIAdapter* pAdapter,
    D3D_DRIVER_TYPE DriverType,
    HMODULE Software,
    UINT Flags,
    const D3D_FEATURE_LEVEL* pFeatureLevels,
    UINT FeatureLevels,
    UINT SDKVersion,
    const DXGI_SWAP_CHAIN_DESC* pSwapChainDesc,
    IDXGISwapChain** ppSwapChain,
    ID3D11Device** ppDevice,
    D3D_FEATURE_LEVEL* pFeatureLevel,
    ID3D11DeviceContext** ppImmediateContext) {
    const bool fromRenderDoc = (t_d3d11CreateDepth > 0) || IsAddressInRenderDocModule(_ReturnAddress());
    if (t_d3d11CreateDepth == 0) {
        syncConfigOnce();
    }
    const HMODULE system_d3d11 = resolveRealSystemD3D11();
    if (!system_d3d11) return HRESULT_FROM_WIN32(GetLastError());

    const auto create_device_and_swap_chain = resolveD3D11CreateProc<decltype(&D3D11CreateDeviceAndSwapChain)>(
        system_d3d11, "D3D11CreateDeviceAndSwapChain", fromRenderDoc);
    if (!create_device_and_swap_chain) return HRESULT_FROM_WIN32(ERROR_PROC_NOT_FOUND);

    if (fromRenderDoc) {
        ScopedD3D11Depth guard(t_d3d11CreateDepth);
        return create_device_and_swap_chain(pAdapter, DriverType, Software, Flags,
            pFeatureLevels, FeatureLevels, SDKVersion, pSwapChainDesc, ppSwapChain, ppDevice, pFeatureLevel, ppImmediateContext);
    }

    std::vector<D3D_FEATURE_LEVEL> cappedFeatureLevels;
    prepareD3D11FeatureLevelsForReShade(pFeatureLevels, FeatureLevels, cappedFeatureLevels);

    logDeviceCreationCall(L"D3D11CreateDeviceAndSwapChain", pAdapter, DriverType, Flags,
        pFeatureLevels, FeatureLevels, SDKVersion);

    std::wstring chainedD3d11Path;
    auto active_create_sc = create_device_and_swap_chain;
    bool usedChained = false;
    if (t_d3d11CreateDepth == 0) {
        if (auto chainedFn = resolveCooperativeD3D11CreateProc<decltype(&D3D11CreateDeviceAndSwapChain)>(
                "D3D11CreateDeviceAndSwapChain",
                s_orig_d3d11_sc_iat.load(std::memory_order_acquire),
                reinterpret_cast<const void*>(&EdpeD3D11CreateDeviceAndSwapChain),
                &chainedD3d11Path)) {
            active_create_sc = chainedFn;
            usedChained = true;
            static std::atomic<bool> s_logged_chain_sc{false};
            if (!s_logged_chain_sc.exchange(true, std::memory_order_acq_rel)) {
                std::wstring msg = L"EDPE: cooperative D3D11CreateDeviceAndSwapChain forwarding -> " + chainedD3d11Path;
                EdpeLog(msg.c_str());
            }
        }
    }

    HRESULT result = E_FAIL;
    {
        ScopedD3D11Depth guard(t_d3d11CreateDepth);
        result = active_create_sc(pAdapter, DriverType, Software, Flags,
            pFeatureLevels, FeatureLevels, SDKVersion, pSwapChainDesc, ppSwapChain, ppDevice, pFeatureLevel, ppImmediateContext);
        if (usedChained && FAILED(result)) {
            EdpeLog(L"EDPE: chained D3D11CreateDeviceAndSwapChain failed; falling back to system d3d11.dll");
            edpe::mod_compat::recordD3D11Chain(false, chainedD3d11Path, true);
            result = create_device_and_swap_chain(pAdapter, DriverType, Software, Flags,
                pFeatureLevels, FeatureLevels, SDKVersion, pSwapChainDesc, ppSwapChain, ppDevice, pFeatureLevel, ppImmediateContext);
        } else if (usedChained && SUCCEEDED(result)) {
            s_d3d11_chained_active.store(true, std::memory_order_release);
            edpe::mod_compat::recordD3D11Chain(true, chainedD3d11Path, false);
        }
    }
    if (SUCCEEDED(result)) {
        if (ppDevice && *ppDevice) {
            edpe::updateCrashGpuInfoFromDevice(*ppDevice);
            hookShaderCreation(*ppDevice);
            processDeviceCreated(*ppDevice, (ppImmediateContext && *ppImmediateContext) ? *ppImmediateContext : nullptr,
                Flags, (pFeatureLevel && *pFeatureLevel) ? *pFeatureLevel : static_cast<D3D_FEATURE_LEVEL>(0));
        }
        if (ppSwapChain && *ppSwapChain) {
            ObserveDxgiSwapChain(*ppSwapChain);
            wchar_t scMsg[192];
            swprintf_s(scMsg, L"EDPE: swapchain created swapchain=%p device=%p",
                static_cast<void*>(*ppSwapChain), static_cast<void*>(ppDevice ? *ppDevice : nullptr));
            EdpeLog(scMsg);
        }
        EnsureRenderDocFactoryHooked();
    } else {
        EdpeLog(L"EDPE: D3D11CreateDeviceAndSwapChain failed");
    }
    return result;
}
