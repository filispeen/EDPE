#include "intel_xess_engine.h"
#include "xess_logic.h"

#include "d3d12_bridge.h"
#include "motion_pass.h"
#include "d3d_compile_flags.h"
#include "gpu_vendor.h"
#include "guarded_call.h"
#include "log.h"

#include <d3d11_4.h>
#include <d3dcompiler.h>
#include "shader_cache.h"
#include <wrl/client.h>

#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <filesystem>
#include <string>

namespace edpe {

namespace {

constexpr wchar_t kXessDllName[] = L"libxess.dll";

std::filesystem::path moduleDirectory() {
    wchar_t path[MAX_PATH]{};
    HMODULE self = nullptr;
    if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCWSTR>(&moduleDirectory), &self) &&
        self && GetModuleFileNameW(self, path, MAX_PATH) > 0) {
        return std::filesystem::path(path).parent_path();
    }
    return {};
}

HMODULE loadSiblingDll(const wchar_t* dllName) {
    if (HMODULE already = GetModuleHandleW(dllName)) return already;
    const auto dir = moduleDirectory();
    if (!dir.empty()) {
        const auto candidate = dir / dllName;
        if (HMODULE loaded = LoadLibraryExW(candidate.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH)) {
            return loaded;
        }
    }
    return LoadLibraryW(dllName);
}

DXGI_FORMAT concreteColorFormat(DXGI_FORMAT f) {
    switch (f) {
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: return DXGI_FORMAT_B8G8R8A8_UNORM;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS: return DXGI_FORMAT_R16G16B16A16_FLOAT;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS: return DXGI_FORMAT_R10G10B10A2_UNORM;
    default: return f;
    }
}

DXGI_FORMAT concreteMotionFormat(DXGI_FORMAT f) {
    switch (f) {
    case DXGI_FORMAT_R16G16_TYPELESS: return DXGI_FORMAT_R16G16_FLOAT;
    case DXGI_FORMAT_R32G32_TYPELESS: return DXGI_FORMAT_R32G32_FLOAT;
    default: return f;
    }
}

DXGI_FORMAT depthSrvFormat(DXGI_FORMAT f) {
    switch (f) {
    case DXGI_FORMAT_R32G8X24_TYPELESS:
    case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
    case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS: return DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
    case DXGI_FORMAT_R24G8_TYPELESS:
    case DXGI_FORMAT_D24_UNORM_S8_UINT:
    case DXGI_FORMAT_R24_UNORM_X8_TYPELESS: return DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
    case DXGI_FORMAT_R32_TYPELESS:
    case DXGI_FORMAT_D32_FLOAT:
    case DXGI_FORMAT_R32_FLOAT: return DXGI_FORMAT_R32_FLOAT;
    case DXGI_FORMAT_R16_TYPELESS:
    case DXGI_FORMAT_D16_UNORM:
    case DXGI_FORMAT_R16_UNORM: return DXGI_FORMAT_R16_UNORM;
    default: return DXGI_FORMAT_UNKNOWN;
    }
}

const char kXessDepthConvertCs[] = R"(
Texture2D<float> gDepth : register(t0);
RWTexture2D<float> gOut : register(u0);
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID) {
    uint w, h;
    gOut.GetDimensions(w, h);
    if (id.x >= w || id.y >= h) return;
    gOut[id.xy] = gDepth.Load(int3(id.xy, 0));
}
)";

struct XessSlot {
    SharedBridgeTexture color;
    SharedBridgeTexture depth;
    SharedBridgeTexture motion;
    SharedBridgeTexture output;
    Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> depthUav;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> depthSrv;
    Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> motionUav;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> motionSrv;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> outputSrv;
};

bool canDirectCopyDepthTex(ID3D11Texture2D* depthTex, uint32_t width, uint32_t height) {
    if (!depthTex || width == 0 || height == 0) return false;
    D3D11_TEXTURE2D_DESC d{};
    depthTex->GetDesc(&d);
    return d.Width == width && d.Height == height &&
           d.MipLevels == 1 && d.ArraySize == 1 && d.SampleDesc.Count == 1 &&
           (d.Format == DXGI_FORMAT_R32_FLOAT ||
            d.Format == DXGI_FORMAT_R32_TYPELESS ||
            d.Format == DXGI_FORMAT_D32_FLOAT);
}

