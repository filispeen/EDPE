#include "specular_aa_pass.h"
#include "specular_aa_shader.h"

#include "d3d_compile_flags.h"
#include "log.h"
#include "renderdoc_support.h"
#include "shader_cache.h"

#include <d3dcompiler.h>
#include <cstdio>
#include <cstring>

namespace edpe {

bool SpecularAaPass::initialize(ID3D11Device* device, ID3D11DeviceContext* context) {
    if (!device || !context || device_ ||
        device->GetFeatureLevel() < D3D_FEATURE_LEVEL_11_0 ||
        context->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE) {
        return false;
    }

    Microsoft::WRL::ComPtr<ID3D11Device1> device1;
    if (FAILED(device->QueryInterface(IID_PPV_ARGS(&device1))) ||
        FAILED(context->QueryInterface(IID_PPV_ARGS(&context_)))) {
        return false;
    }

    const auto level = device->GetFeatureLevel();
    const UINT flags = (device->GetCreationFlags() & D3D11_CREATE_DEVICE_SINGLETHREADED)
        ? D3D11_1_CREATE_DEVICE_CONTEXT_STATE_SINGLETHREADED : 0;
    if (FAILED(device1->CreateDeviceContextState(flags, &level, 1, D3D11_SDK_VERSION,
            __uuidof(ID3D11Device1), nullptr, &state_))) {
        shutdown();
        return false;
    }

    const UINT compileFlags = edpe::d3dCompileOptFlags();
    Microsoft::WRL::ComPtr<ID3DBlob> csBlob;
    if (FAILED(edpe::compileShaderCached(kSpecularAaShader, sizeof(kSpecularAaShader) - 1,
            nullptr, nullptr, nullptr, "cs_main", "cs_5_0", compileFlags, 0, &csBlob, nullptr)) ||
        FAILED(device->CreateComputeShader(csBlob->GetBufferPointer(), csBlob->GetBufferSize(),
            nullptr, &computeShader_))) {
        shutdown();
        return false;
    }

    D3D11_BUFFER_DESC cbDesc{};
    cbDesc.ByteWidth = 32;
    cbDesc.Usage = D3D11_USAGE_DYNAMIC;
    cbDesc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    cbDesc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    if (FAILED(device->CreateBuffer(&cbDesc, nullptr, &constants_))) {
        shutdown();
        return false;
    }

    const float oneDepth = 1.0f;
    D3D11_TEXTURE2D_DESC td{};
    td.Width = 1;
    td.Height = 1;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R32_FLOAT;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_IMMUTABLE;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA initData{&oneDepth, 4, 4};
    if (FAILED(device->CreateTexture2D(&td, &initData, &dummyDepthTex_)) ||
        FAILED(device->CreateShaderResourceView(dummyDepthTex_.Get(), nullptr, &dummyDepthSrv_))) {
        shutdown();
        return false;
    }

    device_ = device;
    return true;
}

void SpecularAaPass::onResize() {
    scratchUav_.Reset();
    scratchTex_.Reset();
    width_ = 0;
    height_ = 0;
    format_ = DXGI_FORMAT_UNKNOWN;
}

void SpecularAaPass::shutdown() {
    onResize();
    dummyDepthSrv_.Reset();
    dummyDepthTex_.Reset();
    constants_.Reset();
    computeShader_.Reset();
    state_.Reset();
    context_.Reset();
    device_.Reset();
    loggedResearchGate_ = false;
}

bool SpecularAaPass::ensureScratch(uint32_t width, uint32_t height, DXGI_FORMAT format) {
    if (!device_ || width == 0 || height == 0 || format != DXGI_FORMAT_R8G8B8A8_UNORM) {
        return false;
    }
    if (scratchTex_ && scratchUav_ && width_ == width && height_ == height && format_ == format) {
        return true;
    }
    onResize();

    D3D11_TEXTURE2D_DESC td{};
    td.Width = width;
    td.Height = height;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = format;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_UNORDERED_ACCESS;

    if (FAILED(device_->CreateTexture2D(&td, nullptr, &scratchTex_)) ||
        FAILED(device_->CreateUnorderedAccessView(scratchTex_.Get(), nullptr, &scratchUav_))) {
        onResize();
        return false;
    }
    edpe::SetD3D11DebugName(scratchTex_.Get(), "EDPE_SpecularAA_ScratchRTV2");
    width_ = width;
    height_ = height;
    format_ = format;
    return true;
}

bool SpecularAaPass::dispatch(ID3D11DeviceContext* context,
                              const GBufferFrameInputs& gbuffer,
                              uint64_t expectedFrame,
                              ID3D11Texture2D* liveRtv2Tex,
                              bool isLoadingOrMenu,
                              const SpecularAaParams& params) {
    if (!device_ || !context || !computeShader_ || !liveRtv2Tex) return false;

    D3D11_TEXTURE2D_DESC rtv2Desc{};
    liveRtv2Tex->GetDesc(&rtv2Desc);
    if (rtv2Desc.SampleDesc.Count != 1) return false;

    // Cobra allocates RTV2 as R8G8B8A8_TYPELESS; CopyResource between R8G8B8A8_UNORM and
    // R8G8B8A8_TYPELESS is valid in D3D11 because both belong to the same typeless family.
    const DXGI_FORMAT effectiveRtv2Format =
        (rtv2Desc.Format == DXGI_FORMAT_R8G8B8A8_TYPELESS)
            ? DXGI_FORMAT_R8G8B8A8_UNORM
            : rtv2Desc.Format;

    const auto gate = evaluateSpecularAaGate(
        gbuffer, expectedFrame, rtv2Desc.Width, rtv2Desc.Height,
        true, static_cast<uint32_t>(effectiveRtv2Format), isLoadingOrMenu, params);
    if (!gate.shouldRun) {
        return false;
    }

    if (!ensureScratch(rtv2Desc.Width, rtv2Desc.Height, effectiveRtv2Format)) {
        return false;
    }

    if (!loggedResearchGate_) {
        loggedResearchGate_ = true;
        wchar_t msg[256];
        swprintf_s(msg,
            L"EDPE: Phase 18.2b Geometric Specular AA active (opt-in Research Gate) %ux%u RTV2 fmt=%u uav=%u dxbcVerified=%u normalEnc=%u roughCh=%u",
            rtv2Desc.Width, rtv2Desc.Height,
            static_cast<unsigned>(rtv2Desc.Format),
            gbuffer.rtv2SupportsUav ? 1u : 0u,
            gbuffer.encoding.dxbcVerified ? 1u : 0u,
            static_cast<unsigned>(gbuffer.encoding.normalEncoding),
            static_cast<unsigned>(gbuffer.encoding.material.roughnessChannel));
        EdpeLog(msg);
    }

    struct SpecAaCb {
        uint32_t dims[4];
        float params[4];
    };
    SpecAaCb cb{};
    cb.dims[0] = rtv2Desc.Width;
    cb.dims[1] = rtv2Desc.Height;
    cb.dims[2] = static_cast<uint32_t>(gbuffer.encoding.normalEncoding);
    cb.dims[3] = gbuffer.encoding.material.roughnessChannel & 3u;
    cb.params[0] = std::clamp(params.varianceScale, 0.0f, 1.0f);
    cb.params[1] = std::clamp(params.maxKernelVariance, 0.0f, 1.0f);
    cb.params[2] = (gbuffer.depthSrv != nullptr) ? 1.0f : 0.0f;
    cb.params[3] = 0.0f;

    Microsoft::WRL::ComPtr<ID3DDeviceContextState> prior;
    context_->SwapDeviceContextState(state_.Get(), &prior);

    {
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (SUCCEEDED(context_->Map(constants_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped)) && mapped.pData) {
            std::memcpy(mapped.pData, &cb, sizeof(cb));
            context_->Unmap(constants_.Get(), 0);
        }
    }

    ID3D11Buffer* cbs[1] = {constants_.Get()};
    ID3D11ShaderResourceView* srvs[3] = {
        gbuffer.packedNormalsSrv,
        gbuffer.materialSrv,
        gbuffer.depthSrv ? gbuffer.depthSrv : dummyDepthSrv_.Get(),
    };
    ID3D11UnorderedAccessView* uavs[1] = {scratchUav_.Get()};

    context_->CSSetShader(computeShader_.Get(), nullptr, 0);
    context_->CSSetConstantBuffers(0, 1, cbs);
    context_->CSSetShaderResources(0, 3, srvs);
    context_->CSSetUnorderedAccessViews(0, 1, uavs, nullptr);

    const UINT gx = (rtv2Desc.Width + 7u) / 8u;
    const UINT gy = (rtv2Desc.Height + 7u) / 8u;
    context_->Dispatch(gx, gy, 1u);

    ID3D11UnorderedAccessView* nullUav[1] = {nullptr};
    ID3D11ShaderResourceView* nullSrvs[3] = {nullptr, nullptr, nullptr};
    ID3D11Buffer* nullCb[1] = {nullptr};
    context_->CSSetUnorderedAccessViews(0, 1, nullUav, nullptr);
    context_->CSSetShaderResources(0, 3, nullSrvs);
    context_->CSSetConstantBuffers(0, 1, nullCb);
    context_->CSSetShader(nullptr, nullptr, 0);

    // Copy filtered RTV2 back into Cobra's live RTV2 before Pass 23 deferred lighting reads it.
    context_->CopyResource(liveRtv2Tex, scratchTex_.Get());

    context_->SwapDeviceContextState(prior.Get(), nullptr);
    return true;
}

} // namespace edpe
