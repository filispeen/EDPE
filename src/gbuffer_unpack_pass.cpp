#include "gbuffer_unpack_pass.h"
#include "gbuffer_unpack_shader.h"

#ifdef _WIN32

#include "d3d_compile_flags.h"
#include "renderdoc_support.h"
#include "shader_cache.h"

#include <d3dcompiler.h>
#include <cstring>

namespace edpe {

bool GBufferUnpackPass::initialize(ID3D11Device* device, ID3D11DeviceContext* context) {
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
    if (FAILED(edpe::compileShaderCached(kGBufferUnpackShader, sizeof(kGBufferUnpackShader) - 1,
            nullptr, nullptr, nullptr, "cs_main", "cs_5_0", compileFlags, 0, &csBlob, nullptr)) ||
        FAILED(device->CreateComputeShader(csBlob->GetBufferPointer(), csBlob->GetBufferSize(),
            nullptr, &computeShader_))) {
        shutdown();
        return false;
    }

    D3D11_BUFFER_DESC cbDesc{};
    cbDesc.ByteWidth = 64;
    cbDesc.Usage = D3D11_USAGE_DYNAMIC;
    cbDesc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    cbDesc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    if (FAILED(device->CreateBuffer(&cbDesc, nullptr, &constants_))) {
        shutdown();
        return false;
    }

    const uint32_t zeroPixel = 0u;
    D3D11_TEXTURE2D_DESC td{};
    td.Width = 1;
    td.Height = 1;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_IMMUTABLE;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA initData{&zeroPixel, 4, 4};
    if (FAILED(device->CreateTexture2D(&td, &initData, &dummyTex_)) ||
        FAILED(device->CreateShaderResourceView(dummyTex_.Get(), nullptr, &dummySrv_))) {
        shutdown();
        return false;
    }

    device_ = device;
    return true;
}

void GBufferUnpackPass::onResize() {
    normalRoughUav_.Reset();
    normalRoughSrv_.Reset();
    normalRoughTex_.Reset();

    albedoUav_.Reset();
    albedoSrv_.Reset();
    albedoTex_.Reset();

    materialUav_.Reset();
    materialSrv_.Reset();
    materialTex_.Reset();

    width_ = 0;
    height_ = 0;
}

void GBufferUnpackPass::shutdown() {
    onResize();
    dummySrv_.Reset();
    dummyTex_.Reset();
    constants_.Reset();
    computeShader_.Reset();
    state_.Reset();
    context_.Reset();
    device_.Reset();
}

bool GBufferUnpackPass::ensureInternalOutputs(uint32_t width, uint32_t height) {
    if (!device_ || width == 0 || height == 0) return false;
    if (normalRoughTex_ && normalRoughUav_ &&
        albedoTex_ && albedoUav_ &&
        materialTex_ && materialUav_ &&
        width_ == width && height_ == height) {
        return true;
    }
    onResize();

    auto createTarget = [&](DXGI_FORMAT fmt, const char* debugName,
                            Microsoft::WRL::ComPtr<ID3D11Texture2D>& tex,
                            Microsoft::WRL::ComPtr<ID3D11ShaderResourceView>& srv,
                            Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView>& uav) -> bool {
        D3D11_TEXTURE2D_DESC td{};
        td.Width = width;
        td.Height = height;
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = fmt;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
        if (FAILED(device_->CreateTexture2D(&td, nullptr, &tex)) ||
            FAILED(device_->CreateShaderResourceView(tex.Get(), nullptr, &srv)) ||
            FAILED(device_->CreateUnorderedAccessView(tex.Get(), nullptr, &uav))) {
            return false;
        }
        edpe::SetD3D11DebugName(tex.Get(), debugName);
        return true;
    };

    if (!createTarget(DXGI_FORMAT_R16G16B16A16_FLOAT, "EDPE_GBuffer_UnpackedNormalRough",
                      normalRoughTex_, normalRoughSrv_, normalRoughUav_) ||
        !createTarget(DXGI_FORMAT_R8G8B8A8_UNORM, "EDPE_GBuffer_UnpackedAlbedo",
                      albedoTex_, albedoSrv_, albedoUav_) ||
        !createTarget(DXGI_FORMAT_R16G16B16A16_FLOAT, "EDPE_GBuffer_UnpackedMaterial",
                      materialTex_, materialSrv_, materialUav_)) {
        onResize();
        return false;
    }

    width_ = width;
    height_ = height;
    return true;
}

bool GBufferUnpackPass::dispatch(ID3D11DeviceContext* context,
                                 const GBufferFrameInputs& gbuffer,
                                 uint64_t expectedFrame,
                                 const GBufferUnpackParams& params,
                                 ID3D11UnorderedAccessView* externalNormalRoughUav,
                                 ID3D11UnorderedAccessView* externalAlbedoUav,
                                 ID3D11UnorderedAccessView* externalMaterialUav) {
    // Strict fail-open & zero-allocation gate when disabled or G-Buffer invalid.
    if (!params.enabled || !device_ || !context || !computeShader_) {
        return false;
    }
    if (!gbuffer.isValidForFrame(expectedFrame, gbuffer.width, gbuffer.height) ||
        !gbuffer.packedNormalsSrv || !gbuffer.materialSrv || !gbuffer.depthSrv) {
        return false;
    }

    const bool useExternal = (externalNormalRoughUav != nullptr &&
                              externalAlbedoUav != nullptr &&
                              externalMaterialUav != nullptr);
    if (!useExternal && !ensureInternalOutputs(gbuffer.width, gbuffer.height)) {
        return false;
    }

    ID3D11UnorderedAccessView* targetNormalRough = useExternal ? externalNormalRoughUav : normalRoughUav_.Get();
    ID3D11UnorderedAccessView* targetAlbedo = useExternal ? externalAlbedoUav : albedoUav_.Get();
    ID3D11UnorderedAccessView* targetMaterial = useExternal ? externalMaterialUav : materialUav_.Get();

    const auto gate = evaluateGBufferUnpackGate(
        gbuffer, expectedFrame, gbuffer.width, gbuffer.height, params,
        targetNormalRough != nullptr && targetAlbedo != nullptr && targetMaterial != nullptr);
    if (!gate.shouldRun) {
        return false;
    }

    struct UnpackCb {
        uint32_t dims[4];
        float worldFromViewR0[4];
        float worldFromViewR1[4];
        float worldFromViewR2[4];
    };
    static_assert(sizeof(UnpackCb) == 64, "UnpackCb must be 64 bytes (16-byte aligned)");

    UnpackCb cb{};
    cb.dims[0] = gbuffer.width;
    cb.dims[1] = gbuffer.height;
    cb.dims[2] = static_cast<uint32_t>(gbuffer.encoding.normalEncoding);
    cb.dims[3] = (params.transformNormalsToWorld ? 1u : 0u) |
                 ((gbuffer.albedoSrv != nullptr) ? 2u : 0u);
    std::memcpy(cb.worldFromViewR0, &params.worldFromView[0], 4 * sizeof(float));
    std::memcpy(cb.worldFromViewR1, &params.worldFromView[4], 4 * sizeof(float));
    std::memcpy(cb.worldFromViewR2, &params.worldFromView[8], 4 * sizeof(float));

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
        gbuffer.albedoSrv ? gbuffer.albedoSrv : dummySrv_.Get(),
        gbuffer.materialSrv,
        gbuffer.depthSrv,
    };
    ID3D11UnorderedAccessView* uavs[3] = {
        targetNormalRough,
        targetAlbedo,
        targetMaterial,
    };

    context_->CSSetShader(computeShader_.Get(), nullptr, 0);
    context_->CSSetConstantBuffers(0, 1, cbs);
    context_->CSSetShaderResources(0, 4, srvs);
    context_->CSSetUnorderedAccessViews(0, 3, uavs, nullptr);

    const UINT gx = (gbuffer.width + 7u) / 8u;
    const UINT gy = (gbuffer.height + 7u) / 8u;
    context_->Dispatch(gx, gy, 1u);

    ID3D11UnorderedAccessView* nullUavs[3] = {nullptr, nullptr, nullptr};
    ID3D11ShaderResourceView* nullSrvs[4] = {nullptr, nullptr, nullptr, nullptr};
    ID3D11Buffer* nullCb[1] = {nullptr};
    context_->CSSetUnorderedAccessViews(0, 3, nullUavs, nullptr);
    context_->CSSetShaderResources(0, 4, nullSrvs);
    context_->CSSetConstantBuffers(0, 1, nullCb);
    context_->CSSetShader(nullptr, nullptr, 0);

    context_->SwapDeviceContextState(prior.Get(), nullptr);
    return true;
}

} // namespace edpe

#endif // _WIN32
