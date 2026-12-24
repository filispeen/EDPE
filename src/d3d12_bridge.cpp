// CLSID_D3D12SDKConfiguration is defined here so test targets that do not link dxguid.lib resolve it
// (DEFINE_GUID is selectany under MSVC, so duplicate definitions are harmless).
#ifndef INITGUID
#define INITGUID
#endif
#include "d3d12_bridge.h"

#include "log.h"
#include "renderdoc_support.h"
#include "system_dll.h"

#ifdef EDPE_TEST_EXPORTS
#include "debug_dred.h"  // DRED enable/register/unregister wrappers (no-ops when [Test] Dred=0)
#endif

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <filesystem>
#include <mutex>
#include <string>
#include <vector>

namespace edpe {

struct SharedD3D12Device {
    uint64_t id = 0;
    ID3D11Device* d3d11Key = nullptr; // Non-owning key; valid while any bridge holds device11_5_
    LUID adapterLuid{};
    Microsoft::WRL::ComPtr<ID3D12DeviceFactory> deviceFactory; // keeps the Agility runtime alive
    Microsoft::WRL::ComPtr<ID3D12Device> device12;
    bool usingAgilitySdk = false;
    bool agilityAttempted = false;

    ~SharedD3D12Device() {
        // ID3D12SDKConfiguration1::FreeUnusedSDKs() is deliberately not called here (known d3d12.dll crash
        // on subsequent ID3D12DeviceFactory::CreateDevice calls). Release device before factory.
#ifdef EDPE_TEST_EXPORTS
        // Unconditional: must run even when [Test] Dred is now off, or the raw device pointer stays
        // in the tracked list and a later re-enable polls it after free.
        if (device12) {
            EdpeDredUnregister(device12.Get());
        }
#endif
        device12.Reset();
        deviceFactory.Reset();
    }
};

namespace {

std::mutex& sharedDeviceRegistryMutex() {
    static std::mutex m;
    return m;
}

std::atomic<uint64_t>& nextSharedDeviceIdCounter() {
    static std::atomic<uint64_t> counter{1};
    return counter;
}

std::vector<std::weak_ptr<SharedD3D12Device>>& sharedDeviceRegistry() {
    static std::vector<std::weak_ptr<SharedD3D12Device>> reg;
    return reg;
}

bool sameLuid(LUID a, LUID b) {
    return a.LowPart == b.LowPart && a.HighPart == b.HighPart;
}

// Agility SDK version requested when the D3D12SDKVersion export cannot be read from the staged D3D12Core.dll
// (Microsoft.Direct3D.D3D12 1.616.1).
constexpr UINT kDefaultAgilitySdkVersion = 616;

// Reads the version the staged D3D12Core.dll declares through its D3D12SDKVersion export, so the requested version
// always matches the file. Returns kDefaultAgilitySdkVersion if the file cannot be loaded or has no such export.
UINT readAgilitySdkVersion(const wchar_t* dir) {
    std::wstring path(dir);
    if (path.back() != L'\\' && path.back() != L'/') path += L'\\';
    path += L"D3D12Core.dll";
    HMODULE core = LoadLibraryExW(path.c_str(), nullptr,
                                  LOAD_LIBRARY_SEARCH_DEFAULT_DIRS | LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR);
    if (!core) {
        EdpeLog((L"EDPE D3D12Bridge: could not load D3D12Core.dll to read its SDK version; requesting " + std::to_wstring(kDefaultAgilitySdkVersion)).c_str());
        return kDefaultAgilitySdkVersion;
    }
    UINT version = kDefaultAgilitySdkVersion;
    if (const auto* exported = reinterpret_cast<const UINT*>(GetProcAddress(core, "D3D12SDKVersion"))) {
        version = *exported;
    } else {
        EdpeLog((L"EDPE D3D12Bridge: D3D12Core.dll has no D3D12SDKVersion export; requesting " + std::to_wstring(kDefaultAgilitySdkVersion)).c_str());
    }
    FreeLibrary(core);
    return version;
}

// UTF-8 copy of a wide string, sized by a first WideCharToMultiByte pass. Empty on failure.
std::string toUtf8(const wchar_t* wide) {
    const int bytes = WideCharToMultiByte(CP_UTF8, 0, wide, -1, nullptr, 0, nullptr, nullptr);
    if (bytes <= 1) return {};
    std::string out(static_cast<size_t>(bytes), '\0');
    if (WideCharToMultiByte(CP_UTF8, 0, wide, -1, out.data(), bytes, nullptr, nullptr) <= 0) return {};
    out.resize(static_cast<size_t>(bytes) - 1);
    return out;
}

using PFN_D3D12CreateDevice = HRESULT(WINAPI*)(IUnknown* pAdapter,
                                               D3D_FEATURE_LEVEL MinimumFeatureLevel,
                                               REFIID riid,
                                               void** ppDevice);

using PFN_D3D12SerializeRootSignature = HRESULT(WINAPI*)(const D3D12_ROOT_SIGNATURE_DESC* pRootSignature,
                                                          D3D_ROOT_SIGNATURE_VERSION Version,
                                                          ID3DBlob** ppBlob,
                                                          ID3DBlob** ppErrorBlob);

const char* getWineVersionOrNull() {
    const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    if (!ntdll) return nullptr;
    using PFN_WineGetVersion = const char*(CDECL*)();
    const auto fn = reinterpret_cast<PFN_WineGetVersion>(GetProcAddress(ntdll, "wine_get_version"));
    return fn ? fn() : nullptr;
}

void logBridgeFailure(const wchar_t* stage, HRESULT hr) {
    wchar_t buf[384]{};
    if (const char* wineVer = getWineVersionOrNull()) {
        // Under Wine/Proton, DXVK <-> vkd3d-proton shared handles/fences require
        // VK_KHR_external_memory_win32 and VK_KHR_external_semaphore_win32 host support.
        std::swprintf(buf, 384,
                      L"EDPE D3D12Bridge: %ls failed (hr=0x%08X, wine=%S; check DXVK/vkd3d-proton external memory/semaphore support)",
                      stage, static_cast<unsigned>(hr), wineVer);
    } else {
        std::swprintf(buf, 384, L"EDPE D3D12Bridge: %ls failed (hr=0x%08X)",
                      stage, static_cast<unsigned>(hr));
    }
    EdpeLog(buf);
}

HMODULE loadPinnedSystemD3D12() {
    // Load from System32 (Windows native d3d12.dll, or vkd3d-proton d3d12.dll under Wine/Proton)
    // so a third-party d3d12.dll next to the game executable cannot hijack or recurse into the bridge.
    HMODULE mod = LoadSystemDll(L"d3d12.dll");
    if (!mod) return nullptr;
    // Pin d3d12.dll for process lifetime so reinitializing the bridge never unloads D3D12Core/WDDM
    // state while D3D11/DXGI still holds shared handles or adapters.
    HMODULE pinned = nullptr;
    GetModuleHandleExW(
        GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
        reinterpret_cast<LPCWSTR>(mod),
        &pinned);
    return mod;
}

} // namespace

std::wstring D3D11D3D12Bridge::stagedAgilitySdkDir() {
    wchar_t path[MAX_PATH]{};
    HMODULE self = nullptr;
    if (!GetModuleHandleExW(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCWSTR>(&D3D11D3D12Bridge::stagedAgilitySdkDir),
            &self) ||
        !self || GetModuleFileNameW(self, path, MAX_PATH) == 0) {
        return {};
    }
    const auto dir = std::filesystem::path(path).parent_path() / L"D3D12";
    std::error_code ec;
    if (!std::filesystem::exists(dir / L"D3D12Core.dll", ec)) {
        return {};
    }
    std::wstring out = dir.wstring();
    if (!out.empty() && out.back() != L'\\') out += L'\\';
    return out;
}

D3D11D3D12Bridge::~D3D11D3D12Bridge() {
    shutdown();
}

bool D3D11D3D12Bridge::initialize(ID3D11Device* d3d11Device, const wchar_t* agilitySdkDir) {
    shutdown();
    if (!d3d11Device) return false;

    HRESULT hr = d3d11Device->QueryInterface(IID_PPV_ARGS(&device11_5_));
    if (FAILED(hr)) {
        logBridgeFailure(L"QueryInterface(ID3D11Device5)", hr);
        return false;
    }

    Microsoft::WRL::ComPtr<IDXGIDevice> dxgiDev;
    Microsoft::WRL::ComPtr<IDXGIAdapter> adapter;
    hr = d3d11Device->QueryInterface(IID_PPV_ARGS(&dxgiDev));
    if (FAILED(hr) || FAILED(hr = dxgiDev->GetAdapter(&adapter))) {
        logBridgeFailure(L"IDXGIDevice::GetAdapter", hr);
        shutdown();
        return false;
    }

    DXGI_ADAPTER_DESC adapterDesc{};
    if (FAILED(adapter->GetDesc(&adapterDesc))) {
        adapterDesc.AdapterLuid = {};
    }

    if (GetModuleHandleW(L"renderdoc.dll") != nullptr) {
        // Windows RenderDoc does not track mid-frame GPU updates across D3D11<->D3D12
        // OpenSharedHandle/OpenSharedFence; Phase 13B+ FG should fail-open under renderdoc.dll.
        EdpeLog(L"EDPE D3D12Bridge: WARNING: renderdoc.dll detected; cross-API shared handles are not tracked mid-frame by Windows RenderDoc");
    }

    d3d12Module_ = loadPinnedSystemD3D12();
    if (!d3d12Module_) {
        logBridgeFailure(L"LoadSystemDll(d3d12.dll)", HRESULT_FROM_WIN32(GetLastError()));
        shutdown();
        return false;
    }
    const bool wantsAgility = (agilitySdkDir && agilitySdkDir[0]);
    {
        std::lock_guard<std::mutex> lock(sharedDeviceRegistryMutex());
        auto& reg = sharedDeviceRegistry();
        reg.erase(std::remove_if(reg.begin(), reg.end(),
                                 [](const std::weak_ptr<SharedD3D12Device>& wp) { return wp.expired(); }),
                  reg.end());
        for (const auto& wp : reg) {
            if (auto existing = wp.lock()) {
                if (existing->d3d11Key == d3d11Device &&
                    sameLuid(existing->adapterLuid, adapterDesc.AdapterLuid) &&
                    existing->device12 &&
                    SUCCEEDED(existing->device12->GetDeviceRemovedReason()) &&
                    (!wantsAgility || existing->usingAgilitySdk || existing->agilityAttempted)) {
                    sharedDevice_ = std::move(existing);
                    sharedDeviceId_ = sharedDevice_->id;
                    device12_ = sharedDevice_->device12;
                    usingAgilitySdk_ = sharedDevice_->usingAgilitySdk;
                    break;
                }
            }
        }
    }

    if (sharedDevice_) {
        static bool s_loggedSharedReuse = false;
        if (!s_loggedSharedReuse) {
            s_loggedSharedReuse = true;
            wchar_t msg[160]{};
            std::swprintf(msg, 160, L"EDPE D3D12Bridge: reusing shared ID3D12Device (agilitySdk=%d)",
                          usingAgilitySdk_ ? 1 : 0);
            EdpeLog(msg);
        }
    } else {
        auto createDevice = reinterpret_cast<PFN_D3D12CreateDevice>(
            GetProcAddress(d3d12Module_, "D3D12CreateDevice"));
        if (!createDevice) {
            logBridgeFailure(L"GetProcAddress(D3D12CreateDevice)", HRESULT_FROM_WIN32(GetLastError()));
            shutdown();
            return false;
        }

        auto created = std::make_shared<SharedD3D12Device>();
        created->id = nextSharedDeviceIdCounter().fetch_add(1, std::memory_order_relaxed);
        created->d3d11Key = d3d11Device;
        created->adapterLuid = adapterDesc.AdapterLuid;
        created->agilityAttempted = wantsAgility;

        // Optional: create the device from a side-loaded Agility SDK runtime (D3D12Core.dll in
        // agilitySdkDir). Falls back to the system runtime below if any step fails.
        if (wantsAgility) {
            using PFN_D3D12GetInterface = HRESULT(WINAPI*)(REFCLSID, REFIID, void**);
            auto getInterface = reinterpret_cast<PFN_D3D12GetInterface>(
                GetProcAddress(d3d12Module_, "D3D12GetInterface"));
            Microsoft::WRL::ComPtr<ID3D12SDKConfiguration1> sdkConfig;
            const std::string sdkPathUtf8 = toUtf8(agilitySdkDir);
            if (sdkPathUtf8.empty()) {
                EdpeLog(L"EDPE D3D12Bridge: Agility SDK path conversion to UTF-8 failed; using system D3D12");
            } else if (!getInterface ||
                       FAILED(getInterface(CLSID_D3D12SDKConfiguration, IID_PPV_ARGS(&sdkConfig)))) {
                EdpeLog(L"EDPE D3D12Bridge: Agility SDK configuration interface unavailable; using system D3D12");
            } else {
                const UINT sdkVersion = readAgilitySdkVersion(agilitySdkDir);
                const HRESULT fhr = sdkConfig->CreateDeviceFactory(
                    sdkVersion, sdkPathUtf8.c_str(), IID_PPV_ARGS(&created->deviceFactory));
                if (SUCCEEDED(fhr)) {
#ifdef EDPE_TEST_EXPORTS
                    EdpeDredEnableForFactory(created->deviceFactory.Get());
#endif
                    const HRESULT dhr = created->deviceFactory->CreateDevice(
                        adapter.Get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&created->device12));
                    if (SUCCEEDED(dhr)) {
                        created->usingAgilitySdk = true;
                        // The factory also succeeds when the OS runtime already provides this version, so the
                        // runtime's own report is logged instead of assuming a side-loaded D3D12Core.dll.
                        UINT reported = 0;
                        Microsoft::WRL::ComPtr<ID3D12DeviceConfiguration> deviceConfig;
                        if (SUCCEEDED(created->deviceFactory->QueryInterface(IID_PPV_ARGS(&deviceConfig))) && deviceConfig) {
                            reported = deviceConfig->GetDesc().SDKVersion;
                        }
                        EdpeLog((L"EDPE D3D12Bridge: D3D12 device created through ID3D12DeviceFactory (requested SDK version " +
                                 std::to_wstring(sdkVersion) + L", runtime reports " + std::to_wstring(reported) + L")").c_str());
                    } else {
                        logBridgeFailure(L"ID3D12DeviceFactory::CreateDevice", dhr);
                        created->device12.Reset();
                        created->deviceFactory.Reset();
                    }
                } else {
                    logBridgeFailure(L"ID3D12SDKConfiguration1::CreateDeviceFactory", fhr);
                }
            }
        }

        if (!created->device12) {
#ifdef EDPE_TEST_EXPORTS
            // DRED must be configured before the device is created (FORCED_ON works without app opt-in).
            EdpeDredEnableForSystem(d3d12Module_);
#endif
            hr = createDevice(adapter.Get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&created->device12));
            if (FAILED(hr)) {
                logBridgeFailure(L"D3D12CreateDevice(FL_12_0)", hr);
                shutdown();
                return false;
            }
        }

#ifdef EDPE_TEST_EXPORTS
        // DRED enable happens above (before device creation); this tracks the live device so a
        // removal is reported with breadcrumbs. Both are no-ops when [Test] Dred is off.
        EdpeDredRegister(created->device12.Get(), d3d11Device);
#endif