void transitionSlot(ID3D12GraphicsCommandList* cl, XessSlot& slot, bool forDispatch) {
    if (!cl) return;
    constexpr D3D12_RESOURCE_STATES kCommon = D3D12_RESOURCE_STATE_COMMON;
    constexpr D3D12_RESOURCE_STATES kRead = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    constexpr D3D12_RESOURCE_STATES kWrite = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    D3D12_RESOURCE_BARRIER barriers[4]{};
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
    const D3D12_RESOURCE_STATES inBefore = forDispatch ? kCommon : kRead;
    const D3D12_RESOURCE_STATES inAfter = forDispatch ? kRead : kCommon;
    push(slot.color.d3d12.Get(), inBefore, inAfter);
    push(slot.depth.d3d12.Get(), inBefore, inAfter);
    push(slot.motion.d3d12.Get(), inBefore, inAfter);
    push(slot.output.d3d12.Get(), forDispatch ? kCommon : kWrite, forDispatch ? kWrite : kCommon);
    if (count > 0) {
        cl->ResourceBarrier(count, barriers);
    }
}

struct XessApi {
    xess::PfnGetVersion getVersion = nullptr;
    xess::PfnD3D12CreateContext createContext = nullptr;
    xess::PfnD3D12Init init = nullptr;
    xess::PfnD3D12Execute execute = nullptr;
    xess::PfnDestroyContext destroyContext = nullptr;
    xess::PfnForceLegacyScaleFactors forceLegacyScaleFactors = nullptr;
    xess::PfnSetVelocityScale setVelocityScale = nullptr;
};

} // namespace

struct IntelXessEngine::Impl {
    Microsoft::WRL::ComPtr<ID3D11Device> device;
    D3D11D3D12Bridge bridge;
    HMODULE dll = nullptr;
    XessApi api{};
    xess::ContextHandle ctx = nullptr;
    bool ready = false;
    bool bridgeReady = false;
    bool bridgeFailed = false;
    bool resetPending = true;
    bool isIntelAdapter = false;
    wchar_t error[256] = L"";
    char label[64] = "XeSS";

    uint32_t renderW = 0, renderH = 0, outputW = 0, outputH = 0;
    DXGI_FORMAT colorFmt = DXGI_FORMAT_UNKNOWN;
    DXGI_FORMAT motionFmt = DXGI_FORMAT_UNKNOWN;
    DXGI_FORMAT outputFmt = DXGI_FORMAT_UNKNOWN;
    xess::QualitySetting quality = xess::QUALITY_AA;
    uint32_t initFlags = xess::INIT_FLAG_NONE;
    float appliedVelScaleX = 1.0f;
    float appliedVelScaleY = 1.0f;

    std::array<XessSlot, D3D11D3D12Bridge::kAllocatorCount> slots;
    Microsoft::WRL::ComPtr<ID3D11ComputeShader> depthCs;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> ownDepthSrv;
    ID3D11Texture2D* ownDepthSrvSource = nullptr;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> cachedCtx4Owner;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext4> cachedCtx4;
    bool cachedCtx4Queried = false;
    unsigned evalCount = 0;

    void resetCachedContext4() {
        cachedCtx4.Reset();
        cachedCtx4Owner.Reset();
        cachedCtx4Queried = false;
    }

    ID3D11DeviceContext4* resolveContext4(ID3D11DeviceContext* context) {
        if (!context) return nullptr;
        if (!cachedCtx4Queried || cachedCtx4Owner.Get() != context) {
            cachedCtx4.Reset();
            cachedCtx4Owner = context;
            cachedCtx4Queried = true;
            context->QueryInterface(IID_PPV_ARGS(&cachedCtx4));
        }
        return cachedCtx4.Get();
    }
    bool allowZeroCopyOutput = false;
    bool lastEvalZeroCopy = false;
    uint32_t lastOutputSlot = UINT32_MAX;
    uint64_t lastDoneFenceValue = 0;

    void setError(const wchar_t* msg) {
        const bool changed = std::wcscmp(error, msg) != 0;
        std::swprintf(error, 256, L"%ls", msg);
        if (!changed) return;
        wchar_t buf[320]{};
        std::swprintf(buf, 320, L"EDPE XeSS: %ls", msg);
        EdpeLog(buf);
    }

