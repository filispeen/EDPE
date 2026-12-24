#include "gbuffer_debug_pass.h"
#include "gbuffer_debug_shader.h"

#include "d3d_compile_flags.h"
#include "shader_cache.h"

#include <d3dcompiler.h>
#include <cstring>

namespace edpe {

bool GBufferDebugPass::initialize(ID3D11Device* device, ID3D11DeviceContext* context) {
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
    Microsoft::WRL::ComPtr<ID3DBlob> vsBlob, psBlob;
    if (FAILED(edpe::compileShaderCached(kGBufferDebugShader, sizeof(kGBufferDebugShader) - 1,
            nullptr, nullptr, nullptr, "vs_main", "vs_5_0", compileFlags, 0, &vsBlob, nullptr)) ||
        FAILED(edpe::compileShaderCached(kGBufferDebugShader, sizeof(kGBufferDebugShader) - 1,
            nullptr, nullptr, nullptr, "ps_main", "ps_5_0", compileFlags, 0, &psBlob, nullptr)) ||
        FAILED(device->CreateVertexShader(vsBlob->GetBufferPointer(), vsBlob->GetBufferSize(),
            nullptr, &vertexShader_)) ||
        FAILED(device->CreatePixelShader(psBlob->GetBufferPointer(), psBlob->GetBufferSize(),
            nullptr, &pixelShader_))) {
        shutdown();
        return false;
    }

    D3D11_SAMPLER_DESC samp{};
    samp.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
    samp.AddressU = samp.AddressV = samp.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    if (FAILED(device->CreateSamplerState(&samp, &pointSampler_))) {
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

    const uint32_t blackPixel = 0xFF000000u;
    D3D11_TEXTURE2D_DESC td{};
    td.Width = 1;
    td.Height = 1;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_IMMUTABLE;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA initData{&blackPixel, 4, 4};
    if (FAILED(device->CreateTexture2D(&td, &initData, &dummyTex_)) ||
        FAILED(device->CreateShaderResourceView(dummyTex_.Get(), nullptr, &dummySrv_))) {
        shutdown();
        return false;
    }

    device_ = device;
    return true;
}

void GBufferDebugPass::shutdown() {
    dummySrv_.Reset();
    dummyTex_.Reset();
    constants_.Reset();
    pointSampler_.Reset();
    pixelShader_.Reset();
    vertexShader_.Reset();
    state_.Reset();
    context_.Reset();
    device_.Reset();
}

bool GBufferDebugPass::render(ID3D11DeviceContext* context,
                              const GBufferFrameInputs& gbuffer,
                              ID3D11RenderTargetView* targetRtv,
                              UINT outputWidth,
                              UINT outputHeight,
                              GBufferDebugMode mode) {
    if (!device_ || !context || !targetRtv || !outputWidth || !outputHeight ||
        mode == GBufferDebugMode::Off || !gbuffer.isValid()) {
        return false;
    }

    Microsoft::WRL::ComPtr<ID3DDeviceContextState> prior;
    context_->SwapDeviceContextState(state_.Get(), &prior);

    const float cb[8] = {
        static_cast<float>(static_cast<uint32_t>(mode)),
        static_cast<float>(static_cast<uint32_t>(gbuffer.encoding.normalEncoding)),
        static_cast<float>(gbuffer.encoding.material.roughnessChannel),
        static_cast<float>(gbuffer.encoding.material.metallicChannel),
        static_cast<float>(gbuffer.encoding.material.aoChannel),
        gbuffer.encoding.material.roughnessIsPerceptual ? 1.0f : 0.0f,
        gbuffer.depthSrv ? 1.0f : 0.0f,
        0.0f,
    };
    {
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (SUCCEEDED(context_->Map(constants_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped)) && mapped.pData) {
            std::memcpy(mapped.pData, cb, sizeof(cb));
            context_->Unmap(constants_.Get(), 0);
        }
    }

    const D3D11_VIEWPORT vp{
        0.0f, 0.0f,
        static_cast<float>(outputWidth), static_cast<float>(outputHeight),
        0.0f, 1.0f
    };

    ID3D11ShaderResourceView* srvs[4] = {
        gbuffer.albedoSrv ? gbuffer.albedoSrv : dummySrv_.Get(),
        gbuffer.packedNormalsSrv ? gbuffer.packedNormalsSrv : dummySrv_.Get(),
        gbuffer.materialSrv ? gbuffer.materialSrv : dummySrv_.Get(),
        gbuffer.depthSrv ? gbuffer.depthSrv : dummySrv_.Get(),
    };
    ID3D11SamplerState* samp = pointSampler_.Get();
    ID3D11Buffer* psCb = constants_.Get();

    context_->OMSetRenderTargets(1, &targetRtv, nullptr);
    context_->RSSetViewports(1, &vp);
    context_->IASetInputLayout(nullptr);
    context_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    context_->VSSetShader(vertexShader_.Get(), nullptr, 0);
    context_->PSSetShader(pixelShader_.Get(), nullptr, 0);
    context_->PSSetConstantBuffers(0, 1, &psCb);
    context_->PSSetShaderResources(0, 4, srvs);
    context_->PSSetSamplers(0, 1, &samp);
    context_->Draw(3, 0);

    ID3D11ShaderResourceView* emptySrvs[4] = {nullptr, nullptr, nullptr, nullptr};
    context_->PSSetShaderResources(0, 4, emptySrvs);
    context_->OMSetRenderTargets(0, nullptr, nullptr);

    context_->SwapDeviceContextState(prior.Get(), nullptr);
    return true;
}

} // namespace edpe