        sharedDevice_ = std::move(created);
        sharedDeviceId_ = sharedDevice_->id;
        device12_ = sharedDevice_->device12;
        usingAgilitySdk_ = sharedDevice_->usingAgilitySdk;

        std::lock_guard<std::mutex> lock(sharedDeviceRegistryMutex());
        auto& reg = sharedDeviceRegistry();
        reg.erase(std::remove_if(reg.begin(), reg.end(),
                                 [](const std::weak_ptr<SharedD3D12Device>& wp) { return wp.expired(); }),
                  reg.end());
        reg.push_back(sharedDevice_);
    }

    D3D12_COMMAND_QUEUE_DESC qDesc{};
    qDesc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    qDesc.Priority = D3D12_COMMAND_QUEUE_PRIORITY_NORMAL;
    hr = device12_->CreateCommandQueue(&qDesc, IID_PPV_ARGS(&queue_));
    if (FAILED(hr)) {
        logBridgeFailure(L"CreateCommandQueue", hr);
        shutdown();
        return false;
    }

    queue_->GetTimestampFrequency(&timestampFrequency_);

    for (uint32_t i = 0; i < kAllocatorCount; ++i) {
        hr = device12_->CreateCommandAllocator(
            D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocators_[i]));
        if (FAILED(hr)) {
            logBridgeFailure(L"CreateCommandAllocator", hr);
            shutdown();
            return false;
        }
    }

    hr = device12_->CreateCommandList(
        0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocators_[0].Get(), nullptr, IID_PPV_ARGS(&cmdList_));
    if (FAILED(hr)) {
        logBridgeFailure(L"CreateCommandList", hr);
        shutdown();
        return false;
    }
    cmdList_->Close();

    auto createSharedFencePair = [&](const char* debugName,
                                     Microsoft::WRL::ComPtr<ID3D12Fence>& out12,
                                     Microsoft::WRL::ComPtr<ID3D11Fence>& out11) -> bool {
        hr = device12_->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&out12));
        if (FAILED(hr)) {
            logBridgeFailure(L"CreateFence(SHARED)", hr);
            return false;
        }
        HANDLE sharedFenceHandle = nullptr;
        hr = device12_->CreateSharedHandle(
            out12.Get(), nullptr, GENERIC_ALL, nullptr, &sharedFenceHandle);
        if (FAILED(hr) || !sharedFenceHandle) {
            if (sharedFenceHandle) CloseHandle(sharedFenceHandle);
            logBridgeFailure(L"CreateSharedHandle(fence)", hr);
            return false;
        }
        const HRESULT openHr = device11_5_->OpenSharedFence(sharedFenceHandle, IID_PPV_ARGS(&out11));
        CloseHandle(sharedFenceHandle);
        if (FAILED(openHr)) {
            logBridgeFailure(L"OpenSharedFence", openHr);
            return false;
        }
        SetD3D12DebugName(out12.Get(), debugName);
        return true;
    };

    if (!createSharedFencePair("EDPE_D3D12Bridge_D11ToD12Fence", d11ToD12Fence12_, d11ToD12Fence11_) ||
        !createSharedFencePair("EDPE_D3D12Bridge_D12ToD11Fence", d12ToD11Fence12_, d12ToD11Fence11_)) {
        shutdown();
        return false;
    }

    fenceEvent_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!fenceEvent_) {
        logBridgeFailure(L"CreateEventW", HRESULT_FROM_WIN32(GetLastError()));
        shutdown();
        return false;
    }

    // Label core D3D12 bridge objects so both Windows RenderDoc and Proton vkd3d-proton
    // (VK_EXT_debug_utils) display readable names when GPU annotations are active.
    SetD3D12DebugName(device12_.Get(), "EDPE_D3D12Bridge_Device");
    SetD3D12DebugName(queue_.Get(), "EDPE_D3D12Bridge_Queue");
    SetD3D12DebugName(cmdList_.Get(), "EDPE_D3D12Bridge_CmdList");

    device11_ = d3d11Device;
    initialized_ = true;
    return true;
}