    void setErrorRc(const wchar_t* what, xess::Result rc) {
        wchar_t msg[256]{};
        std::swprintf(msg, 256, L"%ls (%ls / %d)", what, xess::resultToString(rc), static_cast<int>(rc));
        setError(msg);
    }

    void releaseSlots() {
        for (auto& s : slots) {
            s.depthUav.Reset();
            s.depthSrv.Reset();
            s.motionUav.Reset();
            s.motionSrv.Reset();
            s.outputSrv.Reset();
            s.color.reset();
            s.depth.reset();
            s.motion.reset();
            s.output.reset();
        }
        lastEvalZeroCopy = false;
        lastOutputSlot = UINT32_MAX;
        lastDoneFenceValue = 0;
    }

    void destroyXessContext() {
        if (ctx && api.destroyContext) {
            bridge.waitGpuIdle();
            callGuarded(xess::RESULT_ERROR_UNKNOWN, nullptr,
                [&]() { return api.destroyContext(ctx); },
                [](const char*) {});
        }
        ctx = nullptr;
        renderW = renderH = outputW = outputH = 0;
        colorFmt = motionFmt = outputFmt = DXGI_FORMAT_UNKNOWN;
        initFlags = xess::INIT_FLAG_NONE;
        appliedVelScaleX = appliedVelScaleY = 1.0f;
        resetPending = true;
    }

    void releaseResources() {
        if (bridge.isInitialized()) {
            bridge.waitGpuIdle();
        }
        destroyXessContext();
        releaseSlots();
        ownDepthSrv.Reset();
        ownDepthSrvSource = nullptr;
        resetCachedContext4();
    }

    void shutdown() {
        releaseResources();
        depthCs.Reset();
        bridge.shutdown();
        api = {};
        if (dll) {
            FreeLibrary(dll);
            dll = nullptr;
        }
        device.Reset();
        ready = false;
        bridgeReady = false;
        bridgeFailed = false;
        evalCount = 0;
        error[0] = L'\0';
    }

    bool loadDll() {
        dll = loadSiblingDll(kXessDllName);
        if (!dll) {
            setError(L"libxess.dll not found beside dxgi.dll");
            return false;
        }
        auto loadReq = [&](const char* name, auto& fn) -> bool {
            fn = reinterpret_cast<std::remove_reference_t<decltype(fn)>>(GetProcAddress(dll, name));
            return fn != nullptr;
        };
        auto loadOpt = [&](const char* name, auto& fn) {
            fn = reinterpret_cast<std::remove_reference_t<decltype(fn)>>(GetProcAddress(dll, name));
        };
        if (!loadReq("xessD3D12CreateContext", api.createContext) ||
            !loadReq("xessD3D12Init", api.init) ||
            !loadReq("xessD3D12Execute", api.execute) ||
            !loadReq("xessDestroyContext", api.destroyContext)) {
            setError(L"libxess.dll missing required D3D12 XeSS exports");
            return false;
        }
        loadOpt("xessGetVersion", api.getVersion);
        loadOpt("xessForceLegacyScaleFactors", api.forceLegacyScaleFactors);
        loadOpt("xessSetVelocityScale", api.setVelocityScale);
        return true;
    }

    bool initialize(ID3D11Device* dev) {
        shutdown();
        if (!dev) {
            setError(L"D3D11 device is null");
            return false;
        }
        device = dev;

        // Detect adapter vendor for XMX/Intel vs DP4a reporting.
        Microsoft::WRL::ComPtr<IDXGIDevice> dxgiDev;
        Microsoft::WRL::ComPtr<IDXGIAdapter> adapter;
        if (SUCCEEDED(dev->QueryInterface(IID_PPV_ARGS(&dxgiDev))) &&
            SUCCEEDED(dxgiDev->GetAdapter(&adapter)) && adapter) {
            DXGI_ADAPTER_DESC desc{};
            if (SUCCEEDED(adapter->GetDesc(&desc))) {
                isIntelAdapter = (desc.VendorId == 0x8086u);
            }
        }

        if (!loadDll()) {
            shutdown();
            return false;
        }

        xess::Version ver{};
        if (api.getVersion) {
            callGuarded(xess::RESULT_ERROR_UNKNOWN, nullptr,
                [&]() { return api.getVersion(&ver); },
                [](const char*) {});
        }
        const std::string formatted = xess::formatProviderLabel(ver, isIntelAdapter);
        std::snprintf(label, sizeof(label), "%s", formatted.c_str());

        ready = true;
        error[0] = L'\0';
        return true;
    }

