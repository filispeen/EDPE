#include "gbuffer_reactive_pass.h"
#include "gbuffer_reactive_shader.h"

#include "d3d_compile_flags.h"
#include "renderdoc_support.h"
#include "shader_cache.h"

#include <d3dcompiler.h>
#include <cstring>

namespace edpe {

bool GBufferReactivePass::initialize(ID3D11Device* device, ID3D11DeviceContext* context) {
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
    if (FAILED(edpe::compileShaderCached(kGBufferReactiveMaskShader, sizeof(kGBufferReactiveMaskShader) - 1,
            nullptr, nullptr, nullptr, "cs_main", "cs_5_0", compileFlags, 0, &csBlob, nullptr)) ||
        FAILED(device->CreateComputeShader(csBlob->GetBufferPointer(), csBlob->GetBufferSize(),
            nullptr, &computeShader_))) {
        shutdown();
        return false;
    }

    D3D11_BUFFER_DESC cbDesc{};
    cbDesc.ByteWidth = 48;
    cbDesc.Usage = D3D11_USAGE_DYNAMIC;
    cbDesc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    cbDesc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    if (FAILED(device->CreateBuffer(&cbDesc, nullptr, &constants_))) {
        shutdown();
        return false;
    }

    const uint8_t zeroByte = 0u;
    D3D11_TEXTURE2D_DESC td{};
    td.Width = 1;
    td.Height = 1;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_IMMUTABLE;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA initData{&zeroByte, 1, 1};
    if (FAILED(device->CreateTexture2D(&td, &initData, &dummyTex_)) ||
        FAILED(device->CreateShaderResourceView(dummyTex_.Get(), nullptr, &dummySrv_))) {
        shutdown();
        return false;
    }

    device_ = device;
    return true;
}

void GBufferReactivePass::onResize() {
    outUav_.Reset();
    outSrv_.Reset();
    outTex_.Reset();
    width_ = 0;
    height_ = 0;
}

void GBufferReactivePass::shutdown() {
    onResize();
    dummySrv_.Reset();
    dummyTex_.Reset();
    constants_.Reset();
    computeShader_.Reset();
    state_.Reset();
    context_.Reset();
    device_.Reset();
}

bool GBufferReactivePass::ensureOutput(uint32_t width, uint32_t height) {
    if (!device_ || width == 0 || height == 0) return false;
    if (outTex_ && outSrv_ && outUav_ && width_ == width && height_ == height) {
        return true;
    }
    onResize();

    D3D11_TEXTURE2D_DESC td{};
    td.Width = width;
    td.Height = height;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;

    if (FAILED(device_->CreateTexture2D(&td, nullptr, &outTex_)) ||
        FAILED(device_->CreateShaderResourceView(outTex_.Get(), nullptr, &outSrv_)) ||
        FAILED(device_->CreateUnorderedAccessView(outTex_.Get(), nullptr, &outUav_))) {
        onResize();
        return false;
    }
    edpe::SetD3D11DebugName(outTex_.Get(), "EDPE_GBuffer_OutReactive");
    width_ = width;
    height_ = height;
    return true;
}

bool GBufferReactivePass::dispatch(ID3D11DeviceContext* context,
                                   const GBufferFrameInputs& gbuffer,
                                   uint64_t expectedFrame,
                                   ID3D11ShaderResourceView* existingReactiveSrv,
                                   const GBufferReactiveParams& params) {
    if (!device_ || !context || !computeShader_) return false;
    if (!ensureOutput(gbuffer.width, gbuffer.height)) return false;

    const auto gate = evaluateGBufferReactiveGate(
        gbuffer, expectedFrame, gbuffer.width, gbuffer.height, params, outUav_ != nullptr);
    if (!gate.shouldRun) {
        return false;
    }

    struct ReactiveCb {
        uint32_t dims[4];
        float params[4];
        uint32_t matLayout[4];
    };
    ReactiveCb cb{};
    cb.dims[0] = gbuffer.width;
    cb.dims[1] = gbuffer.height;
    cb.dims[2] = static_cast<uint32_t>(gbuffer.encoding.normalEncoding);
    cb.dims[3] = (existingReactiveSrv != nullptr) ? 1u : 0u;
    cb.params[0] = std::clamp(params.strength, 0.0f, 1.0f);
    cb.params[1] = std::clamp(params.maxContribution, 0.0f, 1.0f);
    cb.params[2] = std::clamp(params.roughnessThreshold, 0.05f, 0.95f);
    cb.params[3] = std::clamp(params.normalGradientThreshold, 0.01f, 1.0f);
    cb.matLayout[0] = gbuffer.encoding.material.roughnessChannel & 3u;
    cb.matLayout[1] = gbuffer.encoding.material.metallicChannel & 3u;
    cb.matLayout[2] = gbuffer.encoding.material.roughnessIsPerceptual ? 1u : 0u;
    cb.matLayout[3] = (gbuffer.depthSrv != nullptr) ? 1u : 0u;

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
    ID3D11ShaderResourceView* srvs[4] = {
        gbuffer.packedNormalsSrv,
        gbuffer.materialSrv,
        gbuffer.depthSrv ? gbuffer.depthSrv : dummySrv_.Get(),
        existingReactiveSrv ? existingReactiveSrv : dummySrv_.Get(),
    };
    ID3D11UnorderedAccessView* uavs[1] = {outUav_.Get()};

    context_->CSSetShader(computeShader_.Get(), nullptr, 0);
    context_->CSSetConstantBuffers(0, 1, cbs);
    context_->CSSetShaderResources(0, 4, srvs);
    context_->CSSetUnorderedAccessViews(0, 1, uavs, nullptr);

    const UINT gx = (gbuffer.width + 7u) / 8u;
    const UINT gy = (gbuffer.height + 7u) / 8u;
    context_->Dispatch(gx, gy, 1u);

    ID3D11UnorderedAccessView* nullUav[1] = {nullptr};
    ID3D11ShaderResourceView* nullSrvs[4] = {nullptr, nullptr, nullptr, nullptr};
    ID3D11Buffer* nullCb[1] = {nullptr};
    context_->CSSetUnorderedAccessViews(0, 1, nullUav, nullptr);
    context_->CSSetShaderResources(0, 4, nullSrvs);
    context_->CSSetConstantBuffers(0, 1, nullCb);
    context_->CSSetShader(nullptr, nullptr, 0);

    context_->SwapDeviceContextState(prior.Get(), nullptr);
    return true;
}

} // namespace edpe