void D3D11D3D12Bridge::shutdown() {
    if (initialized_) {
        waitGpuIdle();
    }
    nrSlots_.reset();
    initialized_ = false;
    if (fenceEvent_) {
        CloseHandle(fenceEvent_);
        fenceEvent_ = nullptr;
    }
    d11ToD12Fence11_.Reset();
    d11ToD12Fence12_.Reset();
    d12ToD11Fence11_.Reset();
    d12ToD11Fence12_.Reset();
    for (auto& slotWaits : slotExternalWaits_) {
        for (auto& ext : slotWaits) {
            ext = {};
        }
    }
    cmdList_.Reset();
    for (auto& alloc : allocators_) {
        alloc.Reset();
    }
    allocatorFence_.fill(0);
    overrideQueue_.Reset();
    queue_.Reset();
    device12_.Reset();
    sharedDevice_.reset();
    sharedDeviceId_ = 0;
    usingAgilitySdk_ = false;
    device11_5_.Reset();
    device11_ = nullptr;
    d11ToD12Value_ = 0;
    d12ToD11Value_ = 0;
    cpuWaitCount_ = 0;
    lastIdleFenceValue_ = 0;
    waitGpuIdleExecutedCount_ = 0;
    waitGpuIdleCoalescedCount_ = 0;
    hasPendingQueueWork_ = false;
    frameCounter_ = 0;
    timestampFrequency_ = 0;
    lastSharedTextureDirection_ = SharedTextureDirection::None;
    loggedSharedTextureDirection_ = false;
    d3d12Module_ = nullptr;
}