    bool ensureBridgeReady() {
        if (bridgeReady) return true;
        if (!ready || bridgeFailed || !device) return false;

        const std::wstring agilityDir = D3D11D3D12Bridge::stagedAgilitySdkDir();
        if (!bridge.initialize(device.Get(), agilityDir.empty() ? nullptr : agilityDir.c_str())) {
            setError(L"D3D11/D3D12 interop bridge initialization failed for XeSS");
            bridgeFailed = true;
            ready = false;
            return false;
        }

        xess::ContextHandle probeCtx = nullptr;
        std::atomic<bool> threw{false};
        const xess::Result probeRc = callGuarded(
            xess::RESULT_ERROR_UNKNOWN, &threw,
            [&]() { return api.createContext(bridge.d3d12Device(), &probeCtx); },
            [](const char*) {});
        if (threw.load()) {
            setError(L"libxess.dll threw an exception during xessD3D12CreateContext");
            bridge.shutdown();
            bridgeFailed = true;
            ready = false;
            return false;
        }
        if (probeRc != xess::RESULT_SUCCESS || !probeCtx) {
            setErrorRc(L"xessD3D12CreateContext failed", probeRc);
            bridge.shutdown();
            bridgeFailed = true;
            ready = false;
            return false;
        }
        callGuarded(xess::RESULT_ERROR_UNKNOWN, nullptr,
            [&]() { return api.destroyContext(probeCtx); },
            [](const char*) {});

        bridgeReady = true;
        error[0] = L'\0';
        wchar_t logMsg[256]{};
        std::swprintf(logMsg, 256, L"EDPE XeSS: initialized %hs over D3D11/D3D12 bridge", label);
        EdpeLog(logMsg);
        return true;
    }

    bool ensureDepthShader() {
        if (depthCs) return true;
        Microsoft::WRL::ComPtr<ID3DBlob> blob, errBlob;
        const HRESULT hr = edpe::compileShaderCached(
            kXessDepthConvertCs, std::strlen(kXessDepthConvertCs), "xess_depth_convert",
            nullptr, nullptr, "main", "cs_5_0",
            edpe::d3dCompileOptFlags(), 0, &blob, &errBlob);
        if (FAILED(hr) || !blob ||
            FAILED(device->CreateComputeShader(blob->GetBufferPointer(), blob->GetBufferSize(), nullptr, &depthCs))) {
            setError(L"failed to compile XeSS depth conversion compute shader");
            return false;
        }
        return true;
    }

    ID3D11ShaderResourceView* depthSrvFor(const TemporalFrameInputs& in) {
        if (in.depthSrv) return in.depthSrv;
        if (!in.depth) return nullptr;
        if (ownDepthSrv && ownDepthSrvSource == in.depth) return ownDepthSrv.Get();
        D3D11_TEXTURE2D_DESC d{};
        in.depth->GetDesc(&d);
        const DXGI_FORMAT sf = depthSrvFormat(d.Format);
        if (sf == DXGI_FORMAT_UNKNOWN) return nullptr;
        D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
        sd.Format = sf;
        sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        sd.Texture2D.MipLevels = 1;
        ownDepthSrv.Reset();
        if (FAILED(device->CreateShaderResourceView(in.depth, &sd, &ownDepthSrv))) return nullptr;
        ownDepthSrvSource = in.depth;
        return ownDepthSrv.Get();
    }

