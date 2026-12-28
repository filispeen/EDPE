#include "upscaler_backend.h"
#include "context_census.h"
#include "d3d12_bridge.h"
#include "log.h"
#include "ngx_context.h"
#include "temporal_math.h"
#include "amd_fsr4_engine.h"
#include "config.h"
#include "transient_surface_pool.h"
#include "fsr4_logic.h"
#include "gpu_vendor.h"
#include "nvidia_dlss_nr_backend.h"
#include "dlss_nr_config_logic.h"

std::atomic<bool> g_is_evaluating_upscaler{false};
std::atomic<int> g_evaluating_upscaler_depth{0};
std::recursive_mutex g_scene_ctx_mutex;

#include <algorithm>
#include <cfloat>
#include <chrono>
#include <cmath>
#include <cwchar>
#include <vector>

#if defined(EDPE_ENABLE_FSR)
#include <FidelityFX/host/ffx_fsr3upscaler.h>
#include <FidelityFX/host/backends/dx11/ffx_dx11.h>
#endif

namespace edpe {

unsigned IUpscalerBackend::recommendedJitterPhaseCount(unsigned configuredBasePhases,
    uint32_t renderWidth, uint32_t renderHeight,
    uint32_t outputWidth, uint32_t outputHeight) const {
    return computeEffectiveJitterPhaseCount(configuredBasePhases, renderWidth, renderHeight, outputWidth, outputHeight);
}

// -------------------------------------------------------------------------
// NvidiaUpscalerBackend
// -------------------------------------------------------------------------

bool NvidiaUpscalerBackend::isAvailable() const {
    return NgxContext::is_dlss_available() || NgxContext::is_dlaa_available();
}

const wchar_t* NvidiaUpscalerBackend::unavailableReason() const {
    if (isAvailable()) return L"";
    return NgxContext::get_status_message();
}

bool NvidiaUpscalerBackend::isModeSupported(UpscaleMode mode) const {
    switch (mode) {
    case UpscaleMode::NativeAA:
        return NgxContext::is_dlaa_available();
    case UpscaleMode::Quality:
    case UpscaleMode::Balanced:
    case UpscaleMode::Performance:
    case UpscaleMode::UltraPerformance:
        return NgxContext::is_dlss_available();
    default:
        return false;
    }
}

bool NvidiaUpscalerBackend::initialize(ID3D11Device* device, ID3D11DeviceContext* context) {
    device_ = device;
    initialized_ = NgxContext::initialize(device, context);
    if (!initialized_) {
        device_ = nullptr;
    }
    return initialized_;
}

namespace {
DXGI_FORMAT sanitizeConcreteUavFormat(DXGI_FORMAT format) {
    switch (format) {
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:
    case DXGI_FORMAT_B8G8R8A8_UNORM:
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
    case DXGI_FORMAT_B8G8R8X8_TYPELESS:
    case DXGI_FORMAT_B8G8R8X8_UNORM:
    case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
        return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS:
        return DXGI_FORMAT_R10G10B10A2_UNORM;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS:
        return DXGI_FORMAT_R16G16B16A16_FLOAT;
    default:
        return format;
    }
}

/// Returns true if the upscaler can evaluate its UAV output straight into destinationTexture.
bool canWriteDirectOutputUav(const D3D11_TEXTURE2D_DESC& desc,
                             uint32_t expectedWidth,
                             uint32_t expectedHeight,
                             ID3D11Texture2D* destinationTexture,
                             ID3D11Texture2D* inputColor,
                             DXGI_FORMAT sanitizedFormat) {
    return destinationTexture &&
           destinationTexture != inputColor &&
           desc.Width == expectedWidth &&
           desc.Height == expectedHeight &&
           desc.SampleDesc.Count == 1 &&
           desc.Usage == D3D11_USAGE_DEFAULT &&
           (desc.BindFlags & (D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE)) ==
               (D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE) &&
           desc.Format == sanitizedFormat;
}
} // namespace

void NvidiaUpscalerBackend::shutdown() {
    outputTexture_.Reset();
    outputUav_.Reset();
    outputSrv_.Reset();
    outputDevice_ = nullptr;
    device_ = nullptr;
    outputWidth_ = 0;
    outputHeight_ = 0;
    outputFormat_ = DXGI_FORMAT_UNKNOWN;
    lastEvalDeferredOutput_ = false;
    if (initialized_) {
        NgxContext::shutdown();
        initialized_ = false;
    }
}

void NvidiaUpscalerBackend::releaseResources() {
    outputTexture_.Reset();
    outputUav_.Reset();
    outputSrv_.Reset();
    outputDevice_ = nullptr;
    outputWidth_ = 0;
    outputHeight_ = 0;
    outputFormat_ = DXGI_FORMAT_UNKNOWN;
    lastEvalDeferredOutput_ = false;
    if (initialized_) {
        NgxContext::releaseFeature();
    }
}

bool NvidiaUpscalerBackend::ensureOutputTexture(ID3D11Device* device, uint32_t width, uint32_t height, DXGI_FORMAT format) {
    const DXGI_FORMAT uavFormat = sanitizeConcreteUavFormat(format);
    if (outputTexture_ && outputUav_ && outputSrv_ && outputDevice_ == device &&
        outputWidth_ == width && outputHeight_ == height && outputFormat_ == uavFormat) {
        return true;
    }
    outputTexture_.Reset();
    outputUav_.Reset();
    outputSrv_.Reset();
    outputDevice_ = nullptr;
    outputWidth_ = 0;
    outputHeight_ = 0;
    outputFormat_ = DXGI_FORMAT_UNKNOWN;

    if (!device || !width || !height) return false;

    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = width;
    desc.Height = height;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = uavFormat;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE;

    if (FAILED(device->CreateTexture2D(&desc, nullptr, &outputTexture_))) {
        EdpeLog(L"EDPE: failed to create DLAA intermediate output texture");
        return false;
    }

    D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
    uavDesc.Format = uavFormat;
    uavDesc.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
    uavDesc.Texture2D.MipSlice = 0;

    if (FAILED(device->CreateUnorderedAccessView(outputTexture_.Get(), &uavDesc, &outputUav_))) {
        EdpeLog(L"EDPE: failed to create DLAA intermediate output UAV");
        outputTexture_.Reset();
        return false;
    }

    D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
    srvDesc.Format = uavFormat;
    srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    srvDesc.Texture2D.MostDetailedMip = 0;
    srvDesc.Texture2D.MipLevels = 1;

    if (FAILED(device->CreateShaderResourceView(outputTexture_.Get(), &srvDesc, &outputSrv_))) {
        EdpeLog(L"EDPE: failed to create DLAA intermediate output SRV");
        outputUav_.Reset();
        outputTexture_.Reset();
        return false;
    }

    outputDevice_ = device;
    outputWidth_ = width;
    outputHeight_ = height;
    outputFormat_ = uavFormat;
    return true;
}

bool NvidiaUpscalerBackend::evaluate(ID3D11DeviceContext* context,
    const TemporalFrameInputs& inputs,
    ID3D11RenderTargetView* destinationRtv,
    ID3D11Texture2D* destinationTexture) {
    (void)destinationRtv;
    lastEvalDeferredOutput_ = false;
    if (!isAvailable() || !context) return false;

    // Translate EDPE temporal conventions to NVIDIA NGX expectations.
    NvidiaDlssInputParams params{};
    const wchar_t* reason = nullptr;
    if (!translateToNvidia(inputs, &params, &reason)) {
        wchar_t message[256];
        swprintf_s(message, L"EDPE: NVIDIA input translation failed: %ls", reason ? reason : L"unknown");
        EdpeLog(message);
        return false;
    }

    if (!inputs.color) return false;

    D3D11_TEXTURE2D_DESC outDesc{};
    if (destinationTexture) {
        destinationTexture->GetDesc(&outDesc);
    } else {
        inputs.color->GetDesc(&outDesc);
    }

    const DXGI_FORMAT uavFormat = sanitizeConcreteUavFormat(outDesc.Format);
    const bool directDest = !deferCopyForSharpen_ && canWriteDirectOutputUav(
        outDesc, inputs.outputWidth, inputs.outputHeight, destinationTexture, inputs.color, uavFormat);

    TransientSurfacePool::Lease pooledOut;
    if (!directDest) {
        ID3D11Device* dev = device_;
        Microsoft::WRL::ComPtr<ID3D11Device> localDevice;
        if (!dev) {
            context->GetDevice(&localDevice);
            dev = localDevice.Get();
        }
        if (!deferCopyForSharpen_ && Config::instance().transientSurfacePoolEnabled) {
            auto& pool = TransientSurfacePool::instance();
            pooledOut = pool.acquire(dev, inputs.outputWidth, inputs.outputHeight, uavFormat,
                D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_RENDER_TARGET,
                "EDPE_UpscalerPoolOut");
            if (!pooledOut) {
                pooledOut = pool.acquire(dev, inputs.outputWidth, inputs.outputHeight, uavFormat,
                    D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS,
                    "EDPE_UpscalerPoolOut");
            }
            if (pooledOut) {
                outputTexture_.Reset();
                outputUav_.Reset();
                outputSrv_.Reset();
                outputDevice_ = nullptr;
                outputWidth_ = 0;
                outputHeight_ = 0;
                outputFormat_ = DXGI_FORMAT_UNKNOWN;
            }
        }
        if (!pooledOut && !ensureOutputTexture(dev, inputs.outputWidth, inputs.outputHeight, outDesc.Format)) {
            return false;
        }
    }

    ID3D11Texture2D* evalOut = directDest
        ? destinationTexture
        : (pooledOut ? pooledOut.texture() : outputTexture_.Get());
    ID3D11Resource* colorIn = inputs.color;
    ID3D11Resource* depthIn = inputs.depth;
    ID3D11Resource* motionIn = inputs.motionVectors;

    const UpscaleMode mode = UpscalerManager::instance().getMode();
    bool evalOk = NgxContext::evaluateDlss(context, params,
        colorIn, evalOut, depthIn, motionIn,
        inputs.renderWidth, inputs.renderHeight,
        inputs.outputWidth, inputs.outputHeight,
        mode, NgxContext::get_preset(),
        inputs.reactiveMask);

    if (!evalOk) {
        return false;
    }

    if (!directDest) {
        if (deferCopyForSharpen_ && outputSrv_) {
            lastEvalDeferredOutput_ = true;
        } else {
            ID3D11Texture2D* dest = destinationTexture ? destinationTexture : inputs.color;
            if (dest) {
                context->CopyResource(dest, evalOut);
            }
        }
    }
    return true;
}

void NvidiaUpscalerBackend::resetHistory() {
    NgxContext::set_reset_requested(true);
}

// -------------------------------------------------------------------------
// AmdUpscalerBackend
// -------------------------------------------------------------------------

namespace {

// FSR 4 runs only on AMD GPUs. Returns false and writes the reason when the adapter behind `device` is a known
// vendor other than AMD. An adapter that cannot be identified is allowed, so the engine's own probe decides.
bool adapterAllowsFsr4(ID3D11Device* device, wchar_t* reason, size_t reasonCount) {
    Microsoft::WRL::ComPtr<IDXGIDevice> dxgiDevice;
    Microsoft::WRL::ComPtr<IDXGIAdapter> adapter;
    DXGI_ADAPTER_DESC desc{};
    if (!device || FAILED(device->QueryInterface(IID_PPV_ARGS(&dxgiDevice))) ||
        FAILED(dxgiDevice->GetAdapter(&adapter)) || FAILED(adapter->GetDesc(&desc))) {
        return true;
    }
    const GpuVendor vendor = classifyGpuVendor(desc.VendorId, desc.DeviceId, desc.Description, isRunningUnderWine());
    if (vendor == GpuVendor::Amd || vendor == GpuVendor::Unknown) return true;
    swprintf_s(reason, reasonCount, L"FSR 4 needs an AMD GPU (detected %ls: %ls)", gpuVendorNameW(vendor),
               desc.Description);
    return false;
}

} // namespace

struct AmdUpscalerBackend::Impl {
    bool initialized = false;
    bool contextCreated = false;
    bool resetRequested = false;
    ID3D11Device* device = nullptr;

    Microsoft::WRL::ComPtr<ID3D11Texture2D> outputTexture;
    Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> outputUav;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> outputSrv;
    uint32_t outputWidth = 0;
    uint32_t outputHeight = 0;
    DXGI_FORMAT outputFormat = DXGI_FORMAT_UNKNOWN;
    bool deferCopyForSharpen = false;
    bool lastEvalDeferredOutput = false;
    bool lastEvalUsedFsr4 = false;
    bool lastEvalFsr4Sharpened = false;

    Microsoft::WRL::ComPtr<ID3D11Texture2D> dilatedDepthTexture;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> dilatedMotionVectorsTexture;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> reconstructedPrevNearestDepthTexture;

    uint32_t maxRenderWidth = 0;
    uint32_t maxRenderHeight = 0;
    uint32_t lastRenderWidth = 0;
    uint32_t lastRenderHeight = 0;
    uint32_t maxOutputWidth = 0;
    uint32_t maxOutputHeight = 0;
    bool currentIsHdr = false;
    bool currentDepthInfinite = false;
    std::atomic<float> velocityFactor{AmdUpscalerBackend::kDefaultVelocityFactor};
    float appliedVelocityFactor = -1.0f;
    wchar_t lastErrorReason[256]{};