bool D3D11D3D12Bridge::setOverrideCommandQueue(ID3D12CommandQueue* overrideQueue) {
    if (!initialized_) return false;
    waitGpuIdle();
    overrideQueue_ = overrideQueue;
    hasPendingQueueWork_ = true;
    timestampFrequency_ = 0;
    if (auto* q = activeQueue()) {
        q->GetTimestampFrequency(&timestampFrequency_);
    }
    return true;
}

namespace {
struct ScopedWinHandle {
    HANDLE h = nullptr;
    ScopedWinHandle() = default;
    explicit ScopedWinHandle(HANDLE handle) : h(handle) {}
    ~ScopedWinHandle() {
        if (h) CloseHandle(h);
    }
    ScopedWinHandle(const ScopedWinHandle&) = delete;
    ScopedWinHandle& operator=(const ScopedWinHandle&) = delete;
};
} // namespace

bool D3D11D3D12Bridge::createSharedTexture(uint32_t width,
                                           uint32_t height,
                                           DXGI_FORMAT format,
                                           UINT d3d11BindFlags,
                                           SharedBridgeTexture& out) const {
    out.reset();
    lastSharedTextureDirection_ = SharedTextureDirection::None;
    if (!initialized_ || !device11_5_ || !device12_ || !width || !height ||
        format == DXGI_FORMAT_UNKNOWN) {
        return false;
    }

    auto tryD3D11ToD3D12 = [&]() -> bool {
        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = width;
        desc.Height = height;
        desc.MipLevels = 1;
        desc.ArraySize = 1;
        desc.Format = format;
        desc.SampleDesc.Count = 1;
        desc.Usage = D3D11_USAGE_DEFAULT;
        desc.BindFlags = d3d11BindFlags;
        desc.MiscFlags = D3D11_RESOURCE_MISC_SHARED_NTHANDLE | D3D11_RESOURCE_MISC_SHARED;

        HRESULT hr = device11_5_->CreateTexture2D(&desc, nullptr, &out.d3d11);
        if (FAILED(hr)) {
            logBridgeFailure(L"CreateTexture2D(shared)", hr);
            out.reset();
            return false;
        }

        Microsoft::WRL::ComPtr<IDXGIResource1> res1;
        hr = out.d3d11.As(&res1);
        if (FAILED(hr)) {
            logBridgeFailure(L"As(IDXGIResource1)", hr);
            out.reset();
            return false;
        }

        ScopedWinHandle ntHandle;
        hr = res1->CreateSharedHandle(
            nullptr, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE, nullptr, &ntHandle.h);
        if (FAILED(hr) || !ntHandle.h) {
            logBridgeFailure(L"CreateSharedHandle(texture)", hr);
            out.reset();
            return false;
        }

        const HRESULT openHr = device12_->OpenSharedHandle(ntHandle.h, IID_PPV_ARGS(&out.d3d12));
        if (FAILED(openHr)) {
            logBridgeFailure(L"OpenSharedHandle(texture)", openHr);
            out.reset();
            return false;
        }
        return true;
    };

    auto tryD3D12ToD3D11Fallback = [&]() -> bool {
        D3D12_RESOURCE_FLAGS flags12 = D3D12_RESOURCE_FLAG_NONE;
        if ((d3d11BindFlags & D3D11_BIND_DEPTH_STENCIL) != 0u) {
            flags12 |= D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
        } else {
            // Windows D3D11 OpenSharedResource1 requires both ALLOW_RENDER_TARGET and
            // ALLOW_SIMULTANEOUS_ACCESS on shared non-depth Texture2D resources exported from D3D12.
            flags12 |= D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET |
                       D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS;
        }
        if ((d3d11BindFlags & D3D11_BIND_UNORDERED_ACCESS) != 0u) {
            flags12 |= D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        }
        D3D12_HEAP_PROPERTIES heapProps{};
        heapProps.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC resDesc{};
        resDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        resDesc.Width = width;
        resDesc.Height = height;
        resDesc.DepthOrArraySize = 1;
        resDesc.MipLevels = 1;
        resDesc.Format = format;
        resDesc.SampleDesc.Count = 1;
        resDesc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        resDesc.Flags = flags12;

        HRESULT hr = device12_->CreateCommittedResource(
            &heapProps, D3D12_HEAP_FLAG_SHARED, &resDesc,
            D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&out.d3d12));
        if (FAILED(hr)) {
            logBridgeFailure(L"CreateCommittedResource(shared fallback)", hr);
            out.reset();
            return false;
        }

        ScopedWinHandle ntHandle;
        hr = device12_->CreateSharedHandle(out.d3d12.Get(), nullptr, GENERIC_ALL, nullptr, &ntHandle.h);
        if (FAILED(hr) || !ntHandle.h) {
            logBridgeFailure(L"CreateSharedHandle(d3d12 texture fallback)", hr);
            out.reset();
            return false;
        }

        hr = device11_5_->OpenSharedResource1(ntHandle.h, IID_PPV_ARGS(&out.d3d11));
        if (FAILED(hr)) {
            logBridgeFailure(L"OpenSharedResource1(texture fallback)", hr);
            out.reset();
            return false;
        }
        return true;
    };

    if (!forceD3D12SharedTexFallback_ && tryD3D11ToD3D12()) {
        lastSharedTextureDirection_ = SharedTextureDirection::D3D11ToD3D12;
        if (!loggedSharedTextureDirection_) {
            loggedSharedTextureDirection_ = true;
            EdpeLog(L"EDPE: [D3D12Bridge] shared texture direction: D3D11 -> D3D12");
        }
    } else if (tryD3D12ToD3D11Fallback()) {
        lastSharedTextureDirection_ = SharedTextureDirection::D3D12ToD3D11;
        if (!loggedSharedTextureDirection_) {
            loggedSharedTextureDirection_ = true;
            EdpeLog(L"EDPE: [D3D12Bridge] shared texture direction: D3D12 -> D3D11 fallback (OpenSharedResource1)");
        }
    } else {
        out.reset();
        return false;
    }

    out.width = width;
    out.height = height;
    out.format = format;
    SetD3D11DebugName(out.d3d11.Get(), "EDPE_BridgeSharedTex_D3D11");
    SetD3D12DebugName(out.d3d12.Get(), "EDPE_BridgeSharedTex_D3D12");
    return true;
}