    bool ensureResources(const TemporalFrameInputs& in,
                         const D3D11_TEXTURE2D_DESC& colorDesc,
                         const D3D11_TEXTURE2D_DESC& motionDesc,
                         const D3D11_TEXTURE2D_DESC& destDesc) {
        const DXGI_FORMAT cFmt = concreteColorFormat(colorDesc.Format);
        const DXGI_FORMAT mFmt = concreteMotionFormat(motionDesc.Format);
        const DXGI_FORMAT oFmt = concreteColorFormat(destDesc.Format);
        const xess::QualitySetting q = xess::selectQualitySetting(in.renderWidth, in.outputWidth);
        const uint32_t flags = xess::buildInitFlags(in.depthInverted, in.colorIsHdr,
                                                    in.motionIsLowRes, in.motionJittered);

        if (ctx && renderW == in.renderWidth && renderH == in.renderHeight &&
            outputW == in.outputWidth && outputH == in.outputHeight &&
            colorFmt == cFmt && motionFmt == mFmt && outputFmt == oFmt &&
            quality == q && initFlags == flags && slots[0].output.d3d12) {
            return true;
        }

        bridge.waitGpuIdle();
        destroyXessContext();
        releaseSlots();

        for (auto& s : slots) {
            const UINT colorBind = D3D11_BIND_SHADER_RESOURCE;
            const UINT depthBind = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
            const UINT outBind = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
            if (!bridge.createSharedTexture(in.renderWidth, in.renderHeight, cFmt, colorBind, s.color) ||
                !bridge.createSharedTexture(in.renderWidth, in.renderHeight, DXGI_FORMAT_R32_FLOAT, depthBind, s.depth)) {
                releaseSlots();
                setError(L"failed to allocate shared D3D11/D3D12 textures for XeSS");
                return false;
            }
            const bool motionHasUav = bridge.createSharedTexture(in.renderWidth, in.renderHeight, mFmt, depthBind, s.motion);
            if (!motionHasUav &&
                !bridge.createSharedTexture(in.renderWidth, in.renderHeight, mFmt, colorBind, s.motion)) {
                releaseSlots();
                setError(L"failed to allocate shared D3D11/D3D12 textures for XeSS");
                return false;
            }
            if (!bridge.createSharedTexture(in.outputWidth, in.outputHeight, oFmt, outBind, s.output)) {
                releaseSlots();
                setError(L"failed to allocate shared D3D11/D3D12 textures for XeSS");
                return false;
            }
            if (FAILED(device->CreateUnorderedAccessView(s.depth.d3d11.Get(), nullptr, &s.depthUav))) {
                releaseSlots();
                setError(L"failed to create depth UAV for XeSS");
                return false;
            }
            device->CreateShaderResourceView(s.depth.d3d11.Get(), nullptr, &s.depthSrv);
            if (motionHasUav) {
                device->CreateUnorderedAccessView(s.motion.d3d11.Get(), nullptr, &s.motionUav);
            }
            device->CreateShaderResourceView(s.motion.d3d11.Get(), nullptr, &s.motionSrv);
            device->CreateShaderResourceView(s.output.d3d11.Get(), nullptr, &s.outputSrv);
        }

        xess::ContextHandle newCtx = nullptr;
        xess::Result rc = callGuarded(
            xess::RESULT_ERROR_UNKNOWN, nullptr,
            [&]() { return api.createContext(bridge.d3d12Device(), &newCtx); },
            [](const char*) {});
        if (rc != xess::RESULT_SUCCESS || !newCtx) {
            releaseSlots();
            setErrorRc(L"xessD3D12CreateContext failed", rc);
            return false;
        }

        if (api.forceLegacyScaleFactors) {
            callGuarded(xess::RESULT_ERROR_UNKNOWN, nullptr,
                [&]() { return api.forceLegacyScaleFactors(newCtx, true); },
                [](const char*) {});
        }

        xess::D3D12InitParams ip{};
        ip.outputResolution = {in.outputWidth, in.outputHeight};
        ip.qualitySetting = q;
        ip.initFlags = flags;
        rc = callGuarded(
            xess::RESULT_ERROR_UNKNOWN, nullptr,
            [&]() { return api.init(newCtx, &ip); },
            [](const char*) {});
        if (rc != xess::RESULT_SUCCESS) {
            callGuarded(xess::RESULT_ERROR_UNKNOWN, nullptr,
                [&]() { return api.destroyContext(newCtx); },
                [](const char*) {});
            releaseSlots();
            setErrorRc(L"xessD3D12Init failed", rc);
            return false;
        }

        ctx = newCtx;
        renderW = in.renderWidth;
        renderH = in.renderHeight;
        outputW = in.outputWidth;
        outputH = in.outputHeight;
        colorFmt = cFmt;
        motionFmt = mFmt;
        outputFmt = oFmt;
        quality = q;
        initFlags = flags;
        appliedVelScaleX = 1.0f;
        appliedVelScaleY = 1.0f;
        resetPending = true;
        return true;
    }

