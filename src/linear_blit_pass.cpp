#include "linear_blit_pass.h"
#include "d3d_compile_flags.h"
#include "log.h"

#include <d3dcompiler.h>
#include "shader_cache.h"

namespace edpe {

namespace {

inline constexpr char kLinearBlitShader[] = R"(
Texture2D<float4> tSrc : register(t0);
SamplerState      sLinear : register(s0);

struct VSOutput {
    float4 pos : SV_Position;
    float2 uv  : TEXCOORD0;
};

VSOutput vs_main(uint id : SV_VertexID) {
    VSOutput o;
    float2 corner = float2((id << 1) & 2, id & 2);
    o.pos = float4(corner * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
    o.uv = corner;
    return o;
}

float4 ps_main(VSOutput pin) : SV_Target {
    return tSrc.Sample(sLinear, pin.uv);
}
)";

} // namespace

bool LinearBlitPass::initialize(ID3D11Device* device) {
    if (!device) return false;
    if (device_ == device && vertexShader_ && pixelShader_) return true;
    shutdown();
    if (device->GetFeatureLevel() < D3D_FEATURE_LEVEL_11_0) return false;

    Microsoft::WRL::ComPtr<ID3DBlob> vsBlob, psBlob, errBlob;
    const UINT compileFlags = d3dCompileOptFlags();
    if (FAILED(edpe::compileShaderCached(kLinearBlitShader, sizeof(kLinearBlitShader) - 1, nullptr, nullptr,
            nullptr, "vs_main", "vs_5_0", compileFlags, 0, &vsBlob, &errBlob))) {
        EdpeLog(L"EDPE: linear blit vertex shader compile failed");
        return false;
    }
    errBlob.Reset();
    if (FAILED(edpe::compileShaderCached(kLinearBlitShader, sizeof(kLinearBlitShader) - 1, nullptr, nullptr,
            nullptr, "ps_main", "ps_5_0", compileFlags, 0, &psBlob, &errBlob))) {
        EdpeLog(L"EDPE: linear blit pixel shader compile failed");
        return false;
    }

    if (FAILED(device->CreateVertexShader(vsBlob->GetBufferPointer(), vsBlob->GetBufferSize(),
            nullptr, &vertexShader_)) ||
        FAILED(device->CreatePixelShader(psBlob->GetBufferPointer(), psBlob->GetBufferSize(),
            nullptr, &pixelShader_))) {
        shutdown();
        return false;
    }

    D3D11_SAMPLER_DESC sampDesc{};
    sampDesc.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sampDesc.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
    sampDesc.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
    sampDesc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sampDesc.ComparisonFunc = D3D11_COMPARISON_NEVER;
    sampDesc.MaxLOD = D3D11_FLOAT32_MAX;
    if (FAILED(device->CreateSamplerState(&sampDesc, &linearSampler_))) {
        shutdown();
        return false;
    }

    D3D11_RASTERIZER_DESC rsDesc{};
    rsDesc.FillMode = D3D11_FILL_SOLID;
    rsDesc.CullMode = D3D11_CULL_NONE;
    rsDesc.DepthClipEnable = FALSE;
    if (FAILED(device->CreateRasterizerState(&rsDesc, &rasterizerState_))) {
        shutdown();
        return false;
    }

    D3D11_DEPTH_STENCIL_DESC dsDesc{};
    dsDesc.DepthEnable = FALSE;
    dsDesc.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
    dsDesc.StencilEnable = FALSE;
    if (FAILED(device->CreateDepthStencilState(&dsDesc, &depthStencilState_))) {
        shutdown();
        return false;
    }

    D3D11_BLEND_DESC blendDesc{};
    blendDesc.RenderTarget[0].BlendEnable = FALSE;
    blendDesc.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    if (FAILED(device->CreateBlendState(&blendDesc, &blendState_))) {
        shutdown();
        return false;
    }

    device_ = device;
    return true;
}

void LinearBlitPass::shutdown() {
    blendState_.Reset();
    depthStencilState_.Reset();
    rasterizerState_.Reset();
    linearSampler_.Reset();
    pixelShader_.Reset();
    vertexShader_.Reset();
    device_ = nullptr;
}

bool LinearBlitPass::blit(ID3D11DeviceContext* context,
                          ID3D11ShaderResourceView* srcSrv,
                          ID3D11RenderTargetView* dstRtv,
                          UINT dstWidth,
                          UINT dstHeight,
                          bool callerRestoresState) {
    if (!device_ || !context || !srcSrv || !dstRtv || dstWidth == 0 || dstHeight == 0) {
        return false;
    }

    Microsoft::WRL::ComPtr<ID3D11RenderTargetView> origRtv;
    Microsoft::WRL::ComPtr<ID3D11DepthStencilView> origDsv;
    Microsoft::WRL::ComPtr<ID3D11VertexShader> origVs;
    Microsoft::WRL::ComPtr<ID3D11PixelShader> origPs;
    Microsoft::WRL::ComPtr<ID3D11GeometryShader> origGs;
    Microsoft::WRL::ComPtr<ID3D11InputLayout> origLayout;
    D3D11_PRIMITIVE_TOPOLOGY origTopo = D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;
    Microsoft::WRL::ComPtr<ID3D11BlendState> origBlend;
    FLOAT origBlendFactor[4]{};
    UINT origSampleMask = 0xFFFFFFFF;
    Microsoft::WRL::ComPtr<ID3D11DepthStencilState> origDs;
    UINT origStencilRef = 0;
    Microsoft::WRL::ComPtr<ID3D11RasterizerState> origRs;
    D3D11_VIEWPORT origVp{};
    UINT origVpCount = 1;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> origSrv0;
    Microsoft::WRL::ComPtr<ID3D11SamplerState> origSampler0;

    if (!callerRestoresState) {
        context->OMGetRenderTargets(1, origRtv.GetAddressOf(), origDsv.GetAddressOf());
        context->VSGetShader(origVs.GetAddressOf(), nullptr, nullptr);
        context->PSGetShader(origPs.GetAddressOf(), nullptr, nullptr);
        context->GSGetShader(origGs.GetAddressOf(), nullptr, nullptr);
        context->IAGetInputLayout(origLayout.GetAddressOf());
        context->IAGetPrimitiveTopology(&origTopo);
        context->OMGetBlendState(origBlend.GetAddressOf(), origBlendFactor, &origSampleMask);
        context->OMGetDepthStencilState(origDs.GetAddressOf(), &origStencilRef);
        context->RSGetState(origRs.GetAddressOf());
        context->RSGetViewports(&origVpCount, &origVp);
        context->PSGetShaderResources(0, 1, origSrv0.GetAddressOf());
        context->PSGetSamplers(0, 1, origSampler0.GetAddressOf());
    }

    const D3D11_VIEWPORT vp{
        0.0f, 0.0f, static_cast<float>(dstWidth), static_cast<float>(dstHeight), 0.0f, 1.0f};
    context->RSSetViewports(1, &vp);
    context->RSSetState(rasterizerState_.Get());
    context->OMSetBlendState(blendState_.Get(), nullptr, 0xFFFFFFFF);
    context->OMSetDepthStencilState(depthStencilState_.Get(), 0);
    context->OMSetRenderTargets(1, &dstRtv, nullptr);
    context->IASetInputLayout(nullptr);
    context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    context->VSSetShader(vertexShader_.Get(), nullptr, 0);
    context->PSSetShader(pixelShader_.Get(), nullptr, 0);
    context->GSSetShader(nullptr, nullptr, 0);

    ID3D11ShaderResourceView* srvs[1] = {srcSrv};
    ID3D11SamplerState* samplers[1] = {linearSampler_.Get()};
    context->PSSetShaderResources(0, 1, srvs);
    context->PSSetSamplers(0, 1, samplers);
    context->Draw(3, 0);

    ID3D11ShaderResourceView* nullSrv[1] = {nullptr};
    ID3D11RenderTargetView* nullRtv[1] = {nullptr};
    context->PSSetShaderResources(0, 1, nullSrv);
    context->OMSetRenderTargets(1, nullRtv, nullptr);

    if (!callerRestoresState) {
        ID3D11RenderTargetView* rtv = origRtv.Get();
        context->OMSetRenderTargets(1, &rtv, origDsv.Get());
        context->OMSetBlendState(origBlend.Get(), origBlendFactor, origSampleMask);
        context->OMSetDepthStencilState(origDs.Get(), origStencilRef);
        context->RSSetState(origRs.Get());
        if (origVpCount > 0) {
            context->RSSetViewports(1, &origVp);
        }
        context->IASetInputLayout(origLayout.Get());
        context->IASetPrimitiveTopology(origTopo);
        context->VSSetShader(origVs.Get(), nullptr, 0);
        context->PSSetShader(origPs.Get(), nullptr, 0);
        context->GSSetShader(origGs.Get(), nullptr, 0);
        ID3D11ShaderResourceView* restoreSrv = origSrv0.Get();
        context->PSSetShaderResources(0, 1, &restoreSrv);
        ID3D11SamplerState* restoreSmp = origSampler0.Get();
        context->PSSetSamplers(0, 1, &restoreSmp);
    }

    return true;
}

} // namespace edpe