void D3D11D3D12Bridge::transitionResource(ID3D12GraphicsCommandList* cmdList,
                                          ID3D12Resource* resource,
                                          D3D12_RESOURCE_STATES before,
                                          D3D12_RESOURCE_STATES after) {
    if (!cmdList || !resource || before == after) return;
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
    barrier.Transition.pResource = resource;
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    barrier.Transition.StateBefore = before;
    barrier.Transition.StateAfter = after;
    cmdList->ResourceBarrier(1, &barrier);
}

void D3D11D3D12Bridge::transitionResources2(ID3D12GraphicsCommandList* cmdList,
                                            ID3D12Resource* res0,
                                            D3D12_RESOURCE_STATES before0,
                                            D3D12_RESOURCE_STATES after0,
                                            ID3D12Resource* res1,
                                            D3D12_RESOURCE_STATES before1,
                                            D3D12_RESOURCE_STATES after1) {
    if (!cmdList) return;
    D3D12_RESOURCE_BARRIER barriers[2]{};
    UINT count = 0;
    auto push = [&](ID3D12Resource* res, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) {
        if (!res || before == after) return;
        D3D12_RESOURCE_BARRIER& b = barriers[count++];
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
        b.Transition.pResource = res;
        b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        b.Transition.StateBefore = before;
        b.Transition.StateAfter = after;
    };
    push(res0, before0, after0);
    push(res1, before1, after1);
    if (count > 0) {
        cmdList->ResourceBarrier(count, barriers);
    }
}