    void fillSharedInputs(ID3D11DeviceContext* context, const TemporalFrameInputs& in,
                          XessSlot& slot, ID3D11ShaderResourceView* depthSrv, bool directDepthCopy) {
        context->CopyResource(slot.color.d3d11.Get(), in.color);
        if (in.motionVectors != slot.motion.d3d11.Get()) {
            context->CopyResource(slot.motion.d3d11.Get(), in.motionVectors);
        }
        if (directDepthCopy) {
            if (in.depth != slot.depth.d3d11.Get()) {
                context->CopyResource(slot.depth.d3d11.Get(), in.depth);
            }
            return;
        }

        Microsoft::WRL::ComPtr<ID3D11ComputeShader> prevCs;
        Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> prevSrv;
        Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> prevUav;
        context->CSGetShader(&prevCs, nullptr, nullptr);
        context->CSGetShaderResources(0, 1, &prevSrv);
        context->CSGetUnorderedAccessViews(0, 1, &prevUav);

        context->CSSetShader(depthCs.Get(), nullptr, 0);
        ID3D11ShaderResourceView* srv = depthSrv;
        context->CSSetShaderResources(0, 1, &srv);
        ID3D11UnorderedAccessView* uav = slot.depthUav.Get();
        const UINT initial = 0;
        context->CSSetUnorderedAccessViews(0, 1, &uav, &initial);
        context->Dispatch((in.renderWidth + 7u) / 8u, (in.renderHeight + 7u) / 8u, 1u);

        ID3D11UnorderedAccessView* nullUav = nullptr;
        context->CSSetUnorderedAccessViews(0, 1, &nullUav, &initial);
        ID3D11ShaderResourceView* nullSrv = nullptr;
        context->CSSetShaderResources(0, 1, &nullSrv);
        const UINT restoreInitial = static_cast<UINT>(-1);
        ID3D11UnorderedAccessView* restoreUav = prevUav.Get();
        ID3D11ShaderResourceView* restoreSrv = prevSrv.Get();
        context->CSSetShader(prevCs.Get(), nullptr, 0);
        context->CSSetShaderResources(0, 1, &restoreSrv);
        context->CSSetUnorderedAccessViews(0, 1, &restoreUav, &restoreInitial);
    }

