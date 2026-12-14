#include "ui_composite_pass.h"
#include <cstring>
#include "ui_composite_shader.h"

#include "d3d_compile_flags.h"
#include <cstdint>
#include <d3dcompiler.h>
#include "shader_cache.h"

namespace edpe {

namespace {

struct CompositeParams {
    float renderSize[2];
    float renderTexel[2];
    float outputSize[2];
    float outputTexel[2];
    float flags[4]; // x: isHdr (1.0f = HDR, 0.0f = LDR), y: isNativeRes, z: preserveUi, w: isNativeHud
};

} // namespace

bool UiCompositePass::initialize(ID3D11Device* device, ID3D11DeviceContext* context) {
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
        return false;
    }

    const UINT compileFlags = edpe::d3dCompileOptFlags();
    Microsoft::WRL::ComPtr<ID3DBlob> vertexCode, pixelCode;
    if (FAILED(edpe::compileShaderCached(kUiCompositeShader, sizeof(kUiCompositeShader) - 1, nullptr, nullptr,
            nullptr, "vs_main", "vs_5_0", compileFlags, 0, &vertexCode, nullptr)) ||
        FAILED(edpe::compileShaderCached(kUiCompositeShader, sizeof(kUiCompositeShader) - 1, nullptr, nullptr,
            nullptr, "ps_main", "ps_5_0", compileFlags, 0, &pixelCode, nullptr)) ||
        FAILED(device->CreateVertexShader(vertexCode->GetBufferPointer(),
            vertexCode->GetBufferSize(), nullptr, &vertexShader_)) ||
        FAILED(device->CreatePixelShader(pixelCode->GetBufferPointer(),
            pixelCode->GetBufferSize(), nullptr, &pixelShader_))) {
        return false;
    }

    D3D11_SAMPLER_DESC sampDesc{};
    sampDesc.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sampDesc.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
    sampDesc.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
    sampDesc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sampDesc.ComparisonFunc = D3D11_COMPARISON_NEVER;
    sampDesc.MinLOD = 0.0f;
    sampDesc.MaxLOD = D3D11_FLOAT32_MAX;
    if (FAILED(device->CreateSamplerState(&sampDesc, &linearSampler_))) {
        return false;
    }

    D3D11_BUFFER_DESC bufDesc{};
    bufDesc.ByteWidth = sizeof(CompositeParams);
    bufDesc.Usage = D3D11_USAGE_DYNAMIC;
    bufDesc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    bufDesc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    if (FAILED(device->CreateBuffer(&bufDesc, nullptr, &constantBuffer_))) {
        return false;
    }

    D3D11_TEXTURE2D_DESC dummyDesc{};
    dummyDesc.Width = dummyDesc.Height = 1;
    dummyDesc.MipLevels = dummyDesc.ArraySize = 1;
    dummyDesc.Format = DXGI_FORMAT_R8_UNORM;
    dummyDesc.SampleDesc.Count = 1;
    dummyDesc.Usage = D3D11_USAGE_DEFAULT;
    dummyDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    const uint8_t zero = 0;
    D3D11_SUBRESOURCE_DATA dummyInit{&zero, sizeof(uint8_t), 0};
    if (FAILED(device->CreateTexture2D(&dummyDesc, &dummyInit, &dummyMaskTex_)) ||
        FAILED(device->CreateShaderResourceView(dummyMaskTex_.Get(), nullptr, &dummyMaskSrv_))) {
        return false;
    }

    device_ = device;
    return true;
}