ID3D12GraphicsCommandList* D3D11D3D12Bridge::beginCommandList(uint32_t& outSlot,
                                                              bool* outDidCpuWait) {
    if (outDidCpuWait) *outDidCpuWait = false;
    if (!initialized_) return nullptr;

    const uint32_t slot = frameCounter_ % kAllocatorCount;
    const uint64_t waitVal = allocatorFence_[slot];
    if (waitVal > 0 && d12ToD11Fence12_->GetCompletedValue() < waitVal) {
        ++cpuWaitCount_;
        if (outDidCpuWait) *outDidCpuWait = true;
        if (FAILED(d12ToD11Fence12_->SetEventOnCompletion(waitVal, fenceEvent_))) {
            return nullptr;
        }
        const DWORD waitRc = WaitForSingleObject(fenceEvent_, 5000);
        if (waitRc != WAIT_OBJECT_0 && d12ToD11Fence12_->GetCompletedValue() < waitVal) {
            EdpeLog(L"EDPE D3D12Bridge: beginCommandList timed out waiting for allocator fence; refusing Reset");
            return nullptr;
        }
    }

    if (auto* q = activeQueue()) {
        for (auto& ext : slotExternalWaits_[slot]) {
            if (ext.fence && ext.value > 0 && ext.fence->GetCompletedValue() < ext.value) {
                q->Wait(ext.fence.Get(), ext.value);
            }
            ext = {};
        }
    }

    if (FAILED(allocators_[slot]->Reset())) return nullptr;
    if (FAILED(cmdList_->Reset(allocators_[slot].Get(), nullptr))) return nullptr;
    hasPendingQueueWork_ = true;
    ++frameCounter_;
    outSlot = slot;
    return cmdList_.Get();
}

uint64_t D3D11D3D12Bridge::submitAfterD3D11Signal(ID3D11DeviceContext4* ctx4,
                                                  uint32_t slot,
                                                  bool flushD11) {
    if (!initialized_ || !ctx4 || slot >= kAllocatorCount) return 0;

    ID3D12CommandQueue* q = activeQueue();
    if (!q) {
        cmdList_->Close();
        return 0;
    }

    const uint64_t d11Done = ++d11ToD12Value_;
    if (FAILED(ctx4->Signal(d11ToD12Fence11_.Get(), d11Done))) {
        cmdList_->Close();
        return 0;
    }
    if (flushD11) {
        ctx4->Flush();
    }

    if (FAILED(cmdList_->Close())) return 0;

    if (FAILED(q->Wait(d11ToD12Fence12_.Get(), d11Done))) return 0;
    ID3D12CommandList* lists[] = {cmdList_.Get()};
    q->ExecuteCommandLists(1, lists);

    const uint64_t d12Done = ++d12ToD11Value_;
    if (FAILED(q->Signal(d12ToD11Fence12_.Get(), d12Done))) return 0;
    allocatorFence_[slot] = d12Done;
    hasPendingQueueWork_ = true;
    return d12Done;
}

uint64_t D3D11D3D12Bridge::signalD3D12Queue() {
    ID3D12CommandQueue* q = activeQueue();
    if (!initialized_ || !q || !d12ToD11Fence12_) return 0;
    const uint64_t val = ++d12ToD11Value_;
    if (FAILED(q->Signal(d12ToD11Fence12_.Get(), val))) return 0;
    hasPendingQueueWork_ = true;
    return val;
}

bool D3D11D3D12Bridge::waitOnD3D11(ID3D11DeviceContext4* ctx4, uint64_t d12DoneFence) const {
    if (!initialized_ || !ctx4 || !d12ToD11Fence11_ || d12DoneFence == 0) return false;
    return SUCCEEDED(ctx4->Wait(d12ToD11Fence11_.Get(), d12DoneFence));
}