    bool evaluate(ID3D11DeviceContext* context, const TemporalFrameInputs& in, ID3D11Texture2D* dest) {
        lastEvalZeroCopy = false;
        if (!ready || !context || !dest) return false;
        if (!ensureBridgeReady()) return false;
        const wchar_t* reason = nullptr;
        if (!in.isValid(&reason)) { setError(reason ? reason : L"invalid temporal inputs"); return false; }
        if (!in.color || !in.motionVectors) { setError(L"color or motion vector texture missing"); return false; }

        Microsoft::WRL::ComPtr<ID3D11Device> evalDevice;
        context->GetDevice(&evalDevice);
        if (evalDevice.Get() != device.Get()) { setError(L"evaluation device differs from bridge device"); return false; }

        D3D11_TEXTURE2D_DESC colorDesc{}, motionDesc{}, destDesc{};
        in.color->GetDesc(&colorDesc);
        in.motionVectors->GetDesc(&motionDesc);
        dest->GetDesc(&destDesc);
        if (colorDesc.Width != in.renderWidth || colorDesc.Height != in.renderHeight ||
            motionDesc.Width != in.renderWidth || motionDesc.Height != in.renderHeight ||
            destDesc.Width != in.outputWidth || destDesc.Height != in.outputHeight) {
            setError(L"input or destination texture size mismatch");
            return false;
        }
        if (colorDesc.SampleDesc.Count != 1 || destDesc.SampleDesc.Count != 1) {
            setError(L"multisampled texture not supported");
            return false;
        }

        const bool directDepthCopy = canDirectCopyDepthTex(in.depth, in.renderWidth, in.renderHeight);
        ID3D11ShaderResourceView* depthSrv = nullptr;
        if (!directDepthCopy) {
            depthSrv = depthSrvFor(in);
            if (!depthSrv) { setError(L"depth SRV unavailable"); return false; }
            if (!ensureDepthShader()) return false;
        }
        Microsoft::WRL::ComPtr<ID3D11Texture2D> keepInDepth(in.depth);
        Microsoft::WRL::ComPtr<ID3D11Texture2D> keepInMotion(in.motionVectors);
        if (!ensureResources(in, colorDesc, motionDesc, destDesc)) return false;

        ID3D11DeviceContext4* ctx4 = resolveContext4(context);
        if (!ctx4) {
            setError(L"ID3D11DeviceContext4 unavailable");
            return false;
        }

        if (api.setVelocityScale &&
            (std::fabs(in.motionScaleX - appliedVelScaleX) > 1e-4f ||
             std::fabs(in.motionScaleY - appliedVelScaleY) > 1e-4f)) {
            callGuarded(xess::RESULT_ERROR_UNKNOWN, nullptr,
                [&]() { return api.setVelocityScale(ctx, in.motionScaleX, in.motionScaleY); },
                [](const char*) {});
            appliedVelScaleX = in.motionScaleX;
            appliedVelScaleY = in.motionScaleY;
        }

        bridge.waitSlotExternalWaitsOnD3D11(ctx4, bridge.nextAllocatorSlot());

        uint32_t slotIndex = 0;
        ID3D12GraphicsCommandList* cl = bridge.beginCommandList(slotIndex);
        if (!cl) { setError(L"bridge command list unavailable"); return false; }
        XessSlot& slot = slots[slotIndex];

        transitionSlot(cl, slot, true);

        xess::D3D12ExecuteParams ep{};
        ep.pColorTexture = slot.color.d3d12.Get();
        ep.pVelocityTexture = slot.motion.d3d12.Get();
        ep.pDepthTexture = slot.depth.d3d12.Get();
        ep.pOutputTexture = slot.output.d3d12.Get();
        ep.jitterOffsetX = in.jitterX;
        ep.jitterOffsetY = in.jitterY;
        ep.exposureScale = 1.0f;
        ep.resetHistory = (in.reset || resetPending) ? 1u : 0u;
        ep.inputWidth = in.renderWidth;
        ep.inputHeight = in.renderHeight;

        const xess::Result rc = callGuarded(
            xess::RESULT_ERROR_UNKNOWN, nullptr,
            [&]() { return api.execute(ctx, cl, &ep); },
            [](const char*) {});
        if (rc != xess::RESULT_SUCCESS) {
            cl->Close();
            setErrorRc(L"xessD3D12Execute failed", rc);
            return false;
        }

        transitionSlot(cl, slot, false);
        fillSharedInputs(context, in, slot, depthSrv, directDepthCopy);

        const uint64_t done = bridge.submitAfterD3D11Signal(ctx4, slotIndex);
        if (done == 0) { setError(L"bridge submit failed"); return false; }
        if (!bridge.waitOnD3D11(ctx4, done)) { setError(L"D3D11 wait on D3D12 fence failed"); return false; }

        lastOutputSlot = slotIndex;
        lastDoneFenceValue = done;
        if (allowZeroCopyOutput && slot.outputSrv) {
            lastEvalZeroCopy = true;
        } else {
            context->CopyResource(dest, slot.output.d3d11.Get());
        }
        resetPending = false;
        ++evalCount;
        if (evalCount == 1) {
            wchar_t msg[256]{};
            std::swprintf(msg, 256, L"EDPE XeSS: first frame evaluated (%hs, %ux%u -> %ux%u)",
                          label, in.renderWidth, in.renderHeight, in.outputWidth, in.outputHeight);
            EdpeLog(msg);
        }
        return true;
    }
};

IntelXessEngine::IntelXessEngine() : impl_(std::make_unique<Impl>()) {}
IntelXessEngine::~IntelXessEngine() { shutdown(); }

bool IntelXessEngine::filesPresent() {
    if (GetModuleHandleW(kXessDllName) != nullptr) return true;
    const auto dir = moduleDirectory();
    if (!dir.empty()) {
        std::error_code ec;
        if (std::filesystem::exists(dir / kXessDllName, ec)) return true;
    }
    return false;
}

