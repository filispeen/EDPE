#include "ui_smaa_pass.h"

#include "context_census.h"
#include "d3d_compile_flags.h"
#include "log.h"
#include "renderdoc_support.h"
#include "shader_cache.h"

#include <cstdio>
#include <cstring>
#include <cwchar>

namespace edpe {

namespace {

struct SmaaParamsCb {
    uint32_t texSize[2];
    float rcpTexSize[2];
    float edgeThreshold;
    uint32_t maxSearchSteps;
    uint32_t tilesX;
    uint32_t pad0;
};

static_assert(sizeof(SmaaParamsCb) == 32u, "SmaaParamsCb must be 32 bytes (2 float4s)");

constexpr float kUiSmaaEdgeThreshold = 0.08f;
constexpr uint32_t kUiSmaaMaxSearchSteps = 16u;

} // namespace

bool UiSmaaPass::initialize(ID3D11Device* device) {
    if (!device) return false;
    if (device_.Get() == device && shadersCompiled_) {
        return true;
    }
    if (device_ && device_.Get() != device) {
        shutdown();
    }
    if (shaderInitFailed_ && device_.Get() == device) {
        return false;
    }
    device_ = device;

    const UINT compileFlags = d3dCompileOptFlags();
    Microsoft::WRL::ComPtr<ID3DBlob> edgesBlob;
    Microsoft::WRL::ComPtr<ID3DBlob> weightsBlob;
    Microsoft::WRL::ComPtr<ID3DBlob> blendBlob;

    if (FAILED(edpe::compileShaderCached(
            kUiSmaaEdgesCsHlsl, sizeof(kUiSmaaEdgesCsHlsl) - 1,
            "ui_smaa_edges.hlsl", nullptr, nullptr, "cs_smaa_edges", "cs_5_0",
            compileFlags, 0, &edgesBlob, nullptr)) ||
        FAILED(device_->CreateComputeShader(
            edgesBlob->GetBufferPointer(), edgesBlob->GetBufferSize(), nullptr, &edgesCs_)) ||
        FAILED(edpe::compileShaderCached(
            kUiSmaaWeightsCsHlsl, sizeof(kUiSmaaWeightsCsHlsl) - 1,
            "ui_smaa_weights.hlsl", nullptr, nullptr, "cs_smaa_weights", "cs_5_0",
            compileFlags, 0, &weightsBlob, nullptr)) ||
        FAILED(device_->CreateComputeShader(
            weightsBlob->GetBufferPointer(), weightsBlob->GetBufferSize(), nullptr, &weightsCs_)) ||
        FAILED(edpe::compileShaderCached(
            kUiSmaaBlendCsHlsl, sizeof(kUiSmaaBlendCsHlsl) - 1,
            "ui_smaa_blend.hlsl", nullptr, nullptr, "cs_smaa_blend", "cs_5_0",
            compileFlags, 0, &blendBlob, nullptr)) ||
        FAILED(device_->CreateComputeShader(
            blendBlob->GetBufferPointer(), blendBlob->GetBufferSize(), nullptr, &blendCs_))) {
        EdpeLog(L"EDPE: UiSmaaPass shader initialization failed; standing down SMAA");
        edgesCs_.Reset();
        weightsCs_.Reset();
        blendCs_.Reset();
        shaderInitFailed_ = true;
        return false;
    }

    D3D11_BUFFER_DESC cbd{};
    cbd.ByteWidth = sizeof(SmaaParamsCb);
    cbd.Usage = D3D11_USAGE_DYNAMIC;
    cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    cbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    if (FAILED(device_->CreateBuffer(&cbd, nullptr, &paramsCb_))) {
        EdpeLog(L"EDPE: UiSmaaPass constant buffer creation failed; standing down SMAA");
        edgesCs_.Reset();
        weightsCs_.Reset();
        blendCs_.Reset();
        shaderInitFailed_ = true;
        return false;
    }

    shadersCompiled_ = true;
    shaderInitFailed_ = false;
    return true;
}

void UiSmaaPass::releaseSizeResources() {
    edgesTex_.Reset();
    edgesSrv_.Reset();
    edgesUav_.Reset();

    weightsTex_.Reset();
    weightsSrv_.Reset();
    weightsUav_.Reset();

    outputTex_.Reset();
    outputSrv_.Reset();
    outputUav_.Reset();

    activeTilesBuf_.Reset();
    activeTilesSrv_.Reset();
    activeTilesUav_.Reset();

    indirectArgsBuf_.Reset();
    indirectArgsUav_.Reset();
}

void UiSmaaPass::resize(uint32_t width, uint32_t height) {
    if (width == lifecycle_.width() && height == lifecycle_.height()) {
        return;
    }
    releaseSizeResources();
    lifecycle_.onResize(width, height);
}

void UiSmaaPass::shutdown() {
    releaseSizeResources();
    edgesCs_.Reset();
    weightsCs_.Reset();
    blendCs_.Reset();
    paramsCb_.Reset();
    device_.Reset();
    lifecycle_.reset();
    shadersCompiled_ = false;
    shaderInitFailed_ = false;
}

bool UiSmaaPass::ensureResources(uint32_t width, uint32_t height) {
    if (!device_ || !shadersCompiled_ || width == 0u || height == 0u) {
        return false;
    }
    if (lifecycle_.isReadyFor(width, height) &&
        edgesTex_ && weightsTex_ && outputTex_ && activeTilesBuf_ && indirectArgsBuf_) {
        return true;
    }
    if (!lifecycle_.shouldAttemptAllocate(width, height)) {
        return false;
    }

    releaseSizeResources();
    const SmaaTileGrid grid = computeSmaaTileGrid(width, height);
    if (grid.totalTiles == 0u) {
        lifecycle_.markStoodDown(width, height);
        return false;
    }

    auto standDown = [&](const wchar_t* step, HRESULT hr) -> bool {
        releaseSizeResources();
        lifecycle_.markStoodDown(width, height);
        wchar_t msg[256]{};
        swprintf_s(msg, L"EDPE: UiSmaaPass %ls failed for %ux%u (hr=0x%08X); standing down until resize",
                   step, width, height, static_cast<unsigned>(hr));
        EdpeLog(msg);
        return false;
    };

    auto createTex2d = [&](DXGI_FORMAT fmt, const char* dbgName,
                           Microsoft::WRL::ComPtr<ID3D11Texture2D>& tex,
                           Microsoft::WRL::ComPtr<ID3D11ShaderResourceView>& srv,
                           Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView>& uav) -> HRESULT {
        D3D11_TEXTURE2D_DESC td{};
        td.Width = width;
        td.Height = height;
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = fmt;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
        HRESULT hr = device_->CreateTexture2D(&td, nullptr, &tex);
        if (FAILED(hr)) return hr;
        SetD3D11DebugName(tex.Get(), dbgName);
        hr = device_->CreateShaderResourceView(tex.Get(), nullptr, &srv);
        if (FAILED(hr)) return hr;
        hr = device_->CreateUnorderedAccessView(tex.Get(), nullptr, &uav);
        return hr;
    };

    HRESULT hr = createTex2d(DXGI_FORMAT_R8G8_UNORM, "EDPE_UiSmaa_Edges", edgesTex_, edgesSrv_, edgesUav_);
    if (FAILED(hr)) return standDown(L"edges texture", hr);

    hr = createTex2d(DXGI_FORMAT_R8G8B8A8_UNORM, "EDPE_UiSmaa_Weights", weightsTex_, weightsSrv_, weightsUav_);
    if (FAILED(hr)) return standDown(L"weights texture", hr);

    hr = createTex2d(DXGI_FORMAT_R8G8B8A8_UNORM, "EDPE_UiSmaa_Output", outputTex_, outputSrv_, outputUav_);
    if (FAILED(hr)) return standDown(L"output texture", hr);

    // Active tile list (StructuredBuffer<uint>)
    {
        D3D11_BUFFER_DESC bd{};
        bd.ByteWidth = grid.totalTiles * sizeof(uint32_t);
        bd.Usage = D3D11_USAGE_DEFAULT;
        bd.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
        bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
        bd.StructureByteStride = sizeof(uint32_t);
        hr = device_->CreateBuffer(&bd, nullptr, &activeTilesBuf_);
        if (FAILED(hr)) return standDown(L"activeTiles buffer", hr);

        D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
        srvDesc.Format = DXGI_FORMAT_UNKNOWN;
        srvDesc.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
        srvDesc.Buffer.FirstElement = 0;
        srvDesc.Buffer.NumElements = grid.totalTiles;
        hr = device_->CreateShaderResourceView(activeTilesBuf_.Get(), &srvDesc, &activeTilesSrv_);
        if (FAILED(hr)) return standDown(L"activeTiles SRV", hr);

        D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
        uavDesc.Format = DXGI_FORMAT_UNKNOWN;
        uavDesc.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
        uavDesc.Buffer.FirstElement = 0;
        uavDesc.Buffer.NumElements = grid.totalTiles;
        hr = device_->CreateUnorderedAccessView(activeTilesBuf_.Get(), &uavDesc, &activeTilesUav_);
        if (FAILED(hr)) return standDown(L"activeTiles UAV", hr);
    }

    // DispatchIndirect argument buffer: uint3(activeTileCount, 1, 1)
    {
        D3D11_BUFFER_DESC bd{};
        bd.ByteWidth = sizeof(uint32_t) * 3u;
        bd.Usage = D3D11_USAGE_DEFAULT;
        bd.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
        bd.MiscFlags = D3D11_RESOURCE_MISC_DRAWINDIRECT_ARGS | D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS;
        const uint32_t initArgs[3] = {0u, 1u, 1u};
        D3D11_SUBRESOURCE_DATA initData{initArgs, 0, 0};
        hr = device_->CreateBuffer(&bd, &initData, &indirectArgsBuf_);
        if (FAILED(hr)) return standDown(L"indirectArgs buffer", hr);

        D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
        uavDesc.Format = DXGI_FORMAT_R32_TYPELESS;
        uavDesc.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
        uavDesc.Buffer.FirstElement = 0;
        uavDesc.Buffer.NumElements = 3u;
        uavDesc.Buffer.Flags = D3D11_BUFFER_UAV_FLAG_RAW;
        hr = device_->CreateUnorderedAccessView(indirectArgsBuf_.Get(), &uavDesc, &indirectArgsUav_);
        if (FAILED(hr)) return standDown(L"indirectArgs UAV", hr);
    }

    lifecycle_.markReady(width, height);
    return true;
}

bool UiSmaaPass::execute(ID3D11DeviceContext* context,
                         ID3D11ShaderResourceView* inputSrv,
                         uint32_t width,
                         uint32_t height) {
    if (!context || !inputSrv || width == 0u || height == 0u) {
        return false;
    }
    if (!device_) {
        Microsoft::WRL::ComPtr<ID3D11Device> dev;
        context->GetDevice(&dev);
        if (!dev || !initialize(dev.Get())) {
            return false;
        }
    } else if (!shadersCompiled_) {
        if (!initialize(device_.Get())) {
            return false;
        }
    }
    if (!ensureResources(width, height)) {
        return false;
    }

    EvaluatingUpscalerGuard guard;
    const SmaaTileGrid grid = computeSmaaTileGrid(width, height);
    if (grid.totalTiles == 0u) {
        return false;
    }

    // Save CS pipeline state so game state is untouched on return.
    Microsoft::WRL::ComPtr<ID3D11ComputeShader> prevCs;
    Microsoft::WRL::ComPtr<ID3D11Buffer> prevCb0;
    ID3D11ShaderResourceView* prevSrvs[4]{};
    ID3D11UnorderedAccessView* prevUavs[4]{};
    context->CSGetShader(prevCs.GetAddressOf(), nullptr, nullptr);
    context->CSGetConstantBuffers(0, 1, prevCb0.GetAddressOf());
    context->CSGetShaderResources(0, 4, prevSrvs);
    context->CSGetUnorderedAccessViews(0, 4, prevUavs);

    // Update constants
    {
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (SUCCEEDED(context->Map(paramsCb_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped)) && mapped.pData) {
            SmaaParamsCb cb{};
            cb.texSize[0] = width;
            cb.texSize[1] = height;
            cb.rcpTexSize[0] = 1.0f / static_cast<float>(width);
            cb.rcpTexSize[1] = 1.0f / static_cast<float>(height);
            cb.edgeThreshold = kUiSmaaEdgeThreshold;
            cb.maxSearchSteps = kUiSmaaMaxSearchSteps;
            cb.tilesX = grid.tilesX;
            cb.pad0 = 0u;
            std::memcpy(mapped.pData, &cb, sizeof(cb));
            context->Unmap(paramsCb_.Get(), 0);
        }
    }

    // Reset indirect dispatch args to {0, 1, 1} before edge detection appends active tiles.
    const uint32_t resetArgs[3] = {0u, 1u, 1u};
    context->UpdateSubresource(indirectArgsBuf_.Get(), 0, nullptr, resetArgs, 0, 0);

    ID3D11ShaderResourceView* nullSrvs[4] = {nullptr, nullptr, nullptr, nullptr};
    ID3D11UnorderedAccessView* nullUavs[4] = {nullptr, nullptr, nullptr, nullptr};
    ID3D11Buffer* cb0 = paramsCb_.Get();
    context->CSSetConstantBuffers(0, 1, &cb0);

    // Pass 1: Edge detection + passthrough copy + 32x8 tile culling
    {
        context->CSSetShaderResources(0, 4, nullSrvs);
        ID3D11UnorderedAccessView* uavs[4] = {
            edgesUav_.Get(),
            outputUav_.Get(),
            activeTilesUav_.Get(),
            indirectArgsUav_.Get()
        };
        context->CSSetUnorderedAccessViews(0, 4, uavs, nullptr);
        context->CSSetShaderResources(0, 1, &inputSrv);
        context->CSSetShader(edgesCs_.Get(), nullptr, 0);
        context->Dispatch(grid.tilesX, grid.tilesY, 1u);
    }

    // Resolve UAV -> SRV hazards before Pass 2
    context->CSSetUnorderedAccessViews(0, 4, nullUavs, nullptr);
    context->CSSetShaderResources(0, 4, nullSrvs);

    // Pass 2: Blending weight calculation on active 32x8 tiles only
    {
        ID3D11ShaderResourceView* srvs[2] = {
            edgesSrv_.Get(),
            activeTilesSrv_.Get()
        };
        ID3D11UnorderedAccessView* uav0 = weightsUav_.Get();
        context->CSSetShaderResources(0, 2, srvs);
        context->CSSetUnorderedAccessViews(0, 1, &uav0, nullptr);
        context->CSSetShader(weightsCs_.Get(), nullptr, 0);
        context->DispatchIndirect(indirectArgsBuf_.Get(), 0u);
    }

    // Resolve UAV -> SRV hazards before Pass 3
    context->CSSetUnorderedAccessViews(0, 1, nullUavs, nullptr);
    context->CSSetShaderResources(0, 2, nullSrvs);

    // Pass 3: Neighborhood blending on active 32x8 tiles only
    {
        ID3D11ShaderResourceView* srvs[4] = {
            inputSrv,
            edgesSrv_.Get(),
            weightsSrv_.Get(),
            activeTilesSrv_.Get()
        };
        ID3D11UnorderedAccessView* uav0 = outputUav_.Get();
        context->CSSetShaderResources(0, 4, srvs);
        context->CSSetUnorderedAccessViews(0, 1, &uav0, nullptr);
        context->CSSetShader(blendCs_.Get(), nullptr, 0);
        context->DispatchIndirect(indirectArgsBuf_.Get(), 0u);
    }

    // Unbind temporary resources and restore caller CS state.
    context->CSSetUnorderedAccessViews(0, 4, nullUavs, nullptr);
    context->CSSetShaderResources(0, 4, nullSrvs);
    context->CSSetShader(prevCs.Get(), nullptr, 0);
    ID3D11Buffer* restoreCb0 = prevCb0.Get();
    context->CSSetConstantBuffers(0, 1, &restoreCb0);
    context->CSSetShaderResources(0, 4, prevSrvs);
    context->CSSetUnorderedAccessViews(0, 4, prevUavs, nullptr);
    for (int i = 0; i < 4; ++i) {
        if (prevSrvs[i]) prevSrvs[i]->Release();
        if (prevUavs[i]) prevUavs[i]->Release();
    }

    return true;
}

} // namespace edpe