    // Optional FSR 4 provider: the official FidelityFX D3D12 upscaler through the D3D11/D3D12 bridge. The D3D11
    // FSR 3.1.2 path stays the fallback.
    std::unique_ptr<Fsr4Engine> fsr4;
    ID3D11Device* fsr4Device = nullptr;
    fsr4::ProviderState fsr4State;  // selection, init and failure-gate state (pure logic, see fsr4_logic.h)
    wchar_t fsr4SkipReason[192]{};  // why FSR 4 was not probed (not an AMD GPU); empty otherwise
    bool fsr4HistoryStale = false;  // FSR 3.1.2 rendered frames since FSR 4 last did: reset FSR 4 before its next frame

    void applyVelocityFactorIfNeeded() {
#if defined(EDPE_ENABLE_FSR)
        if (!contextCreated) return;
        float vf = std::clamp(velocityFactor.load(std::memory_order_relaxed), 0.0f, 1.0f);
        if (std::fabs(vf - appliedVelocityFactor) > 1e-4f) {
            if (ffxFsr3UpscalerSetConstant(&fsrContext, FFX_FSR3UPSCALER_CONFIGURE_UPSCALE_KEY_FVELOCITYFACTOR, &vf) == FFX_OK) {
                appliedVelocityFactor = vf;
            }
        }
#endif
    }

#if defined(EDPE_ENABLE_FSR)
    std::vector<uint8_t> scratchBuffer;
    FfxInterface ffxInterface{};
    FfxFsr3UpscalerContext fsrContext{};

    static DXGI_FORMAT ffxFormatToDxgi(FfxSurfaceFormat fmt) {
        switch (fmt) {
        case FFX_SURFACE_FORMAT_R32G32B32A32_TYPELESS: return DXGI_FORMAT_R32G32B32A32_TYPELESS;
        case FFX_SURFACE_FORMAT_R32G32B32A32_UINT: return DXGI_FORMAT_R32G32B32A32_UINT;
        case FFX_SURFACE_FORMAT_R32G32B32A32_FLOAT: return DXGI_FORMAT_R32G32B32A32_FLOAT;
        case FFX_SURFACE_FORMAT_R16G16B16A16_FLOAT: return DXGI_FORMAT_R16G16B16A16_FLOAT;
        case FFX_SURFACE_FORMAT_R32G32_FLOAT: return DXGI_FORMAT_R32G32_FLOAT;
        case FFX_SURFACE_FORMAT_R32_UINT: return DXGI_FORMAT_R32_UINT;
        case FFX_SURFACE_FORMAT_R8G8B8A8_TYPELESS: return DXGI_FORMAT_R8G8B8A8_TYPELESS;
        case FFX_SURFACE_FORMAT_R8G8B8A8_UNORM: return DXGI_FORMAT_R8G8B8A8_UNORM;
        case FFX_SURFACE_FORMAT_R8G8B8A8_SNORM: return DXGI_FORMAT_R8G8B8A8_SNORM;
        case FFX_SURFACE_FORMAT_R8G8B8A8_SRGB: return DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
        case FFX_SURFACE_FORMAT_R11G11B10_FLOAT: return DXGI_FORMAT_R11G11B10_FLOAT;
        case FFX_SURFACE_FORMAT_R16G16_FLOAT: return DXGI_FORMAT_R16G16_FLOAT;
        case FFX_SURFACE_FORMAT_R16G16_UINT: return DXGI_FORMAT_R16G16_UINT;
        case FFX_SURFACE_FORMAT_R16G16_SINT: return DXGI_FORMAT_R16G16_SINT;
        case FFX_SURFACE_FORMAT_R16_FLOAT: return DXGI_FORMAT_R16_FLOAT;
        case FFX_SURFACE_FORMAT_R16_UINT: return DXGI_FORMAT_R16_UINT;
        case FFX_SURFACE_FORMAT_R16_UNORM: return DXGI_FORMAT_R16_UNORM;
        case FFX_SURFACE_FORMAT_R16_SNORM: return DXGI_FORMAT_R16_SNORM;
        case FFX_SURFACE_FORMAT_R8_UNORM: return DXGI_FORMAT_R8_UNORM;
        case FFX_SURFACE_FORMAT_R8_UINT: return DXGI_FORMAT_R8_UINT;
        case FFX_SURFACE_FORMAT_R8G8_UNORM: return DXGI_FORMAT_R8G8_UNORM;
        case FFX_SURFACE_FORMAT_R8G8_UINT: return DXGI_FORMAT_R8G8_UINT;
        case FFX_SURFACE_FORMAT_R32_FLOAT: return DXGI_FORMAT_R32_FLOAT;
        default: return DXGI_FORMAT_UNKNOWN;
        }
    }

    static bool createSharedTexture(ID3D11Device* device,
        const FfxCreateResourceDescription& createDesc,
        DXGI_FORMAT fallbackFormat,
        uint32_t fallbackW,
        uint32_t fallbackH,
        Microsoft::WRL::ComPtr<ID3D11Texture2D>* outTex) {
        if (!device || !outTex) return false;
        outTex->Reset();

        const FfxResourceDescription& resDesc = createDesc.resourceDescription;
        DXGI_FORMAT fmt = ffxFormatToDxgi(resDesc.format);
        if (fmt == DXGI_FORMAT_UNKNOWN) fmt = fallbackFormat;

        D3D11_TEXTURE2D_DESC td{};
        td.Width = (resDesc.width > 0) ? resDesc.width : fallbackW;
        td.Height = (resDesc.height > 0) ? resDesc.height : fallbackH;
        td.MipLevels = (resDesc.mipCount > 0) ? resDesc.mipCount : 1;
        td.ArraySize = 1;
        td.Format = fmt;
        td.SampleDesc.Count = 1;
        td.SampleDesc.Quality = 0;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;

        return SUCCEEDED(device->CreateTexture2D(&td, nullptr, outTex->GetAddressOf()));
    }

    static const wchar_t* getFfxErrorString(FfxErrorCode err) {
        switch (err) {
        case FFX_OK: return L"OK";
        case FFX_ERROR_INVALID_POINTER: return L"Invalid pointer";
        case FFX_ERROR_INVALID_ALIGNMENT: return L"Invalid alignment";
        case FFX_ERROR_INVALID_SIZE: return L"Invalid size";
        case FFX_EOF: return L"End of file";
        case FFX_ERROR_INVALID_PATH: return L"Invalid path";
        case FFX_ERROR_EOF: return L"EOF reached";
        case FFX_ERROR_MALFORMED_DATA: return L"Malformed data";
        case FFX_ERROR_OUT_OF_MEMORY: return L"Out of memory";
        case FFX_ERROR_INCOMPLETE_INTERFACE: return L"Incomplete interface";
        case FFX_ERROR_INVALID_ENUM: return L"Invalid enum";
        case FFX_ERROR_INVALID_ARGUMENT: return L"Invalid argument";
        case FFX_ERROR_OUT_OF_RANGE: return L"Out of range";
        case FFX_ERROR_NULL_DEVICE: return L"Null device";
        case FFX_ERROR_BACKEND_API_ERROR: return L"Backend API error";
        case FFX_ERROR_INSUFFICIENT_MEMORY: return L"Insufficient memory";
        default: return L"Unknown error";
        }
    }
#endif

    bool ensureOutputTexture(ID3D11Device* device, uint32_t width, uint32_t height, DXGI_FORMAT format) {
        if (outputTexture && outputUav && outputSrv &&
            outputWidth == width && outputHeight == height && outputFormat == format) {
            return true;
        }
        outputTexture.Reset();
        outputUav.Reset();
        outputSrv.Reset();
        outputWidth = 0;
        outputHeight = 0;
        outputFormat = DXGI_FORMAT_UNKNOWN;

        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = width;
        desc.Height = height;
        desc.MipLevels = 1;
        desc.ArraySize = 1;
        desc.Format = format;
        desc.SampleDesc.Count = 1;
        desc.SampleDesc.Quality = 0;
        desc.Usage = D3D11_USAGE_DEFAULT;
        desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_RENDER_TARGET;

        HRESULT hr = device->CreateTexture2D(&desc, nullptr, &outputTexture);
        if (FAILED(hr)) {
            swprintf_s(lastErrorReason, L"CreateTexture2D failed (HRESULT 0x%08X)", static_cast<unsigned>(hr));
            EdpeLog(L"EDPE: Failed to create AMD output texture");
            return false;
        }

        D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
        uavDesc.Format = format;
        uavDesc.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
        uavDesc.Texture2D.MipSlice = 0;
        hr = device->CreateUnorderedAccessView(outputTexture.Get(), &uavDesc, &outputUav);
        if (FAILED(hr)) {
            swprintf_s(lastErrorReason, L"CreateUnorderedAccessView failed (HRESULT 0x%08X)", static_cast<unsigned>(hr));
            EdpeLog(L"EDPE: Failed to create AMD output UAV");
            outputTexture.Reset();
            return false;
        }

        D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
        srvDesc.Format = format;
        srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        srvDesc.Texture2D.MostDetailedMip = 0;
        srvDesc.Texture2D.MipLevels = 1;
        hr = device->CreateShaderResourceView(outputTexture.Get(), &srvDesc, &outputSrv);
        if (FAILED(hr)) {
            swprintf_s(lastErrorReason, L"CreateShaderResourceView failed (HRESULT 0x%08X)", static_cast<unsigned>(hr));
            EdpeLog(L"EDPE: Failed to create AMD output SRV");
            outputUav.Reset();
            outputTexture.Reset();
            return false;
        }

        outputWidth = width;
        outputHeight = height;
        outputFormat = format;
        return true;
    }

    void destroyFsrContext() {
#if defined(EDPE_ENABLE_FSR)
        dilatedDepthTexture.Reset();
        dilatedMotionVectorsTexture.Reset();
        reconstructedPrevNearestDepthTexture.Reset();
        appliedVelocityFactor = -1.0f;
        lastRenderWidth = 0;
        lastRenderHeight = 0;
        if (contextCreated) {
            ffxFsr3UpscalerContextDestroy(&fsrContext);
            contextCreated = false;
        }
#endif
    }