bool IntelXessEngine::initialize(ID3D11Device* device) { return impl_->initialize(device); }
bool IntelXessEngine::ensureBridgeReady() { return impl_->ensureBridgeReady(); }
void IntelXessEngine::releaseResources() { impl_->releaseResources(); }
void IntelXessEngine::shutdown() { impl_->shutdown(); }
bool IntelXessEngine::isReady() const { return impl_->ready; }
const wchar_t* IntelXessEngine::lastError() const { return impl_->error; }
const char* IntelXessEngine::providerLabel() const { return impl_->label; }
bool IntelXessEngine::evaluate(ID3D11DeviceContext* context, const TemporalFrameInputs& inputs,
                               ID3D11Texture2D* destination) {
    return impl_->evaluate(context, inputs, destination);
}
void IntelXessEngine::resetHistory() { impl_->resetPending = true; }
void IntelXessEngine::setAllowZeroCopyOutput(bool allow) { impl_->allowZeroCopyOutput = allow; }
bool IntelXessEngine::wasLastEvalZeroCopy() const {
    return impl_->lastEvalZeroCopy && impl_->lastOutputSlot < D3D11D3D12Bridge::kAllocatorCount;
}
ID3D11Texture2D* IntelXessEngine::latestOutputTexture() const {
    if (!wasLastEvalZeroCopy()) return nullptr;
    return impl_->slots[impl_->lastOutputSlot].output.d3d11.Get();
}
ID3D11ShaderResourceView* IntelXessEngine::latestOutputSrv() const {
    if (!wasLastEvalZeroCopy()) return nullptr;
    return impl_->slots[impl_->lastOutputSlot].outputSrv.Get();
}

bool IntelXessEngine::acquireSharedMotionDepthSlot(ID3D11DeviceContext4* ctx4,
                                                   uint32_t renderW,
                                                   uint32_t renderH,
                                                   MotionPassExternalOutputs* out) {
    if (!impl_ || !out || !ctx4 || !impl_->ready || !impl_->bridgeReady || !impl_->ctx ||
        impl_->renderW != renderW || impl_->renderH != renderH ||
        impl_->motionFmt != DXGI_FORMAT_R16G16_FLOAT) {
        return false;
    }
    const uint32_t slotIdx = impl_->bridge.nextAllocatorSlot();
    const XessSlot& slot = impl_->slots[slotIdx];
    if (!slot.motion.d3d11 || !slot.motionUav || !slot.motionSrv ||
        !slot.depth.d3d11 || !slot.depthUav || !slot.depthSrv) {
        return false;
    }
    if (!impl_->bridge.waitSlotOnD3D11(ctx4, slotIdx)) {
        return false;
    }
    out->motionTex = slot.motion.d3d11.Get();
    out->motionUav = slot.motionUav.Get();
    out->motionSrv = slot.motionSrv.Get();
    out->depthTex = slot.depth.d3d11.Get();
    out->depthUav = slot.depthUav.Get();
    out->depthSrv = slot.depthSrv.Get();
    return true;
}

bool IntelXessEngine::getLatestBridgeFrameOutputs(BridgeFrameOutputs* out) const {
    if (!out || !impl_ || !impl_->ready || !impl_->bridgeReady ||
        impl_->lastOutputSlot >= D3D11D3D12Bridge::kAllocatorCount) {
        return false;
    }
    ID3D12Device* dev12 = impl_->bridge.d3d12Device();
    const XessSlot& slot = impl_->slots[impl_->lastOutputSlot];
    if (!dev12 || !slot.output.isValid()) return false;
    out->d3d12Device = dev12;
    out->slot = impl_->lastOutputSlot;
    out->doneFence = impl_->bridge.d12ToD11Fence12();
    out->doneFenceValue = impl_->lastDoneFenceValue;
    out->motionD3D11 = slot.motion.d3d11.Get();
    out->motionD3D12 = slot.motion.d3d12.Get();
    out->depthD3D11 = slot.depth.d3d11.Get();
    out->depthD3D12 = slot.depth.d3d12.Get();
    out->outputD3D11 = slot.output.d3d11.Get();
    out->outputD3D12 = slot.output.d3d12.Get();
    return true;
}

void IntelXessEngine::recordSlotExternalFence(uint32_t slot, ID3D12Fence* fence, uint64_t value) {
    if (impl_) {
        impl_->bridge.recordSlotExternalFence(slot, fence, value);
    }
}

} // namespace edpe