void D3D11D3D12Bridge::recordSlotExternalFence(uint32_t slot, ID3D12Fence* fence, uint64_t value) {
    if (!initialized_ || !fence || value == 0 || slot >= kAllocatorCount) return;
    if (fence->GetCompletedValue() >= value) return;
    hasPendingQueueWork_ = true;

    auto& slotWaits = slotExternalWaits_[slot];
    for (auto& ext : slotWaits) {
        if (ext.fence.Get() == fence) {
            ext.value = (std::max)(ext.value, value);
            return;
        }
    }
    for (auto& ext : slotWaits) {
        if (!ext.fence || ext.fence->GetCompletedValue() >= ext.value) {
            ext.fence = fence;
            ext.value = value;
            return;
        }
    }
    if (auto* q = activeQueue()) {
        q->Wait(slotWaits[0].fence.Get(), slotWaits[0].value);
    }
    slotWaits[0].fence = fence;
    slotWaits[0].value = value;
}

bool D3D11D3D12Bridge::waitSlotExternalWaitsOnD3D11(ID3D11DeviceContext4* ctx4, uint32_t slot) {
    if (!initialized_ || slot >= kAllocatorCount) return false;
    auto* q = activeQueue();
    bool needSync = false;
    for (auto& ext : slotExternalWaits_[slot]) {
        if (ext.fence && ext.value > 0) {
            if (ext.fence->GetCompletedValue() < ext.value && q) {
                q->Wait(ext.fence.Get(), ext.value);
                needSync = true;
            }
        }
        ext = {};
    }
    if (needSync && ctx4) {
        const uint64_t syncVal = signalD3D12Queue();
        if (syncVal != 0) {
            return waitOnD3D11(ctx4, syncVal);
        }
    }
    return true;
}

bool D3D11D3D12Bridge::getSlotExternalFence(uint32_t slot,
                                           ID3D12Fence** outFence,
                                           uint64_t* outValue) const {
    if (outFence) *outFence = nullptr;
    if (outValue) *outValue = 0;
    if (!initialized_ || slot >= kAllocatorCount) return false;
    for (const auto& ext : slotExternalWaits_[slot]) {
        if (ext.fence && ext.value > 0) {
            if (outFence) *outFence = ext.fence.Get();
            if (outValue) *outValue = ext.value;
            return true;
        }
    }
    return false;
}

bool D3D11D3D12Bridge::waitSlotOnD3D11(ID3D11DeviceContext4* ctx4, uint32_t slot) {
    if (!initialized_ || !ctx4 || slot >= kAllocatorCount) return false;
    const uint64_t fenceVal = allocatorFence_[slot];
    if (fenceVal != 0 && !waitOnD3D11(ctx4, fenceVal)) {
        return false;
    }
    return waitSlotExternalWaitsOnD3D11(ctx4, slot);
}

void D3D11D3D12Bridge::waitGpuIdle() {
    ID3D12CommandQueue* q = activeQueue();
    if (!q || !d12ToD11Fence12_ || !fenceEvent_) return;
    // A removed device never completes the fence, so there is no work left to wait for. Skipping the wait keeps
    // teardown after a device loss from stalling for the full timeout below on every call.
    if (device12_ && FAILED(device12_->GetDeviceRemovedReason())) return;
    bool anyPendingExternal = false;
    for (auto& slotWaits : slotExternalWaits_) {
        for (auto& ext : slotWaits) {
            if (ext.fence && ext.value > 0 && ext.fence->GetCompletedValue() < ext.value) {
                q->Wait(ext.fence.Get(), ext.value);
                anyPendingExternal = true;
            }
            ext = {};
        }
    }
    // FG-01: Coalesce back-to-back waitGpuIdle() calls during ResizeBuffers/Alt-Tab/teardown bursts
    // when no new D3D12 work or external fence wait has been submitted since the last completed drain.
    if (!hasPendingQueueWork_ && !anyPendingExternal && lastIdleFenceValue_ > 0 &&
        d12ToD11Value_ == lastIdleFenceValue_ &&
        d12ToD11Fence12_->GetCompletedValue() >= lastIdleFenceValue_) {
        ++waitGpuIdleCoalescedCount_;
        return;
    }
    ++waitGpuIdleExecutedCount_;
    const uint64_t target = ++d12ToD11Value_;
    if (SUCCEEDED(q->Signal(d12ToD11Fence12_.Get(), target)) &&
        d12ToD11Fence12_->GetCompletedValue() < target) {
        if (SUCCEEDED(d12ToD11Fence12_->SetEventOnCompletion(target, fenceEvent_))) {
            WaitForSingleObject(fenceEvent_, 5000);
        }
    }
    if (d12ToD11Fence12_->GetCompletedValue() >= target) {
        lastIdleFenceValue_ = target;
        hasPendingQueueWork_ = false;
    }
}

uint64_t D3D11D3D12Bridge::completedFenceValue() const {
    return d12ToD11Fence12_ ? d12ToD11Fence12_->GetCompletedValue() : 0;
}