bool UiCompositePass::composite(ID3D11DeviceContext* /*context*/,
    ID3D11ShaderResourceView* dlssReconstruction,
    ID3D11ShaderResourceView* gameBackbufferWithUi,
    ID3D11ShaderResourceView* lowResWorld,
    ID3D11ShaderResourceView* hudMask,
    ID3D11RenderTargetView* targetBackbufferRtv,
    UINT outputWidth, UINT outputHeight,
    UINT renderWidth, UINT renderHeight,
    bool isHdr,
    bool preserveUi,
    ID3D11ShaderResourceView* hudTonemapped) {
    if (!device_ || !context_ || !dlssReconstruction || !targetBackbufferRtv ||
        !outputWidth || !outputHeight || !renderWidth || !renderHeight) {
        return false;
    }
    if (preserveUi && (!gameBackbufferWithUi ||
        !lowResWorld)) {
        return false;
    }

    float nativeHudFlag = 0.0f;
    if (hudMask) {
        Microsoft::WRL::ComPtr<ID3D11Resource> maskRes;
        hudMask->GetResource(&maskRes);
        if (maskRes) {
            Microsoft::WRL::ComPtr<ID3D11Texture2D> maskTex;
            if (SUCCEEDED(maskRes.As(&maskTex))) {
                D3D11_TEXTURE2D_DESC md{};
                maskTex->GetDesc(&md);
                if (md.Format == DXGI_FORMAT_R11G11B10_FLOAT ||
                    md.Format == DXGI_FORMAT_R16G16B16A16_FLOAT ||
                    md.Format == DXGI_FORMAT_R16G16B16A16_TYPELESS) {
                    const bool isOutputSized = (md.Width == outputWidth && md.Height == outputHeight);
                    if (hudTonemapped) {
                        nativeHudFlag = isOutputSized ? 3.0f : 4.0f;
                    } else {
                        nativeHudFlag = isOutputSized ? 1.0f : 2.0f;
                    }
                }
            }
        }
    }

    CompositeParams params{};
    params.renderSize[0] = static_cast<float>(renderWidth);
    params.renderSize[1] = static_cast<float>(renderHeight);
    params.renderTexel[0] = 1.0f / static_cast<float>(renderWidth);
    params.renderTexel[1] = 1.0f / static_cast<float>(renderHeight);
    params.outputSize[0] = static_cast<float>(outputWidth);
    params.outputSize[1] = static_cast<float>(outputHeight);
    params.outputTexel[0] = 1.0f / static_cast<float>(outputWidth);
    params.outputTexel[1] = 1.0f / static_cast<float>(outputHeight);
    params.flags[0] = isHdr ? 1.0f : 0.0f;
    params.flags[1] = (renderWidth == outputWidth && renderHeight == outputHeight) ? 1.0f : 0.0f;
    params.flags[2] = preserveUi ? 1.0f : 0.0f;
    params.flags[3] = nativeHudFlag;

    {
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (SUCCEEDED(context_->Map(constantBuffer_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped)) && mapped.pData) {
            std::memcpy(mapped.pData, &params, sizeof(params));
            context_->Unmap(constantBuffer_.Get(), 0);
        }
    }

    Microsoft::WRL::ComPtr<ID3DDeviceContextState> prior;
    context_->SwapDeviceContextState(state_.Get(), &prior);

    auto* rtv = targetBackbufferRtv;
    auto* activeHudMask = hudMask ? hudMask : dummyMaskSrv_.Get();
    auto* activeHudTonemapped = (hudMask && hudTonemapped) ? hudTonemapped : dummyMaskSrv_.Get();
    auto* activeGameBackbuffer = (!preserveUi || !gameBackbufferWithUi) ? dlssReconstruction : gameBackbufferWithUi;
    auto* activeLowResWorld = (!preserveUi || !lowResWorld) ? dlssReconstruction : lowResWorld;
    ID3D11ShaderResourceView* srvs[5] = {
        dlssReconstruction,
        activeGameBackbuffer,
        activeLowResWorld,
        activeHudMask,
        activeHudTonemapped
    };
    ID3D11Buffer* cb = constantBuffer_.Get();
    auto* sampler = linearSampler_.Get();

    const D3D11_VIEWPORT viewport{0.0f, 0.0f, static_cast<float>(outputWidth),
        static_cast<float>(outputHeight), 0.0f, 1.0f};

    context_->OMSetRenderTargets(1, &rtv, nullptr);
    context_->RSSetViewports(1, &viewport);
    context_->IASetInputLayout(nullptr);
    context_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    context_->VSSetShader(vertexShader_.Get(), nullptr, 0);
    context_->PSSetShader(pixelShader_.Get(), nullptr, 0);
    context_->PSSetShaderResources(0, 5, srvs);
    context_->PSSetSamplers(0, 1, &sampler);
    context_->PSSetConstantBuffers(0, 1, &cb);

    context_->Draw(3, 0);

    ID3D11ShaderResourceView* nullSrvs[5] = {nullptr, nullptr, nullptr, nullptr, nullptr};
    context_->PSSetShaderResources(0, 5, nullSrvs);
    ID3D11RenderTargetView* nullRtv = nullptr;
    context_->OMSetRenderTargets(1, &nullRtv, nullptr);

    context_->SwapDeviceContextState(prior.Get(), nullptr);
    return true;
}

} // namespace edpe