    bool ensureFsrContext(ID3D11Device* device, uint32_t renderW, uint32_t renderH,
                          uint32_t outputW, uint32_t outputH, bool isHdr, bool depthInfinite) {
#if defined(EDPE_ENABLE_FSR)
        if (!device) return false;
        if (contextCreated && renderW <= maxRenderWidth && renderH <= maxRenderHeight &&
            outputW == maxOutputWidth && outputH == maxOutputHeight &&
            currentIsHdr == isHdr && currentDepthInfinite == depthInfinite &&
            dilatedDepthTexture && dilatedMotionVectorsTexture && reconstructedPrevNearestDepthTexture) {
            if (lastRenderWidth != renderW || lastRenderHeight != renderH) {
                lastRenderWidth = renderW;
                lastRenderHeight = renderH;
                resetRequested = true;
            }
            return true;
        }

        destroyFsrContext();

        maxRenderWidth = renderW;
        maxRenderHeight = renderH;
        maxOutputWidth = outputW;
        maxOutputHeight = outputH;
        currentIsHdr = isHdr;
        currentDepthInfinite = depthInfinite;

        FfxFsr3UpscalerContextDescription desc{};
        desc.flags = FFX_FSR3UPSCALER_ENABLE_DEPTH_INVERTED;
        if (depthInfinite) {
            desc.flags |= FFX_FSR3UPSCALER_ENABLE_DEPTH_INFINITE;
        }
        if (isHdr) {
            desc.flags |= FFX_FSR3UPSCALER_ENABLE_HIGH_DYNAMIC_RANGE |
                          FFX_FSR3UPSCALER_ENABLE_AUTO_EXPOSURE;
        }
        desc.maxRenderSize.width = maxRenderWidth;
        desc.maxRenderSize.height = maxRenderHeight;
        desc.maxUpscaleSize.width = maxOutputWidth;
        desc.maxUpscaleSize.height = maxOutputHeight;
        desc.backendInterface = ffxInterface;
        desc.fpMessage = [](FfxMsgType type, const wchar_t* msg) {
            if (type == FFX_MESSAGE_TYPE_ERROR) {
                wchar_t buf[512];
                swprintf_s(buf, L"EDPE FSR Error: %ls", msg ? msg : L"unknown");
                EdpeLog(buf);
            }
        };

        FfxErrorCode err = ffxFsr3UpscalerContextCreate(&fsrContext, &desc);
        if (err != FFX_OK) {
            wchar_t buf[256];
            swprintf_s(lastErrorReason, L"ffxFsr3UpscalerContextCreate failed (0x%08X: %ls)", static_cast<unsigned>(err), getFfxErrorString(err));
            swprintf_s(buf, L"EDPE: ffxFsr3UpscalerContextCreate failed (0x%08X)", static_cast<unsigned>(err));
            EdpeLog(buf);
            return false;
        }
        contextCreated = true;

        // Allocate the three shared working surfaces required by FSR 3.1.2's dilate and reprojection passes.
        // Without these textures, RegisterResourceDX11 maps null pointers to NULL resources and the dilate
        // pass discards all motion vectors, causing reprojection to read (0, 0) every frame.
        FfxFsr3UpscalerSharedResourceDescriptions sharedDescs{};
        err = ffxFsr3UpscalerGetSharedResourceDescriptions(&fsrContext, &sharedDescs);
        if (err != FFX_OK) {
            swprintf_s(lastErrorReason, L"ffxFsr3UpscalerGetSharedResourceDescriptions failed (0x%08X: %ls)", static_cast<unsigned>(err), getFfxErrorString(err));
            destroyFsrContext();
            return false;
        }

        if (!createSharedTexture(device, sharedDescs.dilatedDepth, DXGI_FORMAT_R32_FLOAT, maxRenderWidth, maxRenderHeight, &dilatedDepthTexture) ||
            !createSharedTexture(device, sharedDescs.dilatedMotionVectors, DXGI_FORMAT_R16G16_FLOAT, maxRenderWidth, maxRenderHeight, &dilatedMotionVectorsTexture) ||
            !createSharedTexture(device, sharedDescs.reconstructedPrevNearestDepth, DXGI_FORMAT_R32_UINT, maxRenderWidth, maxRenderHeight, &reconstructedPrevNearestDepthTexture)) {
            swprintf_s(lastErrorReason, L"Failed to create FSR 3.1 shared working textures");
            EdpeLog(L"EDPE: Failed to create FSR 3.1 shared working textures");
            destroyFsrContext();
            return false;
        }

        applyVelocityFactorIfNeeded();
        lastRenderWidth = renderW;
        lastRenderHeight = renderH;
        resetRequested = true;
        return true;
#else
        return false;
#endif
    }
};

AmdUpscalerBackend::AmdUpscalerBackend()
    : impl_(std::make_unique<Impl>()) {}

AmdUpscalerBackend::~AmdUpscalerBackend() {
    shutdown();
}

bool AmdUpscalerBackend::isAvailable() const {
#if defined(EDPE_ENABLE_FSR)
    return impl_ && impl_->initialized;
#else
    return false;
#endif
}

const wchar_t* AmdUpscalerBackend::unavailableReason() const {
#if defined(EDPE_ENABLE_FSR)
    if (isAvailable()) return L"";
    if (impl_ && impl_->lastErrorReason[0] != L'\0') {
        return impl_->lastErrorReason;
    }
    return L"AMD FidelityFX SDK D3D11 backend not initialized";
#else
    return L"AMD FidelityFX SDK not compiled into EDPE";
#endif
}

bool AmdUpscalerBackend::isModeSupported(UpscaleMode mode) const {
    if (!isAvailable()) return false;
    return mode == UpscaleMode::NativeAA ||
           mode == UpscaleMode::Quality ||
           mode == UpscaleMode::Balanced ||
           mode == UpscaleMode::Performance ||
           mode == UpscaleMode::UltraPerformance;
}

unsigned AmdUpscalerBackend::recommendedJitterPhaseCount(unsigned /*configuredBasePhases*/,
    uint32_t renderWidth, uint32_t renderHeight,
    uint32_t outputWidth, uint32_t outputHeight) const {
    // Match FSR 3.1.2's internal fJitterSequenceLength (ffxFsr3UpscalerGetJitterPhaseCount)
    // regardless of configuredBasePhases, because FSR3 ignores user overrides here and its
    // 4-frame LumaInstability window + lock decay depend on 8*scale^2 cycling.
    if (renderWidth == 0 || outputWidth == 0) {
        return 8u;
    }
#if defined(EDPE_ENABLE_FSR)
    const int32_t sdkPhases = ffxFsr3UpscalerGetJitterPhaseCount(
        static_cast<int32_t>(renderWidth),
        static_cast<int32_t>(outputWidth));
    return (sdkPhases >= 8) ? static_cast<unsigned>(sdkPhases) : 8u;
#else
    return computeEffectiveJitterPhaseCount(8u, renderWidth, renderHeight, outputWidth, outputHeight);
#endif
}

void AmdUpscalerBackend::setVelocityFactor(float factor) {
    if (!impl_) return;
    const float clean = std::isfinite(factor) ? std::clamp(factor, 0.0f, 1.0f) : kDefaultVelocityFactor;
    impl_->velocityFactor.store(clean, std::memory_order_relaxed);
}

float AmdUpscalerBackend::getVelocityFactor() const {
    return impl_ ? impl_->velocityFactor.load(std::memory_order_relaxed) : kDefaultVelocityFactor;
}

bool AmdUpscalerBackend::initialize(ID3D11Device* device, ID3D11DeviceContext* /*context*/) {
#if defined(EDPE_ENABLE_FSR)
    if (!impl_) impl_ = std::make_unique<Impl>();
    if (!device) {
        swprintf_s(impl_->lastErrorReason, L"D3D11 device is null (HRESULT 0x%08X)", static_cast<unsigned>(E_POINTER));
        return false;
    }

    size_t scratchSize = ffxGetScratchMemorySizeDX11(FFX_FSR3UPSCALER_CONTEXT_COUNT);
    impl_->scratchBuffer.resize(scratchSize);
    FfxDevice ffxDevice = ffxGetDeviceDX11_Fsr31(device);
    FfxErrorCode err = ffxGetInterfaceDX11(&impl_->ffxInterface, ffxDevice,
        impl_->scratchBuffer.data(), scratchSize, FFX_FSR3UPSCALER_CONTEXT_COUNT);
    if (err != FFX_OK) {
        swprintf_s(impl_->lastErrorReason, L"ffxGetInterfaceDX11 failed (0x%08X: %ls)", static_cast<unsigned>(err), Impl::getFfxErrorString(err));
        wchar_t buf[256];
        swprintf_s(buf, L"EDPE: ffxGetInterfaceDX11 failed (0x%08X)", static_cast<unsigned>(err));
        EdpeLog(buf);
        return false;
    }
    impl_->initialized = true;
    impl_->device = device;
    impl_->lastErrorReason[0] = L'\0';
    EdpeLog(L"EDPE: AMD FSR 3.1 D3D11 backend initialized successfully");

    // Optional FSR 4 path through the D3D11/D3D12 bridge; the FSR 3.1.2 path above stays the fallback.
    impl_->fsr4 = std::make_unique<Fsr4Engine>();
    impl_->fsr4Device = device;
    impl_->fsr4State.onBackendInitialize();
    // The saved selection is applied here, before the probe, so a startup on Backend=5 keeps the probed engine
    // instead of releasing it and initializing it again when the menu code applies the selection later.
    if (Config::instance().upscalerBackend == 5) impl_->fsr4State.setSelected(true);
    impl_->fsr4SkipReason[0] = L'\0';
    if (!adapterAllowsFsr4(device, impl_->fsr4SkipReason, std::size(impl_->fsr4SkipReason))) {
        wchar_t buf[256];
        swprintf_s(buf, L"EDPE: FSR 4 not probed: %ls", impl_->fsr4SkipReason);
        EdpeLog(buf);
    } else if (Fsr4Engine::filesPresent() && Config::instance().upscalerBackend == 5) {
        // Initialize FSR 4 eagerly only when selected at startup (Backend=5); otherwise defer creating
        // its D3D12 bridge/device until FSR 4 is selected or evaluated.
        tryInitFsr4();
    }
    return true;
#else
    return false;
#endif
}

bool AmdUpscalerBackend::tryInitFsr4() {
    if (impl_->fsr4State.isEngineReady()) return true;
    if (!impl_->fsr4 || !impl_->fsr4Device) return false;
    // If the D3D12 bridge and 4.x provider are already initialized (for example retrying after evaluate
    // failures), drop only the FFX context and shared textures instead of recreating ID3D12Device.
    bool ok = false;
    if (impl_->fsr4SkipReason[0] == L'\0') {
        if (impl_->fsr4->isReady()) {
            impl_->fsr4->releaseResources();
            ok = true;
        } else {
            ok = impl_->fsr4->initialize(impl_->fsr4Device);
        }
    }
    impl_->fsr4State.onInitResult(ok);
    if (ok) {
        EdpeLog(L"EDPE: FSR 4 available; the D3D11 FSR 3.1.2 path stays the fallback");
        return true;
    }
    wchar_t buf[320];
    swprintf_s(buf, L"EDPE: FSR 4 unavailable: %ls; using FSR 3.1.2", fsr4LastError());
    EdpeLog(buf);
    return false;
}

void AmdUpscalerBackend::releaseFsr4Resources() {
    if (!impl_->fsr4) return;
    impl_->fsr4->releaseResources();
}

void AmdUpscalerBackend::setFsr4Selected(bool selected) {
    if (!impl_->fsr4State.setSelected(selected)) return;  // a fresh selection of FSR 4 retries a failed initialization
    EdpeLog(selected ? L"EDPE: AMD FSR provider switched to FSR 4" : L"EDPE: AMD FSR provider switched to FSR 3.1.2");
    if (selected) {
        if (impl_->fsr4State.needsInit()) tryInitFsr4();
    } else {
        releaseFsr4Resources();
    }
    resetHistory();  // the two providers keep separate histories
}

void AmdUpscalerBackend::retryFsr4() {
    if (!impl_->fsr4State.retry()) return;
    EdpeLog(L"EDPE: retrying FSR 4 initialization");
    resetHistory();
}

std::string AmdUpscalerBackend::describeProvider() const {
    const char* version = (impl_ && impl_->fsr4) ? impl_->fsr4->providerVersion() : "4";
    return fsr4::formatProviderLabel(impl_->fsr4State.label(), version);
}

bool AmdUpscalerBackend::isFsr4Selected() const { return impl_->fsr4State.isSelected(); }

bool AmdUpscalerBackend::isFsr4Running() const {
    return impl_->fsr4State.running() && !impl_->fsr4State.isHdrFallback();
}

bool AmdUpscalerBackend::isFsr4Capable() const { return impl_->fsr4State.isCapable(); }

bool AmdUpscalerBackend::isFsr4ProbeAttempted() const { return impl_ && impl_->fsr4State.initTried(); }

bool AmdUpscalerBackend::isFsr4VendorBlocked() const { return impl_->fsr4SkipReason[0] != L'\0'; }

void AmdUpscalerBackend::setFsr4AllowZeroCopyOutput(bool allow) {
    if (impl_ && impl_->fsr4) impl_->fsr4->setAllowZeroCopyOutput(allow);
}

bool AmdUpscalerBackend::wasLastEvalFsr4ZeroCopy() const {
    return impl_ && impl_->fsr4 && impl_->fsr4->wasLastEvalZeroCopy();
}

ID3D11Texture2D* AmdUpscalerBackend::latestFsr4OutputTexture() const {
    return (impl_ && impl_->fsr4) ? impl_->fsr4->latestOutputTexture() : nullptr;
}

ID3D11ShaderResourceView* AmdUpscalerBackend::latestFsr4OutputSrv() const {
    return (impl_ && impl_->fsr4) ? impl_->fsr4->latestOutputSrv() : nullptr;
}

bool AmdUpscalerBackend::acquireSharedMotionDepthSlot(ID3D11DeviceContext4* ctx4,
    uint32_t renderWidth,
    uint32_t renderHeight,
    MotionPassExternalOutputs* out) {
    if (!impl_ || !impl_->fsr4 || !isFsr4Running()) return false;
    return impl_->fsr4->acquireSharedMotionDepthSlot(ctx4, renderWidth, renderHeight, out);
}

bool AmdUpscalerBackend::getLatestBridgeFrameOutputs(BridgeFrameOutputs* out) const {
    if (!impl_ || !impl_->fsr4 || !isFsr4Running()) return false;
    return impl_->fsr4->getLatestBridgeFrameOutputs(out);
}

void AmdUpscalerBackend::recordBridgeSlotExternalFence(uint32_t slot, ID3D12Fence* fence, uint64_t value) {
    if (impl_ && impl_->fsr4) {
        impl_->fsr4->recordSlotExternalFence(slot, fence, value);
    }
}

void AmdUpscalerBackend::setDeferCopyForSharpen(bool defer) {
    if (impl_) impl_->deferCopyForSharpen = defer;
}

ID3D11ShaderResourceView* AmdUpscalerBackend::latestUnsharpenedOutputSrv() const {
    return (impl_ && impl_->lastEvalDeferredOutput) ? impl_->outputSrv.Get() : nullptr;
}

ID3D11Texture2D* AmdUpscalerBackend::latestUnsharpenedOutputTexture() const {
    return (impl_ && impl_->lastEvalDeferredOutput) ? impl_->outputTexture.Get() : nullptr;
}

bool AmdUpscalerBackend::lastEvalAppliedSharpening() const {
    return impl_ && impl_->lastEvalUsedFsr4 && impl_->lastEvalFsr4Sharpened;
}

const wchar_t* AmdUpscalerBackend::fsr4LastError() const {
    if (impl_->fsr4SkipReason[0] != L'\0') return impl_->fsr4SkipReason;
    return impl_->fsr4 ? impl_->fsr4->lastError() : L"";
}

void AmdUpscalerBackend::shutdown() {
    if (!impl_) return;
    if (impl_->fsr4) impl_->fsr4->shutdown();
    impl_->fsr4State.onShutdown();
    impl_->fsr4Device = nullptr;
    impl_->fsr4SkipReason[0] = L'\0';
    impl_->destroyFsrContext();
    impl_->outputTexture.Reset();
    impl_->outputUav.Reset();
    impl_->outputSrv.Reset();
    impl_->lastEvalDeferredOutput = false;
    impl_->lastEvalUsedFsr4 = false;
    impl_->lastEvalFsr4Sharpened = false;
#if defined(EDPE_ENABLE_FSR)
    impl_->scratchBuffer.clear();
#endif
    impl_->device = nullptr;
    impl_->initialized = false;
    impl_->lastErrorReason[0] = L'\0';
}

void AmdUpscalerBackend::releaseResources() {
    if (!impl_) return;
    releaseFsr4Resources();
    impl_->destroyFsrContext();
    impl_->outputTexture.Reset();
    impl_->outputUav.Reset();
    impl_->outputSrv.Reset();
    impl_->outputWidth = 0;
    impl_->outputHeight = 0;
    impl_->outputFormat = DXGI_FORMAT_UNKNOWN;
    impl_->lastEvalDeferredOutput = false;
    impl_->lastEvalUsedFsr4 = false;
    impl_->lastEvalFsr4Sharpened = false;
}

bool AmdUpscalerBackend::evaluate(ID3D11DeviceContext* context,
    const TemporalFrameInputs& inputs,
    ID3D11RenderTargetView* destinationRtv,
    ID3D11Texture2D* destinationTexture) {
#if defined(EDPE_ENABLE_FSR)
    if (!isAvailable() || !context || !impl_) return false;
    impl_->lastEvalDeferredOutput = false;
    impl_->lastEvalUsedFsr4 = false;
    impl_->lastEvalFsr4Sharpened = false;

    // Initialize on first use when the startup probe did not leave the engine active (for example after a retry).
    if (impl_->fsr4State.needsInit()) tryInitFsr4();

    if (impl_->fsr4State.running() && impl_->fsr4) {
        // HDR (linear) color input is not supported by FSR 4 yet: use FSR 3.1.2 while HdrInput is on, without counting
        // these frames as failures. Whichever provider takes over has not seen the frames the other one rendered, so it
        // starts from a clean history.
        switch (impl_->fsr4State.setHdrFallback(inputs.colorIsHdr)) {
        case fsr4::ProviderState::HdrTransition::Started:
            EdpeLog(L"EDPE: FSR 4 does not support HDR color input (HdrInput=1); using FSR 3.1.2 while it is on");
            impl_->resetRequested = true;
            break;
        case fsr4::ProviderState::HdrTransition::Ended:
            impl_->fsr4HistoryStale = true;
            break;
        case fsr4::ProviderState::HdrTransition::None:
            break;
        }
    }

    if (impl_->fsr4State.running() && impl_->fsr4 && !impl_->fsr4State.isHdrFallback()) {
        ID3D11Texture2D* fsr4Dest = destinationTexture ? destinationTexture : inputs.color;
        if (impl_->fsr4HistoryStale) {
            impl_->fsr4->resetHistory();
            impl_->fsr4HistoryStale = false;
        }
        if (impl_->fsr4->evaluate(context, inputs, fsr4Dest)) {
            impl_->fsr4State.onEvaluateSuccess();
            impl_->lastEvalUsedFsr4 = true;
            impl_->lastEvalFsr4Sharpened = (inputs.sharpness > 0.0f);
            return true;
        }
        const auto failure = impl_->fsr4State.onEvaluateFailure();
        impl_->fsr4HistoryStale = true;  // FSR 3.1.2 renders the following frames until FSR 4 succeeds again
        if (failure.startedStreak) impl_->resetRequested = true;  // FSR 3.1.2 has not run since before FSR 4 took over
        if (failure.logFirstFailure) {
            wchar_t buf[320];
            swprintf_s(buf, L"EDPE: FSR 4 evaluate failed: %ls; falling back to FSR 3.1.2 for this frame",
                       impl_->fsr4->lastError());
            EdpeLog(buf);
        }
        if (failure.disabled) {
            releaseFsr4Resources();
            wchar_t buf[200];
            swprintf_s(buf, L"EDPE: FSR 4 disabled after %d consecutive failures; using FSR 3.1.2",
                       fsr4::kMaxConsecutiveFailures);
            EdpeLog(buf);
        }
        // fall through to the D3D11 FSR 3.1.2 path
    }

    AmdFsrInputParams params{};
    const wchar_t* reason = nullptr;
    if (!translateToAmd(inputs, &params, &reason)) {
        wchar_t message[256];
        swprintf_s(message, L"EDPE: AMD input translation failed: %ls", reason ? reason : L"unknown");
        EdpeLog(message);
        return false;
    }

    ID3D11Device* device = impl_->device;
    Microsoft::WRL::ComPtr<ID3D11Device> localDevice;
    if (!device) {
        context->GetDevice(&localDevice);
        device = localDevice.Get();
    }
    if (!device) return false;

    D3D11_TEXTURE2D_DESC outDesc{};
    if (destinationTexture) {
        destinationTexture->GetDesc(&outDesc);
    } else {
        inputs.color->GetDesc(&outDesc);
    }

    const DXGI_FORMAT uavFormat = sanitizeConcreteUavFormat(outDesc.Format);
    const bool directDest = !impl_->deferCopyForSharpen && canWriteDirectOutputUav(
        outDesc, inputs.outputWidth, inputs.outputHeight, destinationTexture, inputs.color, uavFormat);

    TransientSurfacePool::Lease pooledOut;
    if (!directDest) {
        if (!impl_->deferCopyForSharpen && Config::instance().transientSurfacePoolEnabled) {
            auto& pool = TransientSurfacePool::instance();
            pooledOut = pool.acquire(device, inputs.outputWidth, inputs.outputHeight, uavFormat,
                D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_RENDER_TARGET,
                "EDPE_UpscalerPoolOut");
            if (!pooledOut) {
                pooledOut = pool.acquire(device, inputs.outputWidth, inputs.outputHeight, uavFormat,
                    D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS,
                    "EDPE_UpscalerPoolOut");
            }
            if (pooledOut) {
                impl_->outputTexture.Reset();
                impl_->outputUav.Reset();
                impl_->outputSrv.Reset();
                impl_->outputWidth = 0;
                impl_->outputHeight = 0;
                impl_->outputFormat = DXGI_FORMAT_UNKNOWN;
            }
        }
        if (!pooledOut &&
            !impl_->ensureOutputTexture(device, inputs.outputWidth, inputs.outputHeight, uavFormat)) {
            return false;
        }
    }

    if (!impl_->ensureFsrContext(device, inputs.renderWidth, inputs.renderHeight,
                                 inputs.outputWidth, inputs.outputHeight, inputs.colorIsHdr, params.depthInfinite)) {
        return false;
    }
    impl_->applyVelocityFactorIfNeeded();

    FfxFsr3UpscalerDispatchDescription dispatchDesc{};
    dispatchDesc.commandList = ffxGetCommandListDX11(context);

    // Resources
    dispatchDesc.color = ffxGetResourceDX11_Fsr31(inputs.color,
        GetFfxResourceDescriptionDX11(inputs.color), L"FSR3_Color", FFX_RESOURCE_STATE_COMPUTE_READ);
    FfxResourceDescription depthDesc = GetFfxResourceDescriptionDX11(inputs.depth);
    if (depthDesc.format == FFX_SURFACE_FORMAT_UNKNOWN) {
        depthDesc.format = FFX_SURFACE_FORMAT_R32_FLOAT;
    }
    dispatchDesc.depth = ffxGetResourceDX11_Fsr31(inputs.depth,
        depthDesc, L"FSR3_Depth", FFX_RESOURCE_STATE_COMPUTE_READ);
    dispatchDesc.motionVectors = ffxGetResourceDX11_Fsr31(inputs.motionVectors,
        GetFfxResourceDescriptionDX11(inputs.motionVectors), L"FSR3_MotionVectors", FFX_RESOURCE_STATE_COMPUTE_READ);

    // Shared working surfaces required by FSR 3.1.2 dilate and reprojection passes
    dispatchDesc.dilatedDepth = ffxGetResourceDX11_Fsr31(impl_->dilatedDepthTexture.Get(),
        GetFfxResourceDescriptionDX11(impl_->dilatedDepthTexture.Get()), L"FSR3_DilatedDepth", FFX_RESOURCE_STATE_UNORDERED_ACCESS);
    dispatchDesc.dilatedMotionVectors = ffxGetResourceDX11_Fsr31(impl_->dilatedMotionVectorsTexture.Get(),
        GetFfxResourceDescriptionDX11(impl_->dilatedMotionVectorsTexture.Get()), L"FSR3_DilatedMotionVectors", FFX_RESOURCE_STATE_UNORDERED_ACCESS);
    dispatchDesc.reconstructedPrevNearestDepth = ffxGetResourceDX11_Fsr31(impl_->reconstructedPrevNearestDepthTexture.Get(),
        GetFfxResourceDescriptionDX11(impl_->reconstructedPrevNearestDepthTexture.Get()), L"FSR3_ReconstructedPrevNearestDepth", FFX_RESOURCE_STATE_UNORDERED_ACCESS);

    if (inputs.reactiveMask) {
        dispatchDesc.reactive = ffxGetResourceDX11_Fsr31(inputs.reactiveMask,
            GetFfxResourceDescriptionDX11(inputs.reactiveMask), L"FSR3_Reactive", FFX_RESOURCE_STATE_COMPUTE_READ);
    }

    ID3D11Texture2D* evalOut = directDest
        ? destinationTexture
        : (pooledOut ? pooledOut.texture() : impl_->outputTexture.Get());
    dispatchDesc.output = ffxGetResourceDX11_Fsr31(evalOut,
        GetFfxResourceDescriptionDX11(evalOut), L"FSR3_Output", FFX_RESOURCE_STATE_UNORDERED_ACCESS);

    // Jitter & Motion parameters
    dispatchDesc.jitterOffset.x = params.jitterX;
    dispatchDesc.jitterOffset.y = params.jitterY;
    dispatchDesc.motionVectorScale.x = params.motionVectorScaleX;
    dispatchDesc.motionVectorScale.y = params.motionVectorScaleY;
    dispatchDesc.renderSize.width = inputs.renderWidth;
    dispatchDesc.renderSize.height = inputs.renderHeight;
    dispatchDesc.upscaleSize.width = inputs.outputWidth;
    dispatchDesc.upscaleSize.height = inputs.outputHeight;

    // Keep FSR 3.1.2's internal RCAS disabled (known negative-output bug in 3.1.2);
    // sharpening is applied safely via EDPE's SharpenPass / UiLayer deferred sharpen.
    dispatchDesc.enableSharpening = false;
    dispatchDesc.sharpness = 0.0f;
    dispatchDesc.frameTimeDelta = params.frameTimeDeltaMs > 0.0f ? params.frameTimeDeltaMs : 16.6f;
    dispatchDesc.preExposure = 1.0f;
    dispatchDesc.reset = params.reset || impl_->resetRequested;
    impl_->resetRequested = false;

    dispatchDesc.cameraFovAngleVertical = (inputs.cameraNow.scaleY > 0.0f)
        ? (2.0f * std::atan(1.0f / inputs.cameraNow.scaleY))
        : 1.0f;
    const float nearPlane = (inputs.cameraNow.depthB > 0.0f)
        ? inputs.cameraNow.depthB
        : 0.025f;
    constexpr float kEliteSceneFarPlane = 50000.0f;
    const float farPlane = params.depthInfinite ? FLT_MAX : kEliteSceneFarPlane;
    if (params.depthInverted) {
        dispatchDesc.cameraNear = farPlane;
        dispatchDesc.cameraFar = nearPlane;
    } else {
        dispatchDesc.cameraNear = nearPlane;
        dispatchDesc.cameraFar = farPlane;
    }
    dispatchDesc.viewSpaceToMetersFactor = 1.0f;

    FfxErrorCode err;
    {
        EvaluatingUpscalerGuard evalGuard;
        err = ffxFsr3UpscalerContextDispatch(&impl_->fsrContext, &dispatchDesc);
    }
    if (err != FFX_OK) {
        swprintf_s(impl_->lastErrorReason, L"ffxFsr3UpscalerContextDispatch failed (0x%08X: %ls)", static_cast<unsigned>(err), Impl::getFfxErrorString(err));
        wchar_t buf[256];
        swprintf_s(buf, L"EDPE: ffxFsr3UpscalerContextDispatch failed (0x%08X)", static_cast<unsigned>(err));
        EdpeLog(buf);
        return false;
    }

    if (!directDest) {
        if (impl_->deferCopyForSharpen && impl_->outputSrv) {
            impl_->lastEvalDeferredOutput = true;
        } else {
            ID3D11Texture2D* dest = destinationTexture ? destinationTexture : inputs.color;
            if (dest) {
                context->CopyResource(dest, evalOut);
            }
        }
    }
    return true;
#else
    return false;
#endif
}

void AmdUpscalerBackend::resetHistory() {
    if (impl_) {
        if (impl_->fsr4) impl_->fsr4->resetHistory();
        impl_->resetRequested = true;
    }
}

// -------------------------------------------------------------------------
// TaaUpscalerBackend
// -------------------------------------------------------------------------

bool TaaUpscalerBackend::isAvailable() const {
    return pass_.isInitialized();
}

const wchar_t* TaaUpscalerBackend::unavailableReason() const {
    return pass_.isInitialized() ? L"" : L"D3D11 TAA pass not initialized";
}

bool TaaUpscalerBackend::initialize(ID3D11Device* device, ID3D11DeviceContext* context) {
    device_ = device;
    return pass_.initialize(device, context);
}

void TaaUpscalerBackend::shutdown() {
    cachedColorSrv_.Reset();
    cachedColorTex_ = nullptr;
    cachedColorW_ = cachedColorH_ = 0;
    cachedMotionSrv_.Reset();
    cachedMotionTex_ = nullptr;
    cachedMotionW_ = cachedMotionH_ = 0;
    cachedDepthSrv_.Reset();
    cachedDepthTex_ = nullptr;
    cachedDepthW_ = cachedDepthH_ = 0;
    device_ = nullptr;
    pass_.shutdown();
}

void TaaUpscalerBackend::releaseResources() {
    cachedColorSrv_.Reset();
    cachedColorTex_ = nullptr;
    cachedColorW_ = cachedColorH_ = 0;
    cachedMotionSrv_.Reset();
    cachedMotionTex_ = nullptr;
    cachedMotionW_ = cachedMotionH_ = 0;
    cachedDepthSrv_.Reset();
    cachedDepthTex_ = nullptr;
    cachedDepthW_ = cachedDepthH_ = 0;
    pass_.releaseResources();
}

bool TaaUpscalerBackend::evaluate(ID3D11DeviceContext* context,
    const TemporalFrameInputs& inputs,
    ID3D11RenderTargetView* destinationRtv,
    ID3D11Texture2D* destinationTexture) {
    if (!pass_.isInitialized() || !context || !inputs.color) {
        return false;
    }

    ID3D11Device* device = device_;
    Microsoft::WRL::ComPtr<ID3D11Device> localDevice;
    if (!device) {
        context->GetDevice(&localDevice);
        device = localDevice.Get();
    }
    if (!device) return false;

    // Resolve color SRV
    ID3D11ShaderResourceView* colorSrv = inputs.colorSrv;
    if (!colorSrv && inputs.color) {
        if (cachedColorTex_ != inputs.color || cachedColorW_ != inputs.renderWidth ||
            cachedColorH_ != inputs.renderHeight || !cachedColorSrv_) {
            cachedColorSrv_.Reset();
            cachedColorTex_ = nullptr;
            if (FAILED(device->CreateShaderResourceView(inputs.color, nullptr, &cachedColorSrv_))) {
                return false;
            }
            cachedColorTex_ = inputs.color;
            cachedColorW_ = inputs.renderWidth;
            cachedColorH_ = inputs.renderHeight;
        }
        colorSrv = cachedColorSrv_.Get();
    }

    // Resolve motion SRV
    ID3D11ShaderResourceView* motionSrv = inputs.motionSrv;
    if (!motionSrv && inputs.motionVectors) {
        if (cachedMotionTex_ != inputs.motionVectors || cachedMotionW_ != inputs.renderWidth ||
            cachedMotionH_ != inputs.renderHeight || !cachedMotionSrv_) {
            cachedMotionSrv_.Reset();
            cachedMotionTex_ = nullptr;
            if (SUCCEEDED(device->CreateShaderResourceView(inputs.motionVectors, nullptr, &cachedMotionSrv_))) {
                cachedMotionTex_ = inputs.motionVectors;
                cachedMotionW_ = inputs.renderWidth;
                cachedMotionH_ = inputs.renderHeight;
            }
        }
        motionSrv = cachedMotionSrv_.Get();
    }

    // Resolve depth SRV
    ID3D11ShaderResourceView* depthSrv = inputs.depthSrv;
    if (!depthSrv && inputs.depth) {
        if (cachedDepthTex_ != inputs.depth || cachedDepthW_ != inputs.renderWidth ||
            cachedDepthH_ != inputs.renderHeight || !cachedDepthSrv_) {
            cachedDepthSrv_.Reset();
            cachedDepthTex_ = nullptr;
            D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
            srvDesc.Format = DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
            srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
            srvDesc.Texture2D.MipLevels = 1;
            if (SUCCEEDED(device->CreateShaderResourceView(inputs.depth, &srvDesc, &cachedDepthSrv_))) {
                cachedDepthTex_ = inputs.depth;
                cachedDepthW_ = inputs.renderWidth;
                cachedDepthH_ = inputs.renderHeight;
            }
        }
        depthSrv = cachedDepthSrv_.Get();
    }

    const bool hasValidCams =
        (inputs.cameraNow.scaleX > 0.0f && inputs.cameraNow.scaleY > 0.0f &&
         inputs.cameraPrevious.scaleX > 0.0f && inputs.cameraPrevious.scaleY > 0.0f);

    return pass_.render(context,
        colorSrv,
        motionSrv,
        depthSrv,
        destinationRtv,
        destinationTexture,
        inputs.outputWidth,
        inputs.outputHeight,
        inputs.jitterX,
        inputs.jitterY,
        inputs.reset,
        inputs.renderWidth,
        inputs.renderHeight,
        inputs.prevJitterX,
        inputs.prevJitterY,
        inputs.cameraNow.depthB,
        inputs.prevDepthSrv,
        preferredOutputFormat_,
        inputs.reactiveMaskSrv,
        inputs.motionClassSrv,
        &settings_,
        inputs.colorIsHdr,
        hasValidCams ? &inputs.cameraNow : nullptr,
        hasValidCams ? &inputs.cameraPrevious : nullptr);
}

void TaaUpscalerBackend::resetHistory() {
    pass_.resetHistory();
}

unsigned TaaUpscalerBackend::recommendedJitterPhaseCount(unsigned configuredBasePhases,
    uint32_t renderWidth, uint32_t renderHeight,
    uint32_t outputWidth, uint32_t outputHeight) const {
    return computeEffectiveJitterPhaseCount(
        configuredBasePhases, renderWidth, renderHeight, outputWidth, outputHeight, 16u);
}

// -------------------------------------------------------------------------
// BasicTaaUpscalerBackend ("TAA" - classic single-pass TAA)
// -------------------------------------------------------------------------

bool BasicTaaUpscalerBackend::isAvailable() const {
    return pass_.isInitialized();
}

const wchar_t* BasicTaaUpscalerBackend::unavailableReason() const {
    return pass_.isInitialized() ? L"" : L"D3D11 TAA pass not initialized";
}

bool BasicTaaUpscalerBackend::initialize(ID3D11Device* device, ID3D11DeviceContext* context) {
    device_ = device;
    return pass_.initialize(device, context, /*basicOnly=*/true);
}

void BasicTaaUpscalerBackend::shutdown() {
    cachedColorSrv_.Reset();
    cachedColorTex_ = nullptr;
    cachedColorW_ = cachedColorH_ = 0;
    cachedMotionSrv_.Reset();
    cachedMotionTex_ = nullptr;
    cachedMotionW_ = cachedMotionH_ = 0;
    device_ = nullptr;
    pass_.shutdown();
}

void BasicTaaUpscalerBackend::releaseResources() {
    cachedColorSrv_.Reset();
    cachedColorTex_ = nullptr;
    cachedColorW_ = cachedColorH_ = 0;
    cachedMotionSrv_.Reset();
    cachedMotionTex_ = nullptr;
    cachedMotionW_ = cachedMotionH_ = 0;
    pass_.releaseResources();
}

bool BasicTaaUpscalerBackend::evaluate(ID3D11DeviceContext* context,
    const TemporalFrameInputs& inputs,
    ID3D11RenderTargetView* destinationRtv,
    ID3D11Texture2D* destinationTexture) {
    if (!pass_.isInitialized() || !context || (!inputs.color && !inputs.colorSrv)) {
        return false;
    }

    ID3D11Device* device = device_;
    Microsoft::WRL::ComPtr<ID3D11Device> localDevice;
    if (!device) {
        context->GetDevice(&localDevice);
        device = localDevice.Get();
    }
    if (!device) return false;

    ID3D11ShaderResourceView* colorSrv = inputs.colorSrv;
    if (!colorSrv && inputs.color) {
        if (cachedColorTex_ != inputs.color || cachedColorW_ != inputs.renderWidth ||
            cachedColorH_ != inputs.renderHeight || !cachedColorSrv_) {
            cachedColorSrv_.Reset();
            cachedColorTex_ = nullptr;
            if (FAILED(device->CreateShaderResourceView(inputs.color, nullptr, &cachedColorSrv_))) {
                return false;
            }
            cachedColorTex_ = inputs.color;
            cachedColorW_ = inputs.renderWidth;
            cachedColorH_ = inputs.renderHeight;
        }
        colorSrv = cachedColorSrv_.Get();
    }

    const bool useInlineMv = inputs.inlineBasicTaaMotion &&
                             inputs.depthSrv != nullptr &&
                             pass_.supportsInlineBasicMotion();
    ID3D11ShaderResourceView* motionSrv = nullptr;
    BasicTaaInlineMotionConfig inlineCfg{};
    if (useInlineMv) {
        inlineCfg.depthSrv = inputs.depthSrv;
        inlineCfg.cameraNow = inputs.cameraNow;
        inlineCfg.cameraPrevious = inputs.cameraPrevious;
        inlineCfg.zeroTranslation = inputs.inlineMotionZeroTranslation;
        inlineCfg.clampCockpit = inputs.inlineMotionClampCockpit;
        inlineCfg.inSrv = inputs.inlineMotionInSrv;
        inlineCfg.viewmodelNearScale = inputs.inlineMotionViewmodelNearScale;
    } else {
        motionSrv = inputs.motionSrv;
        if (!motionSrv && inputs.motionVectors) {
            if (cachedMotionTex_ != inputs.motionVectors || cachedMotionW_ != inputs.renderWidth ||
                cachedMotionH_ != inputs.renderHeight || !cachedMotionSrv_) {
                cachedMotionSrv_.Reset();
                cachedMotionTex_ = nullptr;
                if (SUCCEEDED(device->CreateShaderResourceView(inputs.motionVectors, nullptr, &cachedMotionSrv_))) {
                    cachedMotionTex_ = inputs.motionVectors;
                    cachedMotionW_ = inputs.renderWidth;
                    cachedMotionH_ = inputs.renderHeight;
                }
            }
            motionSrv = cachedMotionSrv_.Get();
        }
    }
    if (!useInlineMv && !motionSrv) {
        return false;
    }

    return pass_.renderBasic(context,
        colorSrv,
        motionSrv,
        destinationRtv,
        destinationTexture,
        inputs.outputWidth,
        inputs.outputHeight,
        inputs.jitterX,
        inputs.jitterY,
        inputs.reset,
        inputs.renderWidth,
        inputs.renderHeight,
        /*callerRestoresState=*/true,
        preferredOutputFormat_,
        useInlineMv ? &inlineCfg : nullptr);
}

void BasicTaaUpscalerBackend::resetHistory() {
    pass_.resetHistory();
}

unsigned BasicTaaUpscalerBackend::recommendedJitterPhaseCount(unsigned configuredBasePhases,
    uint32_t renderWidth, uint32_t renderHeight,
    uint32_t outputWidth, uint32_t outputHeight) const {
    return computeEffectiveJitterPhaseCount(
        configuredBasePhases, renderWidth, renderHeight, outputWidth, outputHeight, 8u);
}

// -------------------------------------------------------------------------
// DittoSrUpscalerBackend (Native D3D11 SM 5.0)
// -------------------------------------------------------------------------

bool DittoSrUpscalerBackend::isAvailable() const {
    return pass_.isInitialized();
}

const wchar_t* DittoSrUpscalerBackend::unavailableReason() const {
    if (pass_.isInitialized()) return L"";
    const wchar_t* err = pass_.lastError();
    return (err && err[0] != L'\0') ? err : L"DittoSR D3D11 compute shaders not initialized";
}

bool DittoSrUpscalerBackend::isModeSupported(UpscaleMode mode) const {
    switch (mode) {
    case UpscaleMode::Native:
    case UpscaleMode::NativeAA:
    case UpscaleMode::Quality:
    case UpscaleMode::Balanced:
    case UpscaleMode::Performance:
    case UpscaleMode::UltraPerformance:
        return true;
    default:
        return false;
    }
}

bool DittoSrUpscalerBackend::initialize(ID3D11Device* device, ID3D11DeviceContext* /*context*/) {
    device_ = device;
    return pass_.initialize(device);
}

void DittoSrUpscalerBackend::shutdown() {
    pass_.shutdown();
    device_ = nullptr;
}

void DittoSrUpscalerBackend::releaseResources() {
    pass_.releaseResources();
}

bool DittoSrUpscalerBackend::evaluate(ID3D11DeviceContext* context,
    const TemporalFrameInputs& inputs,
    ID3D11RenderTargetView* /*destinationRtv*/,
    ID3D11Texture2D* destinationTexture) {
    if (!isAvailable() || !context) return false;
    return pass_.evaluate(context, inputs, destinationTexture, callerRestoresState_);
}

void DittoSrUpscalerBackend::resetHistory() {
    pass_.resetHistory();
}

unsigned DittoSrUpscalerBackend::recommendedJitterPhaseCount(unsigned configuredBasePhases,
    uint32_t renderWidth, uint32_t renderHeight,
    uint32_t outputWidth, uint32_t outputHeight) const {
    return computeEffectiveJitterPhaseCount(
        configuredBasePhases, renderWidth, renderHeight, outputWidth, outputHeight, 8u);
}

// -------------------------------------------------------------------------
// IntelUpscalerBackend (Intel XeSS via D3D11/D3D12 bridge)
// -------------------------------------------------------------------------

bool IntelUpscalerBackend::isAvailable() const {
    return engine_.isReady();
}

const wchar_t* IntelUpscalerBackend::unavailableReason() const {
    if (engine_.isReady()) return L"";
    const wchar_t* err = engine_.lastError();
    if (err && err[0] != L'\0') return err;
    if (!IntelXessEngine::filesPresent()) {
        return L"libxess.dll not found beside dxgi.dll";
    }
    return L"Intel XeSS not initialized";
}

bool IntelUpscalerBackend::isModeSupported(UpscaleMode mode) const {
    switch (mode) {
    case UpscaleMode::Native:
    case UpscaleMode::NativeAA:
    case UpscaleMode::Quality:
    case UpscaleMode::Balanced:
    case UpscaleMode::Performance:
    case UpscaleMode::UltraPerformance:
        return true;
    default:
        return false;
    }
}

bool IntelUpscalerBackend::initialize(ID3D11Device* device, ID3D11DeviceContext* /*context*/) {
    device_ = device;
    if (!IntelXessEngine::filesPresent()) return false;
    return engine_.initialize(device);
}

void IntelUpscalerBackend::shutdown() {
    engine_.shutdown();
    device_ = nullptr;
}

bool IntelUpscalerBackend::evaluate(ID3D11DeviceContext* context,
    const TemporalFrameInputs& inputs,
    ID3D11RenderTargetView* /*destinationRtv*/,
    ID3D11Texture2D* destinationTexture) {
    lastEvalDeferredOutput_ = false;
    if (!isAvailable() || !context) return false;
    ID3D11Texture2D* dest = destinationTexture ? destinationTexture : inputs.color;
    const bool overrideZeroCopy = deferCopyForSharpen_ && !callerAllowZeroCopy_;
    if (overrideZeroCopy) {
        engine_.setAllowZeroCopyOutput(true);
    }
    const bool ok = engine_.evaluate(context, inputs, dest);
    if (overrideZeroCopy) {
        engine_.setAllowZeroCopyOutput(callerAllowZeroCopy_);
    }
    if (ok && deferCopyForSharpen_ && engine_.wasLastEvalZeroCopy() && engine_.latestOutputSrv()) {
        lastEvalDeferredOutput_ = true;
    }
    return ok;
}

void IntelUpscalerBackend::resetHistory() {
    engine_.resetHistory();
}

unsigned IntelUpscalerBackend::recommendedJitterPhaseCount(unsigned configuredBasePhases,
    uint32_t renderWidth, uint32_t renderHeight,
    uint32_t outputWidth, uint32_t outputHeight) const {
    return computeEffectiveJitterPhaseCount(
        configuredBasePhases, renderWidth, renderHeight, outputWidth, outputHeight, 8u);
}

// -------------------------------------------------------------------------
// UpscalerManager
// -------------------------------------------------------------------------

UpscalerManager& UpscalerManager::instance() {
    static UpscalerManager manager;
    return manager;
}

UpscalerManager::UpscalerManager() {
    diagnostics_.backend = currentBackendType_;
    diagnostics_.mode = currentMode_;
    swprintf_s(diagnostics_.statusMessage, L"Upscaler initialized: Bypass (Native)");
}

bool UpscalerManager::initialize(ID3D11Device* device, ID3D11DeviceContext* context) {
    device_ = device;
    context_ = context;

    nullBackend_.initialize(device, context);
    nvidiaBackend_.initialize(device, context);
    amdBackend_.initialize(device, context);
    taaBackend_.initialize(device, context);
    basicTaaBackend_.initialize(device, context);
    dittoSrBackend_.initialize(device, context);
    intelBackend_.initialize(device, context);
    sharpenPass_.initialize(device, context);

    if (device) {
        D3D11_QUERY_DESC disjointDesc{ D3D11_QUERY_TIMESTAMP_DISJOINT, 0 };
        D3D11_QUERY_DESC tsDesc{ D3D11_QUERY_TIMESTAMP, 0 };
        for (auto& slot : timingRing_) {
            slot = {};
            device->CreateQuery(&disjointDesc, &slot.disjoint);
            device->CreateQuery(&tsDesc, &slot.start);
            device->CreateQuery(&tsDesc, &slot.end);
        }
    }

    EdpeLog(L"EDPE: UpscalerManager initialized");
    return true;
}

void UpscalerManager::shutdown() {
    nullBackend_.shutdown();
    nvidiaBackend_.shutdown();
    amdBackend_.shutdown();
    taaBackend_.shutdown();
    basicTaaBackend_.shutdown();
    dittoSrBackend_.shutdown();
    intelBackend_.shutdown();
    sharpenPass_.shutdown();
    NvidiaDlssNrBackend::instance().shutdown();
    TransientSurfacePool::instance().reset();

    for (auto& slot : timingRing_) {
        slot = {};
    }
    timingWriteIndex_ = 0;
    lastGpuTimeMs_ = 0.0f;
    for (auto& bt : backendTiming_) {
        bt = {};
    }
    evalCount_ = 0;

    device_ = nullptr;
    context_ = nullptr;
    currentBackendType_ = UpscalerBackend::None;
    currentMode_ = UpscaleMode::Native;
    diagnostics_ = {};
    swprintf_s(diagnostics_.statusMessage, L"Upscaler shut down");
}

void UpscalerManager::releaseAllResources() {
    nullBackend_.releaseResources();
    nvidiaBackend_.releaseResources();
    amdBackend_.releaseResources();
    taaBackend_.releaseResources();
    basicTaaBackend_.releaseResources();
    dittoSrBackend_.releaseResources();
    intelBackend_.releaseResources();
    sharpenPass_.releaseResources();
    TransientSurfacePool::instance().reset();

    for (auto& slot : timingRing_) {
        slot.inFlight = false;
    }
    timingWriteIndex_ = 0;
    for (auto& bt : backendTiming_) {
        bt.slot.inFlight = false;
    }
    pendingReset_ = true;
}

IUpscalerBackend* UpscalerManager::getBackendInstance(UpscalerBackend backend) {
    switch (backend) {
    case UpscalerBackend::None:
        return &nullBackend_;
    case UpscalerBackend::NvidiaDlss:
        return &nvidiaBackend_;
    case UpscalerBackend::AmdFsr:
        return &amdBackend_;
    case UpscalerBackend::Taa:
        return &taaBackend_;
    case UpscalerBackend::BasicTaa:
        return &basicTaaBackend_;
    case UpscalerBackend::DittoSr:
        return &dittoSrBackend_;
    case UpscalerBackend::IntelXess:
        return &intelBackend_;
    default:
        return &nullBackend_;
    }
}

const IUpscalerBackend* UpscalerManager::getBackendInstance(UpscalerBackend backend) const {
    switch (backend) {
    case UpscalerBackend::None:
        return &nullBackend_;
    case UpscalerBackend::NvidiaDlss:
        return &nvidiaBackend_;
    case UpscalerBackend::AmdFsr:
        return &amdBackend_;
    case UpscalerBackend::Taa:
        return &taaBackend_;
    case UpscalerBackend::BasicTaa:
        return &basicTaaBackend_;
    case UpscalerBackend::DittoSr:
        return &dittoSrBackend_;
    case UpscalerBackend::IntelXess:
        return &intelBackend_;
    default:
        return &nullBackend_;
    }
}

bool UpscalerManager::isBackendAvailable(UpscalerBackend backend) const {
    switch (backend) {
    case UpscalerBackend::None:
        return true;
    case UpscalerBackend::NvidiaDlss:
        return nvidiaBackend_.isAvailable();
    case UpscalerBackend::AmdFsr:
        return amdBackend_.isAvailable();
    case UpscalerBackend::Taa:
        return taaBackend_.isAvailable();
    case UpscalerBackend::BasicTaa:
        return basicTaaBackend_.isAvailable();
    case UpscalerBackend::DittoSr:
        return dittoSrBackend_.isAvailable();
    case UpscalerBackend::IntelXess:
        return intelBackend_.isAvailable();
    default:
        return false;
    }
}

void UpscalerManager::setFsr4Selected(bool selected) {
    if (selected == amdBackend_.isFsr4Selected()) return;
    amdBackend_.setFsr4Selected(selected);
    pendingReset_ = true;
}

bool UpscalerManager::isFsr4Available() const {
    return amdBackend_.isAvailable() &&
           Fsr4Engine::filesPresent() &&
           !amdBackend_.isFsr4VendorBlocked() &&
           (amdBackend_.isFsr4Capable() || !amdBackend_.isFsr4ProbeAttempted());
}

const wchar_t* UpscalerManager::getFsr4UnavailableReason() const {
    if (!amdBackend_.isAvailable()) return amdBackend_.unavailableReason();
    if (amdBackend_.isFsr4VendorBlocked()) return amdBackend_.fsr4LastError();
    if (!Fsr4Engine::filesPresent()) {
        return L"amd_fidelityfx_loader_dx12.dll / amd_fidelityfx_upscaler_dx12.dll not found beside dxgi.dll (or FSR 4 not compiled in)";
    }
    if ((amdBackend_.isFsr4ProbeAttempted() && !amdBackend_.isFsr4Capable()) ||
        (amdBackend_.isFsr4Selected() && !amdBackend_.isFsr4Running())) {
        return amdBackend_.fsr4LastError();
    }
    return L"";
}

const wchar_t* UpscalerManager::getBackendUnavailableReason(UpscalerBackend backend) const {
    switch (backend) {
    case UpscalerBackend::None:
        return L"";
    case UpscalerBackend::NvidiaDlss:
        return nvidiaBackend_.unavailableReason();
    case UpscalerBackend::AmdFsr:
        return amdBackend_.unavailableReason();
    case UpscalerBackend::Taa:
        return taaBackend_.unavailableReason();
    case UpscalerBackend::BasicTaa:
        return basicTaaBackend_.unavailableReason();
    case UpscalerBackend::DittoSr:
        return dittoSrBackend_.unavailableReason();
    case UpscalerBackend::IntelXess:
        return intelBackend_.unavailableReason();
    default:
        return L"Unknown backend";
    }
}

bool UpscalerManager::setBackend(UpscalerBackend backend) {
    if (backend == currentBackendType_) return true;

    auto* instance = getBackendInstance(backend);
    if (!instance->isAvailable() ||
        (backend == UpscalerBackend::IntelXess && !intelBackend_.ensureBridgeReady())) {
        wchar_t message[256];
        swprintf_s(message, L"EDPE: cannot select upscaler backend %ls: %ls",
            getUpscalerBackendName(backend), instance->unavailableReason());
        EdpeLog(message);
        return false;
    }

    if (auto* outgoing = getBackendInstance(currentBackendType_)) {
        outgoing->releaseResources();
    }
    currentBackendType_ = backend;
    pendingReset_ = true;
    evalCount_ = 0;

    wchar_t message[128];
    swprintf_s(message, L"EDPE: upscaler backend changed to %ls", getUpscalerBackendName(backend));
    EdpeLog(message);
    return true;
}

bool UpscalerManager::setMode(UpscaleMode mode) {
    if (mode == currentMode_) return true;

    auto* instance = getBackendInstance(currentBackendType_);
    if (!instance->isModeSupported(mode)) {
        wchar_t message[160];
        swprintf_s(message, L"EDPE: mode %ls not supported by backend %ls",
            getUpscaleModeName(mode), instance->name());
        EdpeLog(message);
        return false;
    }

    currentMode_ = mode;
    pendingReset_ = true;

    wchar_t message[128];
    swprintf_s(message, L"EDPE: upscaler mode changed to %ls", getUpscaleModeName(mode));
    EdpeLog(message);
    return true;
}

namespace {
bool canZeroCopySharpenTarget(ID3D11RenderTargetView* destinationRtv,
                              ID3D11Texture2D* destinationTexture,
                              uint32_t outputWidth,
                              uint32_t outputHeight) {
    if (destinationRtv != nullptr) return true;
    if (!destinationTexture || outputWidth == 0 || outputHeight == 0) return false;
    D3D11_TEXTURE2D_DESC desc{};
    destinationTexture->GetDesc(&desc);
    return desc.SampleDesc.Count == 1 &&
           (desc.BindFlags & D3D11_BIND_RENDER_TARGET) != 0 &&
           desc.Width == outputWidth &&
           desc.Height == outputHeight;
}

struct DeferCopyForSharpenGuard {
    IUpscalerBackend* backend = nullptr;
    DeferCopyForSharpenGuard(IUpscalerBackend* b, bool enable) : backend(enable ? b : nullptr) {
        if (backend) backend->setDeferCopyForSharpen(true);
    }
    ~DeferCopyForSharpenGuard() {
        if (backend) backend->setDeferCopyForSharpen(false);
    }
};

void applyPostEvalSharpen(SharpenPass& sharpenPass,
                          ID3D11DeviceContext* context,
                          IUpscalerBackend* backend,
                          const TemporalFrameInputs& inputs,
                          ID3D11RenderTargetView* destinationRtv,
                          ID3D11Texture2D* destinationTexture,
                          bool callerRestoresState) {
    if (inputs.sharpness <= 0.0f || backend->lastEvalAppliedSharpening()) return;
    ID3D11ShaderResourceView* unsharpenedSrv = backend->latestUnsharpenedOutputSrv();
    ID3D11Texture2D* unsharpenedTex = backend->latestUnsharpenedOutputTexture();
    ID3D11Texture2D* sharpenTarget = destinationTexture ? destinationTexture : inputs.color;

    if (unsharpenedSrv != nullptr) {
        bool sharpened = false;
        if (destinationRtv != nullptr) {
            sharpened = sharpenPass.applyToRtv(
                context, unsharpenedSrv, destinationRtv,
                inputs.outputWidth, inputs.outputHeight,
                inputs.sharpness, inputs.colorIsHdr, callerRestoresState);
        } else if (destinationTexture != nullptr) {
            sharpened = sharpenPass.applyFromSrvToTexture(
                context, unsharpenedSrv, destinationTexture,
                inputs.sharpness, inputs.colorIsHdr, callerRestoresState);
        }
        if (sharpened) return;
        if (unsharpenedTex && sharpenTarget && unsharpenedTex != sharpenTarget) {
            context->CopyResource(sharpenTarget, unsharpenedTex);
        }
    }

    if (sharpenTarget &&
        !sharpenPass.apply(context, sharpenTarget, inputs.sharpness, inputs.colorIsHdr, callerRestoresState)) {
        static bool s_sharpenFailLogged = false;
        if (!s_sharpenFailLogged) {
            s_sharpenFailLogged = true;
            EdpeLog(L"EDPE: sharpen pass failed; output left unsharpened");
        }
    }
}
} // namespace

bool UpscalerManager::evaluate(ID3D11DeviceContext* context,
    const TemporalFrameInputs& inputs,
    ID3D11RenderTargetView* destinationRtv,
    ID3D11Texture2D* destinationTexture,
    bool callerRestoresState) {
    if (context) {
        Microsoft::WRL::ComPtr<ID3D11Device> evalDevice;
        context->GetDevice(&evalDevice);
        if (evalDevice && evalDevice.Get() != device_) {
            const UpscalerBackend savedBackend = currentBackendType_;
            const UpscaleMode savedMode = currentMode_;
            const uint32_t savedPreset = NgxContext::get_preset();
            wchar_t msg[192];
            swprintf_s(msg, L"EDPE: rebinding UpscalerManager from device=%p to scene device=%p",
                device_, evalDevice.Get());
            EdpeLog(msg);
            shutdown();
            NgxContext::set_preset(savedPreset);
            initialize(evalDevice.Get(), context);
            setBackend(savedBackend);
            setMode(savedMode);
        }
    }
    diagnostics_.didRun = true;
    diagnostics_.backend = currentBackendType_;
    diagnostics_.mode = currentMode_;
    diagnostics_.renderWidth = inputs.renderWidth;
    diagnostics_.renderHeight = inputs.renderHeight;
    diagnostics_.outputWidth = inputs.outputWidth;
    diagnostics_.outputHeight = inputs.outputHeight;
    diagnostics_.jitterX = inputs.jitterX;
    diagnostics_.jitterY = inputs.jitterY;
    diagnostics_.frameTimeMs = inputs.frameTimeMs;
    diagnostics_.reset = inputs.reset || pendingReset_;

    // Validate inputs.
    const wchar_t* invalidReason = nullptr;
    if (!inputs.isValid(&invalidReason)) {
        diagnostics_.success = false;
        swprintf_s(diagnostics_.statusMessage, L"Inputs invalid: %ls",
            invalidReason ? invalidReason : L"unknown");
        // Fail open: return false to preserve original output.
        return false;
    }

    // Bypass mode.
    if (currentBackendType_ == UpscalerBackend::None || currentMode_ == UpscaleMode::Native) {
        diagnostics_.success = true;
        swprintf_s(diagnostics_.statusMessage, L"Bypass active (original rendering)");
        pendingReset_ = false;
        return true;
    }

    if (!inputs.motionVectors && !inputs.motionSrv) {
        if (currentBackendType_ != UpscalerBackend::BasicTaa ||
            !inputs.inlineBasicTaaMotion ||
            !inputs.depthSrv ||
            !isBasicTaaInlineMotionSupported()) {
            diagnostics_.success = false;
            swprintf_s(diagnostics_.statusMessage, L"Inputs invalid: motion vectors resource missing");
            return false;
        }
    }

    // Evaluate active upscaler backend.
    auto* backend = getBackendInstance(currentBackendType_);
    if (diagnostics_.reset) {
        backend->resetHistory();
    }

    const bool collectTiming =
        (evalCount_ < 4) || telemetryTimingEnabled_.load(std::memory_order_relaxed);
    const bool collectStatusText =
        (evalCount_ == 0) || telemetryStatusEnabled_.load(std::memory_order_relaxed);

    // Poll oldest GPU timestamp slot non-blockingly before reusing it (or drain in-flight slots when disabled).
    auto& slot = timingRing_[timingWriteIndex_];
    if (context && slot.inFlight && slot.disjoint && slot.start && slot.end) {
        D3D11_QUERY_DATA_TIMESTAMP_DISJOINT disjointData{};
        UINT64 tStart = 0, tEnd = 0;
        if (context->GetData(slot.disjoint.Get(), &disjointData, sizeof(disjointData), D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_OK &&
            context->GetData(slot.start.Get(), &tStart, sizeof(tStart), D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_OK &&
            context->GetData(slot.end.Get(), &tEnd, sizeof(tEnd), D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_OK) {
            if (!disjointData.Disjoint && disjointData.Frequency > 0 && tEnd >= tStart) {
                lastGpuTimeMs_ = static_cast<float>(static_cast<double>(tEnd - tStart) * 1000.0 /
                    static_cast<double>(disjointData.Frequency));
            }
            slot.inFlight = false;
        }
    }

    const bool canQueryGpu = collectTiming && context && !slot.inFlight && slot.disjoint && slot.start && slot.end;
    if (canQueryGpu) {
        context->Begin(slot.disjoint.Get());
        context->End(slot.start.Get());
    }

    std::chrono::high_resolution_clock::time_point t0{};
    if (collectTiming) {
        t0 = std::chrono::high_resolution_clock::now();
    }
    // Phase 18.3b: User-staged NVIDIA DLSS 5 Neural Rendering (strictly opt-in & fail-open).
    // Zero allocations and zero extra GPU copies when [NeuralRendering] Enabled=0.
    const auto& cfg = Config::instance();
    DlssNrRuntimeConfig nrCfg{};
    if (cfg.neuralRenderingEnabled) {
        auto& nrBackend = NvidiaDlssNrBackend::instance();
        if (!nrBackend.isAvailabilityCached()) {
            std::string probePathUtf8;
            if (!cfg.neuralRenderingLibraryPath.empty()) {
                const int needed = WideCharToMultiByte(
                    CP_UTF8, 0, cfg.neuralRenderingLibraryPath.c_str(), -1, nullptr, 0, nullptr, nullptr);
                if (needed > 1) {
                    probePathUtf8.resize(static_cast<size_t>(needed - 1));
                    WideCharToMultiByte(
                        CP_UTF8, 0, cfg.neuralRenderingLibraryPath.c_str(), -1,
                        probePathUtf8.data(), needed, nullptr, nullptr);
                }
            }
            nrBackend.ensureAvailabilityCached(probePathUtf8, isRunningUnderWine());
        }
        if (nrBackend.isLibraryAvailableFast()) {
        std::string nrPathUtf8;
        if (!cfg.neuralRenderingLibraryPath.empty()) {
            const int needed = WideCharToMultiByte(
                CP_UTF8, 0, cfg.neuralRenderingLibraryPath.c_str(), -1, nullptr, 0, nullptr, nullptr);
            if (needed > 1) {
                nrPathUtf8.resize(static_cast<size_t>(needed - 1));
                WideCharToMultiByte(
                    CP_UTF8, 0, cfg.neuralRenderingLibraryPath.c_str(), -1,
                    nrPathUtf8.data(), needed, nullptr, nullptr);
            }
        }
        DlssNrConfigValues nrVals{};
        nrVals.enabled = true;
        nrVals.hookPoint = cfg.neuralRenderingHookPoint;
        nrVals.detailStability = cfg.neuralRenderingDetailStability;
        nrVals.style = cfg.neuralRenderingStyle;
        nrVals.preset = cfg.neuralRenderingPreset;
        nrVals.intensity = cfg.neuralRenderingIntensity;
        nrVals.localStructure = cfg.neuralRenderingLocalStructure;
        nrVals.localTone = cfg.neuralRenderingLocalTone;
        nrCfg = buildDlssNrRuntimeConfig(nrVals, nrPathUtf8, isRunningUnderWine());
        }
    }

    bool evalSuccess = false;
    {
        EvaluatingUpscalerGuard evalGuard;
        TemporalFrameInputs activeInputs = inputs;

        // HookPoint::Render — run DLSS 5 NR at render resolution BEFORE upscaler & strictly before UiLayer.
        if (nrCfg.enabled && nrCfg.hookPoint == DlssNrHookPoint::Render &&
            device_ && context && inputs.color && inputs.depth && inputs.motionVectors) {
            DlssNrD3D11PassInputs nrIn{};
            nrIn.device = device_;
            nrIn.context = context;
            nrIn.colorIn = inputs.color;
            nrIn.depthIn = inputs.depth;
            nrIn.motionIn = inputs.motionVectors;
            nrIn.frameIndex = inputs.gbuffer.frameIndex;
            nrIn.workWidth = inputs.renderWidth;
            nrIn.workHeight = inputs.renderHeight;
            nrIn.guideWidth = inputs.renderWidth;
            nrIn.guideHeight = inputs.renderHeight;
            nrIn.mvScaleX = inputs.motionScaleX;
            nrIn.mvScaleY = inputs.motionScaleY;
            nrIn.depthInverted = inputs.depthInverted;
            nrIn.reset = diagnostics_.reset;
            nrIn.pauseOrMenuActive = false;
            nrIn.uiLayerIsolated = true;
            std::memcpy(nrIn.worldFromView, inputs.cameraNow.worldFromView, sizeof(nrIn.worldFromView));
            nrIn.gbuffer = inputs.gbuffer;

            ID3D11Texture2D* nrColorTex = nullptr;
            ID3D11ShaderResourceView* nrColorSrv = nullptr;
            if (NvidiaDlssNrBackend::instance().executeD3D11Pass(nrIn, nrCfg, &nrColorTex, &nrColorSrv) &&
                nrColorTex != nullptr && nrColorSrv != nullptr) {
                activeInputs.color = nrColorTex;
                activeInputs.colorSrv = nrColorSrv;
            }
        }

        dittoSrBackend_.setCallerRestoresState(callerRestoresState);
        const bool nrUpscaledRequested =
            nrCfg.enabled && nrCfg.hookPoint == DlssNrHookPoint::Upscaled &&
            device_ && context && inputs.depth && inputs.motionVectors &&
            (destinationTexture != nullptr || inputs.color != nullptr);
        const bool wantZeroCopySharpen =
            !nrUpscaledRequested &&
            (inputs.sharpness > 0.0f) &&
            sharpenPass_.isInitialized() &&
            canZeroCopySharpenTarget(destinationRtv, destinationTexture, inputs.outputWidth, inputs.outputHeight);
        const bool basicDirectSharpen =
            (currentBackendType_ == UpscalerBackend::BasicTaa) &&
            wantZeroCopySharpen;
        if (basicDirectSharpen) {
            // Compute-only resolve into internal history ping-pong, then sharpen directly into destination.
            evalSuccess = backend->evaluate(context, activeInputs, nullptr, nullptr);
            if (evalSuccess) {
                ID3D11ShaderResourceView* dispSrv = basicTaaBackend_.latestDisplaySrv();
                bool sharpened = false;
                if (dispSrv) {
                    if (destinationRtv != nullptr) {
                        sharpened = sharpenPass_.applyToRtv(context, dispSrv, destinationRtv,
                            inputs.outputWidth, inputs.outputHeight, inputs.sharpness,
                            inputs.colorIsHdr, callerRestoresState);
                    } else if (destinationTexture != nullptr) {
                        sharpened = sharpenPass_.applyFromSrvToTexture(context, dispSrv, destinationTexture,
                            inputs.sharpness, inputs.colorIsHdr, callerRestoresState);
                    }
                }
                if (!sharpened) {
                    static bool s_sharpenFailLogged = false;
                    if (!s_sharpenFailLogged) {
                        s_sharpenFailLogged = true;
                        EdpeLog(L"EDPE: sharpen pass failed on direct Classic TAA; blitting unsharpened output");
                    }
                    if (destinationRtv != nullptr) {
                        basicTaaBackend_.blitLatestToRtv(context, destinationRtv,
                            inputs.outputWidth, inputs.outputHeight, callerRestoresState);
                    } else if (destinationTexture != nullptr && basicTaaBackend_.latestDisplayTexture()) {
                        context->CopyResource(destinationTexture, basicTaaBackend_.latestDisplayTexture());
                    }
                }
            }
        } else {
            const bool externalSharpen =
                (currentBackendType_ != UpscalerBackend::Taa) &&
                (currentBackendType_ != UpscalerBackend::DittoSr) &&
                wantZeroCopySharpen;
            DeferCopyForSharpenGuard deferGuard(backend, externalSharpen);
            evalSuccess = backend->evaluate(context, activeInputs, destinationRtv, destinationTexture);

            // HookPoint::Upscaled — run DLSS 5 NR at output resolution AFTER upscaler & strictly before UiLayer.
            bool nrUpscaledApplied = false;
            ID3D11Texture2D* upscaledTarget = destinationTexture ? destinationTexture : inputs.color;
            if (evalSuccess && nrUpscaledRequested && upscaledTarget) {
                DlssNrD3D11PassInputs nrIn{};
                nrIn.device = device_;
                nrIn.context = context;
                nrIn.colorIn = upscaledTarget;
                nrIn.depthIn = inputs.depth;
                nrIn.motionIn = inputs.motionVectors;
                nrIn.frameIndex = inputs.gbuffer.frameIndex;
                nrIn.workWidth = inputs.outputWidth;
                nrIn.workHeight = inputs.outputHeight;
                nrIn.guideWidth = inputs.renderWidth;
                nrIn.guideHeight = inputs.renderHeight;
                // Pass guide motion scale directly: DLSSNR.MVecSubrectWidth/Height already tells
                // the model the guide resolution, so multiplying by output/render double-scales MVs.
                nrIn.mvScaleX = inputs.motionScaleX;
                nrIn.mvScaleY = inputs.motionScaleY;
                nrIn.depthInverted = inputs.depthInverted;
                nrIn.reset = diagnostics_.reset;
                nrIn.pauseOrMenuActive = false;
                nrIn.uiLayerIsolated = true;
                std::memcpy(nrIn.worldFromView, inputs.cameraNow.worldFromView, sizeof(nrIn.worldFromView));
                nrIn.gbuffer = inputs.gbuffer;

                ID3D11Texture2D* nrColorTex = nullptr;
                ID3D11ShaderResourceView* nrColorSrv = nullptr;
                if (NvidiaDlssNrBackend::instance().executeD3D11Pass(nrIn, nrCfg, &nrColorTex, &nrColorSrv) &&
                    nrColorTex != nullptr) {
                    context->CopyResource(upscaledTarget, nrColorTex);
                    nrUpscaledApplied = true;
                }
            }

            if (evalSuccess &&
                currentBackendType_ != UpscalerBackend::Taa &&
                currentBackendType_ != UpscalerBackend::DittoSr) {
                if (nrUpscaledApplied) {
                    if (inputs.sharpness > 0.0f && upscaledTarget &&
                        !sharpenPass_.apply(context, upscaledTarget, inputs.sharpness, inputs.colorIsHdr, callerRestoresState)) {
                        static bool s_nrSharpenFailLogged = false;
                        if (!s_nrSharpenFailLogged) {
                            s_nrSharpenFailLogged = true;
                            EdpeLog(L"EDPE: sharpen pass failed after DLSS 5 NR; output left unsharpened");
                        }
                    }
                } else {
                    applyPostEvalSharpen(sharpenPass_, context, backend, activeInputs,
                        destinationRtv, destinationTexture, callerRestoresState);
                }
            }
        }
    }
    if (evalSuccess) {
        ++evalCount_;
    }

    if (canQueryGpu) {
        context->End(slot.end.Get());
        context->End(slot.disjoint.Get());
        slot.inFlight = true;
        timingWriteIndex_ = (timingWriteIndex_ + 1) % kTimingRingSize;
    }

    if (collectTiming) {
        auto t1 = std::chrono::high_resolution_clock::now();
        const float cpuTimeMs = std::chrono::duration<float, std::milli>(t1 - t0).count();
        diagnostics_.gpuTimeMs = (lastGpuTimeMs_ > 0.0f) ? lastGpuTimeMs_ : cpuTimeMs;
    } else if (lastGpuTimeMs_ > 0.0f) {
        diagnostics_.gpuTimeMs = lastGpuTimeMs_;
    }
    diagnostics_.success = evalSuccess;

    if (!evalSuccess) {
        const wchar_t* reason = backend->unavailableReason();
        if (reason && reason[0] != L'\0') {
            swprintf_s(diagnostics_.statusMessage, L"Evaluation failed on %ls (%ls)",
                backend->name(), reason);
        } else {
            swprintf_s(diagnostics_.statusMessage, L"Evaluation failed on %ls; falling back to original output",
                backend->name());
        }
        wchar_t message[256];
        swprintf_s(message, L"EDPE: %ls evaluate failed; failing open", backend->name());
        EdpeLog(message);
        return false;
    }

    static unsigned s_eval_log_count = 0;
    if (++s_eval_log_count == 1) {
        wchar_t message[256];
        swprintf_s(message, L"EDPE: %ls reconstructed %ux%u -> %ux%u in %.3f ms (#%u)",
            backend->name(), inputs.renderWidth, inputs.renderHeight,
            inputs.outputWidth, inputs.outputHeight, diagnostics_.gpuTimeMs, s_eval_log_count);
        EdpeLog(message);
    }

    if (collectStatusText) {
        swprintf_s(diagnostics_.statusMessage, L"Reconstructed (%ux%u -> %ux%u) %.3f ms",
            inputs.renderWidth, inputs.renderHeight, inputs.outputWidth, inputs.outputHeight,
            diagnostics_.gpuTimeMs);
    }
    pendingReset_ = false;
    return true;
}

bool UpscalerManager::evaluateBackend(UpscalerBackend backendType,
    ID3D11DeviceContext* context,
    const TemporalFrameInputs& inputs,
    ID3D11RenderTargetView* destinationRtv,
    ID3D11Texture2D* destinationTexture) {
    if (backendType == UpscalerBackend::None || !isBackendAvailable(backendType)) {
        return false;
    }
    auto* backend = getBackendInstance(backendType);
    if (!backend) return false;
    if (!backend->isModeSupported(currentMode_)) return false;
    if (!inputs.motionVectors && !inputs.motionSrv &&
        (backendType != UpscalerBackend::BasicTaa ||
         !inputs.inlineBasicTaaMotion ||
         !inputs.depthSrv ||
         !isBasicTaaInlineMotionSupported())) {
        return false;
    }

    if (inputs.reset) {
        backend->resetHistory();
    }

    // Non-blocking per-backend GPU timing so each comparison image can show its own cost.
    BackendTiming* bt = nullptr;
    const auto backendIdx = static_cast<size_t>(backendType);
    if (context && device_ && backendIdx < kBackendCount) {
        bt = &backendTiming_[backendIdx];
        if (!bt->slot.disjoint) {
            D3D11_QUERY_DESC disjointDesc{ D3D11_QUERY_TIMESTAMP_DISJOINT, 0 };
            D3D11_QUERY_DESC tsDesc{ D3D11_QUERY_TIMESTAMP, 0 };
            device_->CreateQuery(&disjointDesc, &bt->slot.disjoint);
            device_->CreateQuery(&tsDesc, &bt->slot.start);
            device_->CreateQuery(&tsDesc, &bt->slot.end);
        }
        if (bt->slot.inFlight && bt->slot.disjoint && bt->slot.start && bt->slot.end) {
            D3D11_QUERY_DATA_TIMESTAMP_DISJOINT disjointData{};
            UINT64 tStart = 0, tEnd = 0;
            if (context->GetData(bt->slot.disjoint.Get(), &disjointData, sizeof(disjointData), D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_OK &&
                context->GetData(bt->slot.start.Get(), &tStart, sizeof(tStart), D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_OK &&
                context->GetData(bt->slot.end.Get(), &tEnd, sizeof(tEnd), D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_OK) {
                if (!disjointData.Disjoint && disjointData.Frequency > 0 && tEnd >= tStart) {
                    bt->lastMs = static_cast<float>(static_cast<double>(tEnd - tStart) * 1000.0 /
                        static_cast<double>(disjointData.Frequency));
                }
                bt->slot.inFlight = false;
            }
        }
    }
    const bool canQueryGpu = bt && !bt->slot.inFlight && bt->slot.disjoint && bt->slot.start && bt->slot.end;
    if (canQueryGpu) {
        context->Begin(bt->slot.disjoint.Get());
        context->End(bt->slot.start.Get());
    }

    bool evalSuccess = false;
    {
        EvaluatingUpscalerGuard evalGuard;
        dittoSrBackend_.setCallerRestoresState(false);
        const bool externalSharpen =
            (inputs.sharpness > 0.0f) &&
            (backendType != UpscalerBackend::Taa) &&
            (backendType != UpscalerBackend::DittoSr) &&
            sharpenPass_.isInitialized() &&
            canZeroCopySharpenTarget(destinationRtv, destinationTexture, inputs.outputWidth, inputs.outputHeight);
        DeferCopyForSharpenGuard deferGuard(backend, externalSharpen);
        evalSuccess = backend->evaluate(context, inputs, destinationRtv, destinationTexture);
        if (evalSuccess &&
            backendType != UpscalerBackend::Taa &&
            backendType != UpscalerBackend::DittoSr) {
            applyPostEvalSharpen(sharpenPass_, context, backend, inputs,
                destinationRtv, destinationTexture, /*callerRestoresState=*/false);
        }
    }
    if (canQueryGpu) {
        context->End(bt->slot.end.Get());
        context->End(bt->slot.disjoint.Get());
        bt->slot.inFlight = true;
    }
    return evalSuccess;
}

bool UpscalerManager::applySharpenToRtv(ID3D11DeviceContext* context,
    ID3D11ShaderResourceView* sourceSrv,
    ID3D11RenderTargetView* targetRtv,
    uint32_t width, uint32_t height,
    float sharpness, bool hdr,
    bool callerRestoresState) {
    EvaluatingUpscalerGuard evalGuard;
    return sharpenPass_.applyToRtv(
        context, sourceSrv, targetRtv, width, height, sharpness, hdr, callerRestoresState);
}

bool UpscalerManager::isBackendModeSupported(UpscalerBackend backendType) const {
    if (backendType == UpscalerBackend::None || !isBackendAvailable(backendType)) {
        return false;
    }
    switch (backendType) {
    case UpscalerBackend::NvidiaDlss:
        return nvidiaBackend_.isModeSupported(currentMode_);
    case UpscalerBackend::AmdFsr:
        return amdBackend_.isModeSupported(currentMode_);
    case UpscalerBackend::Taa:
        return taaBackend_.isModeSupported(currentMode_);
    case UpscalerBackend::BasicTaa:
        return basicTaaBackend_.isModeSupported(currentMode_);
    case UpscalerBackend::DittoSr:
        return dittoSrBackend_.isModeSupported(currentMode_);
    case UpscalerBackend::IntelXess:
        return intelBackend_.isModeSupported(currentMode_);
    default:
        return false;
    }
}

void UpscalerManager::resetBackendHistory(UpscalerBackend backendType) {
    if (backendType == UpscalerBackend::None) return;
    if (auto* backend = getBackendInstance(backendType)) {
        backend->resetHistory();
    }
}

unsigned UpscalerManager::getRecommendedJitterPhaseCount(unsigned configuredBasePhases,
    uint32_t renderWidth, uint32_t renderHeight,
    uint32_t outputWidth, uint32_t outputHeight) const {
    return getBackendInstance(currentBackendType_)->recommendedJitterPhaseCount(
        configuredBasePhases, renderWidth, renderHeight, outputWidth, outputHeight);
}

void UpscalerManager::setFsrVelocityFactor(float factor) {
    amdBackend_.setVelocityFactor(factor);
}

float UpscalerManager::getFsrVelocityFactor() const {
    return amdBackend_.getVelocityFactor();
}

bool UpscalerManager::acquireSharedMotionDepthSlot(ID3D11DeviceContext4* ctx4,
    uint32_t renderWidth,
    uint32_t renderHeight,
    MotionPassExternalOutputs* out) {
    if (!ctx4 || !out || !isReconstructionActive()) return false;
    auto* backend = getBackendInstance(currentBackendType_);
    return backend ? backend->acquireSharedMotionDepthSlot(ctx4, renderWidth, renderHeight, out) : false;
}

bool UpscalerManager::getLatestBridgeFrameOutputs(BridgeFrameOutputs* out) const {
    if (!out || !isReconstructionActive()) return false;
    const auto* backend = getBackendInstance(currentBackendType_);
    return backend ? backend->getLatestBridgeFrameOutputs(out) : false;
}

void UpscalerManager::recordBridgeSlotExternalFence(uint32_t slot, ID3D12Fence* fence, uint64_t value) {
    if (!isReconstructionActive()) return;
    if (auto* backend = getBackendInstance(currentBackendType_)) {
        backend->recordBridgeSlotExternalFence(slot, fence, value);
    }
}

} // namespace edpe