HRESULT D3D11D3D12Bridge::serializeRootSignature(const D3D12_ROOT_SIGNATURE_DESC* desc,
                                                 D3D_ROOT_SIGNATURE_VERSION version,
                                                 ID3DBlob** blob,
                                                 ID3DBlob** errorBlob) {
    // Resolve from System32 and pin so root-signature serialization uses the same runtime
    // (Windows d3d12.dll or Wine/Proton vkd3d-proton) as initialize().
    HMODULE mod = loadPinnedSystemD3D12();
    if (!mod) return HRESULT_FROM_WIN32(GetLastError());

    auto fn = reinterpret_cast<PFN_D3D12SerializeRootSignature>(
        GetProcAddress(mod, "D3D12SerializeRootSignature"));
    return fn ? fn(desc, version, blob, errorBlob)
              : HRESULT_FROM_WIN32(GetLastError());
}


void D3D11D3D12Bridge::releaseNeuralRenderingSlots() {
    if (initialized_) {
        waitGpuIdle();
    }
    nrSlots_.reset();
}

bool D3D11D3D12Bridge::ensureNeuralRenderingSlots(uint32_t workWidth,
                                                  uint32_t workHeight,
                                                  uint32_t guideWidth,
                                                  uint32_t guideHeight,
                                                  bool allocateGBufferGuides,
                                                  DXGI_FORMAT colorFormat) {
    if (!initialized_ || !device11_5_ || !device12_ ||
        workWidth == 0 || workHeight == 0 || guideWidth == 0 || guideHeight == 0) {
        return false;
    }

    if (colorFormat == DXGI_FORMAT_UNKNOWN) {
        colorFormat = DXGI_FORMAT_R16G16B16A16_FLOAT;
    } else if (colorFormat == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB) {
        colorFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
    } else if (colorFormat == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB) {
        colorFormat = DXGI_FORMAT_B8G8R8A8_UNORM;
    }

    const bool coreOk = nrSlots_.isCoreReady(workWidth, workHeight, guideWidth, guideHeight, colorFormat);
    const bool gbufOk = !allocateGBufferGuides || nrSlots_.isGBufferReady();
    if (coreOk && gbufOk) {
        return true;
    }

    releaseNeuralRenderingSlots();

    constexpr UINT kSrvUav = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
    constexpr UINT kSrvOnly = D3D11_BIND_SHADER_RESOURCE;

    if (!createSharedTexture(workWidth, workHeight, colorFormat, kSrvUav, nrSlots_.sceneColorIn) ||
        !createSharedTexture(workWidth, workHeight, colorFormat, kSrvUav, nrSlots_.sceneColorOut) ||
        !createSharedTexture(guideWidth, guideHeight, DXGI_FORMAT_R32_FLOAT, kSrvOnly, nrSlots_.depthGuide) ||
        !createSharedTexture(guideWidth, guideHeight, DXGI_FORMAT_R16G16_FLOAT, kSrvOnly, nrSlots_.motionGuide)) {
        nrSlots_.reset();
        return false;
    }

    if (FAILED(device11_5_->CreateShaderResourceView(nrSlots_.sceneColorOut.d3d11.Get(), nullptr,
                                                     &nrSlots_.sceneColorOutSrv))) {
        nrSlots_.reset();
        return false;
    }

    SetD3D12DebugName(nrSlots_.sceneColorIn.d3d12.Get(), "EDPE_NR_SceneColorIn");
    SetD3D12DebugName(nrSlots_.sceneColorOut.d3d12.Get(), "EDPE_NR_SceneColorOut");
    SetD3D12DebugName(nrSlots_.depthGuide.d3d12.Get(), "EDPE_NR_DepthGuide");
    SetD3D12DebugName(nrSlots_.motionGuide.d3d12.Get(), "EDPE_NR_MotionGuide");

    if (allocateGBufferGuides) {
        if (!createSharedTexture(guideWidth, guideHeight, DXGI_FORMAT_R16G16B16A16_FLOAT, kSrvUav,
                                 nrSlots_.unpackedNormalRough) ||
            !createSharedTexture(guideWidth, guideHeight, DXGI_FORMAT_R8G8B8A8_UNORM, kSrvUav,
                                 nrSlots_.unpackedAlbedo) ||
            !createSharedTexture(guideWidth, guideHeight, DXGI_FORMAT_R16G16B16A16_FLOAT, kSrvUav,
                                 nrSlots_.unpackedMaterial)) {
            nrSlots_.reset();
            return false;
        }

        if (FAILED(device11_5_->CreateUnorderedAccessView(nrSlots_.unpackedNormalRough.d3d11.Get(), nullptr,
                                                          &nrSlots_.unpackedNormalRoughUav)) ||
            FAILED(device11_5_->CreateUnorderedAccessView(nrSlots_.unpackedAlbedo.d3d11.Get(), nullptr,
                                                          &nrSlots_.unpackedAlbedoUav)) ||
            FAILED(device11_5_->CreateUnorderedAccessView(nrSlots_.unpackedMaterial.d3d11.Get(), nullptr,
                                                          &nrSlots_.unpackedMaterialUav))) {
            nrSlots_.reset();
            return false;
        }

        SetD3D12DebugName(nrSlots_.unpackedNormalRough.d3d12.Get(), "EDPE_NR_UnpackedNormalRough");
        SetD3D12DebugName(nrSlots_.unpackedAlbedo.d3d12.Get(), "EDPE_NR_UnpackedAlbedo");
        SetD3D12DebugName(nrSlots_.unpackedMaterial.d3d12.Get(), "EDPE_NR_UnpackedMaterial");
        nrSlots_.hasGBufferGuides = true;
    }

    nrSlots_.workWidth = workWidth;
    nrSlots_.workHeight = workHeight;
    nrSlots_.guideWidth = guideWidth;
    nrSlots_.guideHeight = guideHeight;
    return true;
}

} // namespace edpe
