#include "weapon_motion.h"
#include <cstring>
#include "weapon_motion_shader.h"
#include "renderdoc_support.h"
#include "shader_probe.h"

#include "d3d_compile_flags.h"
#include <d3dcompiler.h>
#include "shader_cache.h"
#include <d3d11shader.h>

namespace edpe {

namespace {

constexpr uint32_t kWeaponZeroChunkBytes = 1024u * 1024u;

void zeroClearSoRange(ID3D11DeviceContext* ctx,
                      ID3D11Buffer* zeroChunk,
                      ID3D11Buffer* dst,
                      uint32_t byteOffset,
                      uint32_t byteCount) {
    if (!ctx || !zeroChunk || !dst || byteCount == 0u) return;
    uint32_t written = 0u;
    while (written < byteCount) {
        const uint32_t chunk = (std::min)(kWeaponZeroChunkBytes, byteCount - written);
        const D3D11_BOX srcBox{0u, 0u, 0u, chunk, 1u, 1u};
        ctx->CopySubresourceRegion(dst, 0u, byteOffset + written, 0u, 0u, zeroChunk, 0u, &srcBox);
        written += chunk;
    }
}

} // namespace

bool WeaponMotionTracker::initialize(ID3D11Device* device) {
    if (!device || device_) return false;

    D3D11_BUFFER_DESC soDesc{};
    soDesc.ByteWidth = kWeaponSoPoolBytes;
    soDesc.Usage = D3D11_USAGE_DEFAULT;
    soDesc.BindFlags = D3D11_BIND_STREAM_OUTPUT | D3D11_BIND_VERTEX_BUFFER;
    for (int i = 0; i < 2; ++i) {
        if (FAILED(device->CreateBuffer(&soDesc, nullptr, &soBuffers_[i]))) {
            shutdown();
            return false;
        }
    }

    {
        std::vector<uint8_t> zeros(kWeaponZeroChunkBytes, 0u);
        D3D11_BUFFER_DESC zDesc{};
        zDesc.ByteWidth = kWeaponZeroChunkBytes;
        zDesc.Usage = D3D11_USAGE_IMMUTABLE;
        zDesc.BindFlags = D3D11_BIND_VERTEX_BUFFER;
        D3D11_SUBRESOURCE_DATA zInit{};
        zInit.pSysMem = zeros.data();
        if (FAILED(device->CreateBuffer(&zDesc, &zInit, &zeroSoChunk_))) {
            shutdown();
            return false;
        }
    }

    Microsoft::WRL::ComPtr<ID3DBlob> vsBlob, psBlob;
    const UINT compileFlags = d3dCompileOptFlags();
    if (FAILED(edpe::compileShaderCached(kWeaponMotionRasterShader, sizeof(kWeaponMotionRasterShader) - 1,
            nullptr, nullptr, nullptr, "vs_main", "vs_5_0", compileFlags, 0, &vsBlob, nullptr)) ||
        FAILED(edpe::compileShaderCached(kWeaponMotionRasterShader, sizeof(kWeaponMotionRasterShader) - 1,
            nullptr, nullptr, nullptr, "ps_main", "ps_5_0", compileFlags, 0, &psBlob, nullptr)) ||
        FAILED(device->CreateVertexShader(vsBlob->GetBufferPointer(), vsBlob->GetBufferSize(),
            nullptr, &rasterVs_)) ||
        FAILED(device->CreatePixelShader(psBlob->GetBufferPointer(), psBlob->GetBufferSize(),
            nullptr, &rasterPs_))) {
        shutdown();
        return false;
    }

    const D3D11_INPUT_ELEMENT_DESC layout[] = {
        {"POSITION", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0},
        {"POSITION", 1, DXGI_FORMAT_R32G32B32A32_FLOAT, 1, 0, D3D11_INPUT_PER_VERTEX_DATA, 0},
    };
    if (FAILED(device->CreateInputLayout(layout, 2, vsBlob->GetBufferPointer(),
            vsBlob->GetBufferSize(), &inputLayout_))) {
        shutdown();
        return false;
    }

    D3D11_BUFFER_DESC cbDesc{};
    cbDesc.ByteWidth = 12 * sizeof(float);
    cbDesc.Usage = D3D11_USAGE_DYNAMIC;
    cbDesc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    cbDesc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    if (FAILED(device->CreateBuffer(&cbDesc, nullptr, &constants_))) {
        shutdown();
        return false;
    }

    D3D11_DEPTH_STENCIL_DESC dsDesc{};
    dsDesc.DepthEnable = TRUE;
    dsDesc.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL;
    dsDesc.DepthFunc = D3D11_COMPARISON_GREATER; // Reversed-Z / lowest sceneDepth error wins
    if (FAILED(device->CreateDepthStencilState(&dsDesc, &depthStencilState_))) {
        shutdown();
        return false;
    }

    D3D11_RASTERIZER_DESC rsDesc{};
    rsDesc.FillMode = D3D11_FILL_SOLID;
    rsDesc.CullMode = D3D11_CULL_NONE;
    rsDesc.DepthClipEnable = TRUE;
    if (FAILED(device->CreateRasterizerState(&rsDesc, &rasterizerState_))) {
        shutdown();
        return false;
    }

    D3D11_BLEND_DESC bsDesc{};
    bsDesc.RenderTarget[0].BlendEnable = FALSE;
    bsDesc.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    if (FAILED(device->CreateBlendState(&bsDesc, &blendState_))) {
        shutdown();
        return false;
    }

    device_ = device;
    return true;
}

void WeaponMotionTracker::shutdown() {
    soBuffers_[0].Reset();
    soBuffers_[1].Reset();
    zeroSoChunk_.Reset();
    rasterVs_.Reset();
    rasterPs_.Reset();
    inputLayout_.Reset();
    constants_.Reset();
    depthStencilState_.Reset();
    rasterizerState_.Reset();
    blendState_.Reset();
    motionTex_.Reset();
    motionRtv_.Reset();
    motionSrv_.Reset();
    depthTex_.Reset();
    depthDsv_.Reset();
    std::memset(vsFrameCache_, 0, sizeof(vsFrameCache_));
    std::memset(dsFrameCache_, 0, sizeof(dsFrameCache_));
    std::memset(bsFrameCache_, 0, sizeof(bsFrameCache_));
    seenVsCacheEpoch_ = 0u;
    vsClassCache_.clear();
    soGsCache_.clear();
    trackedShipInstanceCount_[0] = 0u;
    trackedShipInstanceCount_[1] = 0u;
    device_.Reset();
    draws_[0].clear();
    draws_[1].clear();
    width_ = height_ = 0;
    pendingWidth_ = pendingHeight_ = 0;
    writeCursorBytes_ = 0;
    hasResolvedMotion_ = false;
    matchedDraws_ = 0;
    matchedNpcDraws_ = 0;
}

bool WeaponMotionTracker::isFirstPersonWeaponState(ID3D11DeviceContext* context) {
    if (!context) return false;
    Microsoft::WRL::ComPtr<ID3D11DepthStencilState> ds;
    UINT stencilRef = 0;
    context->OMGetDepthStencilState(&ds, &stencilRef);
    if (!ds || (stencilRef & kWeaponStencilBit) == 0u) return false;
    D3D11_DEPTH_STENCIL_DESC desc{};
    ds->GetDesc(&desc);
    return desc.StencilEnable && desc.DepthWriteMask == D3D11_DEPTH_WRITE_MASK_ALL;
}

bool WeaponMotionTracker::isOpaqueVisibleViewmodelDraw(ID3D11DeviceContext* context,
                                                       ID3D11Texture2D* expectedDepthTex,
                                                       bool onFoot) {
    if (!context || !expectedDepthTex) return false;

    Microsoft::WRL::ComPtr<ID3D11DepthStencilState> ds;
    UINT stencilRef = 0;
    context->OMGetDepthStencilState(&ds, &stencilRef);
    if (!ds) return false;
    const uint32_t maskedRef = stencilRef & kDynamicViewmodelStencilMask;
    if (onFoot ? (maskedRef != kWeaponStencilBit) : (maskedRef == 0u)) return false;

    D3D11_DEPTH_STENCIL_DESC dsDesc{};
    ds->GetDesc(&dsDesc);
    if (!dsDesc.DepthEnable || dsDesc.DepthFunc == D3D11_COMPARISON_NEVER) return false;
    if (!dsDesc.StencilEnable) return false;
    if (dsDesc.FrontFace.StencilPassOp == D3D11_STENCIL_OP_KEEP &&
        dsDesc.BackFace.StencilPassOp == D3D11_STENCIL_OP_KEEP) {
        return false;
    }
    const uint32_t requiredWriteMask = onFoot ? kWeaponStencilBit : kDynamicViewmodelStencilMask;
    if ((dsDesc.StencilWriteMask & requiredWriteMask) == 0u) return false;

    Microsoft::WRL::ComPtr<ID3D11RenderTargetView> rtv0;
    Microsoft::WRL::ComPtr<ID3D11DepthStencilView> dsv;
    context->OMGetRenderTargets(1u, rtv0.GetAddressOf(), dsv.GetAddressOf());
    if (!rtv0 || !dsv) return false;
    Microsoft::WRL::ComPtr<ID3D11Resource> dsvRes;
    dsv->GetResource(&dsvRes);
    if (dsvRes.Get() != static_cast<ID3D11Resource*>(expectedDepthTex)) return false;

    Microsoft::WRL::ComPtr<ID3D11PixelShader> ps;
    context->PSGetShader(&ps, nullptr, nullptr);
    if (!ps) return false;

    Microsoft::WRL::ComPtr<ID3D11BlendState> bs;
    FLOAT blendFactor[4]{};
    UINT sampleMask = 0;
    context->OMGetBlendState(&bs, blendFactor, &sampleMask);
    if (sampleMask == 0u) return false;
    if (bs) {
        D3D11_BLEND_DESC bsDesc{};
        bs->GetDesc(&bsDesc);
        if (bsDesc.RenderTarget[0].BlendEnable != FALSE ||
            bsDesc.RenderTarget[0].RenderTargetWriteMask == 0u) {
            return false;
        }
    }

    return true;
}

bool WeaponMotionTracker::isOpaqueVisibleSkinnedNpcDraw(ID3D11DeviceContext* context,
                                                        ID3D11Texture2D* expectedDepthTex) {
    if (!context || !expectedDepthTex) return false;

    Microsoft::WRL::ComPtr<ID3D11RenderTargetView> rtv0;
    Microsoft::WRL::ComPtr<ID3D11DepthStencilView> dsv;
    context->OMGetRenderTargets(1u, rtv0.GetAddressOf(), dsv.GetAddressOf());
    if (!rtv0 || !dsv) return false;
    Microsoft::WRL::ComPtr<ID3D11Resource> dsvRes;
    dsv->GetResource(&dsvRes);
    if (dsvRes.Get() != static_cast<ID3D11Resource*>(expectedDepthTex)) return false;

    Microsoft::WRL::ComPtr<ID3D11DepthStencilState> ds;
    UINT stencilRef = 0;
    context->OMGetDepthStencilState(&ds, &stencilRef);
    if (ds) {
        D3D11_DEPTH_STENCIL_DESC dsDesc{};
        ds->GetDesc(&dsDesc);
        if (!dsDesc.DepthEnable || dsDesc.DepthFunc == D3D11_COMPARISON_NEVER) return false;
    }

    Microsoft::WRL::ComPtr<ID3D11PixelShader> ps;
    context->PSGetShader(&ps, nullptr, nullptr);
    if (!ps) return false;

    Microsoft::WRL::ComPtr<ID3D11BlendState> bs;
    FLOAT blendFactor[4]{};
    UINT sampleMask = 0;
    context->OMGetBlendState(&bs, blendFactor, &sampleMask);
    if (sampleMask == 0u) return false;
    if (bs) {
        D3D11_BLEND_DESC bsDesc{};
        bs->GetDesc(&bsDesc);
        if (bsDesc.RenderTarget[0].BlendEnable != FALSE ||
            bsDesc.RenderTarget[0].RenderTargetWriteMask == 0u) {
            return false;
        }
    }

    return true;
}

bool WeaponMotionTracker::ensureTargets(UINT width, UINT height) {
    if (motionTex_ && width == width_ && height == height_) return true;
    motionTex_.Reset();
    motionRtv_.Reset();
    motionSrv_.Reset();
    depthTex_.Reset();
    depthDsv_.Reset();

    D3D11_TEXTURE2D_DESC td{};
    td.Width = width;
    td.Height = height;
    td.MipLevels = td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    if (FAILED(device_->CreateTexture2D(&td, nullptr, &motionTex_)) ||
        FAILED(device_->CreateRenderTargetView(motionTex_.Get(), nullptr, &motionRtv_)) ||
        FAILED(device_->CreateShaderResourceView(motionTex_.Get(), nullptr, &motionSrv_))) {
        return false;
    }
    SetD3D11DebugName(motionTex_.Get(), "EDPE_WeaponMotion");

    D3D11_TEXTURE2D_DESC dd = td;
    dd.Format = DXGI_FORMAT_D32_FLOAT;
    dd.BindFlags = D3D11_BIND_DEPTH_STENCIL;
    if (FAILED(device_->CreateTexture2D(&dd, nullptr, &depthTex_)) ||
        FAILED(device_->CreateDepthStencilView(depthTex_.Get(), nullptr, &depthDsv_))) {
        return false;
    }
    width_ = width;
    height_ = height;
    return true;
}

void WeaponMotionTracker::beginFrame(ID3D11DeviceContext* context, UINT width, UINT height,
                                     float worldNear, float weaponNear) {
    (void)context;
    curSlot_ ^= 1u;
    draws_[curSlot_].clear();
    trackedShipInstanceCount_[curSlot_] = 0u;
    const uint64_t curVsEpoch = vsCacheEpoch_.load(std::memory_order_acquire);
    if (seenVsCacheEpoch_ != curVsEpoch) {
        std::memset(vsFrameCache_, 0, sizeof(vsFrameCache_));
        seenVsCacheEpoch_ = curVsEpoch;
    }
    std::memset(dsFrameCache_, 0, sizeof(dsFrameCache_));
    std::memset(bsFrameCache_, 0, sizeof(bsFrameCache_));
    writeCursorBytes_ = 0;
    worldNear_ = worldNear;
    weaponNear_ = weaponNear;
    hasResolvedMotion_ = false;
    matchedDraws_ = 0;
    matchedNpcDraws_ = 0;
    pendingWidth_ = width;
    pendingHeight_ = height;
}

bool WeaponMotionTracker::recordCapturedDraw(const WeaponDrawIdentity& identity,
                                             uint32_t vertexCount,
                                             uint32_t* outByteOffset,
                                             bool isSkinnedNpc) {
    if (!vertexCount) return false;
    const uint32_t bytes = vertexCount * 16u; // float4 clipPos
    if (bytes > kWeaponSoPoolBytes || writeCursorBytes_ > kWeaponSoPoolBytes - bytes) {
        return false;
    }
    const uint32_t offset = writeCursorBytes_;
    writeCursorBytes_ += bytes;
    draws_[curSlot_].push_back({identity, offset, vertexCount, isSkinnedNpc});
    if (outByteOffset) *outByteOffset = offset;
    return true;
}

bool WeaponMotionTracker::lookupVsFrameCached(ID3D11VertexShader* vs,
                                              uint64_t& outHash,
                                              VsMotionClass& outClass) {
    if (!vs) return false;
    const uintptr_t addr = reinterpret_cast<uintptr_t>(vs);
    const size_t idx = ((addr >> 4) ^ (addr >> 13)) & (kVsFrameCacheSize - 1u);
    auto& entry = vsFrameCache_[idx];
    if (entry.vs == vs && entry.state != 0u) {
        if (entry.state == 1u) return false;
        outHash = entry.hash;
        outClass = static_cast<VsMotionClass>(entry.state - 2u);
        return true;
    }
    uint64_t vsHash = 0;
    UINT hashSize = sizeof(vsHash);
    if (FAILED(vs->GetPrivateData(kEdpeShaderHashGuid, &hashSize, &vsHash)) ||
        hashSize != sizeof(vsHash)) {
        entry.vs = vs;
        entry.hash = 0;
        entry.state = 1u;
        return false;
    }
    const VsMotionClass cls = classifyVsCached(vs, vsHash);
    entry.vs = vs;
    entry.hash = vsHash;
    entry.state = static_cast<uint8_t>(2u + static_cast<uint8_t>(cls));
    outHash = vsHash;
    outClass = cls;
    return true;
}

uint8_t WeaponMotionTracker::lookupDsFlagsCached(ID3D11DepthStencilState* ds) {
    if (!ds) return 0u;
    const uintptr_t addr = reinterpret_cast<uintptr_t>(ds);
    const size_t idx = ((addr >> 4) ^ (addr >> 13)) & (kStateCacheSize - 1u);
    auto& entry = dsFrameCache_[idx];
    if (entry.ds == ds && (entry.flags & 0x01u) != 0u) {
        return entry.flags;
    }
    D3D11_DEPTH_STENCIL_DESC dsDesc{};
    ds->GetDesc(&dsDesc);
    uint8_t flags = 0x01u;
    if (dsDesc.DepthEnable && dsDesc.DepthFunc != D3D11_COMPARISON_NEVER) {
        flags |= 0x02u;
    }
    if (dsDesc.StencilEnable &&
        !(dsDesc.FrontFace.StencilPassOp == D3D11_STENCIL_OP_KEEP &&
          dsDesc.BackFace.StencilPassOp == D3D11_STENCIL_OP_KEEP)) {
        flags |= 0x04u;
    }
    if ((dsDesc.StencilWriteMask & kWeaponStencilBit) != 0u) {
        flags |= 0x08u;
    }
    if ((dsDesc.StencilWriteMask & kDynamicViewmodelStencilMask) != 0u) {
        flags |= 0x10u;
    }
    entry.ds = ds;
    entry.flags = flags;
    return flags;
}

bool WeaponMotionTracker::isBlendStateOpaqueCached(ID3D11BlendState* bs) {
    if (!bs) return true;
    const uintptr_t addr = reinterpret_cast<uintptr_t>(bs);
    const size_t idx = ((addr >> 4) ^ (addr >> 13)) & (kStateCacheSize - 1u);
    auto& entry = bsFrameCache_[idx];
    if (entry.bs == bs && entry.state != 0u) {
        return entry.state == 2u;
    }
    D3D11_BLEND_DESC bsDesc{};
    bs->GetDesc(&bsDesc);
    const bool opaque = (bsDesc.RenderTarget[0].BlendEnable == FALSE &&
                         bsDesc.RenderTarget[0].RenderTargetWriteMask != 0u);
    entry.bs = bs;
    entry.state = opaque ? 2u : 1u;
    return opaque;
}

bool WeaponMotionTracker::isOpaqueVisibleViewmodelDrawCached(ID3D11DeviceContext* context,
                                                             ID3D11Texture2D* expectedDepthTex,
                                                             ID3D11DepthStencilView* expectedDsv,
                                                             bool onFoot) {
    if (!context || !expectedDepthTex) return false;

    Microsoft::WRL::ComPtr<ID3D11DepthStencilState> ds;
    UINT stencilRef = 0;
    context->OMGetDepthStencilState(&ds, &stencilRef);
    if (!ds) return false;
    const uint32_t maskedRef = stencilRef & kDynamicViewmodelStencilMask;
    if (onFoot ? (maskedRef != kWeaponStencilBit) : (maskedRef == 0u)) return false;

    const uint8_t dsFlags = lookupDsFlagsCached(ds.Get());
    if ((dsFlags & 0x06u) != 0x06u) return false; // depthOk + stencilWrites
    if (onFoot ? ((dsFlags & 0x08u) == 0u) : ((dsFlags & 0x10u) == 0u)) return false;

    Microsoft::WRL::ComPtr<ID3D11RenderTargetView> rtv0;
    Microsoft::WRL::ComPtr<ID3D11DepthStencilView> dsv;
    context->OMGetRenderTargets(1u, rtv0.GetAddressOf(), dsv.GetAddressOf());
    if (!rtv0 || !dsv) return false;
    if (!expectedDsv || dsv.Get() != expectedDsv) {
        Microsoft::WRL::ComPtr<ID3D11Resource> dsvRes;
        dsv->GetResource(&dsvRes);
        if (dsvRes.Get() != static_cast<ID3D11Resource*>(expectedDepthTex)) return false;
    }

    Microsoft::WRL::ComPtr<ID3D11PixelShader> ps;
    context->PSGetShader(&ps, nullptr, nullptr);
    if (!ps) return false;

    Microsoft::WRL::ComPtr<ID3D11BlendState> bs;
    FLOAT blendFactor[4]{};
    UINT sampleMask = 0;
    context->OMGetBlendState(&bs, blendFactor, &sampleMask);
    if (sampleMask == 0u) return false;
    return isBlendStateOpaqueCached(bs.Get());
}

bool WeaponMotionTracker::isOpaqueVisibleSkinnedNpcDrawCached(ID3D11DeviceContext* context,
                                                              ID3D11Texture2D* expectedDepthTex,
                                                              ID3D11DepthStencilView* expectedDsv,
                                                              bool rejectDynamicStencil) {
    if (!context || !expectedDepthTex) return false;

    Microsoft::WRL::ComPtr<ID3D11RenderTargetView> rtv0;
    Microsoft::WRL::ComPtr<ID3D11DepthStencilView> dsv;
    context->OMGetRenderTargets(1u, rtv0.GetAddressOf(), dsv.GetAddressOf());
    if (!rtv0 || !dsv) return false;
    if (!expectedDsv || dsv.Get() != expectedDsv) {
        Microsoft::WRL::ComPtr<ID3D11Resource> dsvRes;
        dsv->GetResource(&dsvRes);
        if (dsvRes.Get() != static_cast<ID3D11Resource*>(expectedDepthTex)) return false;
    }

    Microsoft::WRL::ComPtr<ID3D11DepthStencilState> ds;
    UINT stencilRef = 0;
    context->OMGetDepthStencilState(&ds, &stencilRef);
    if (ds) {
        if ((lookupDsFlagsCached(ds.Get()) & 0x02u) == 0u) return false;
        if (rejectDynamicStencil && (stencilRef & kDynamicViewmodelStencilMask) != 0u) return false;
    }

    Microsoft::WRL::ComPtr<ID3D11PixelShader> ps;
    context->PSGetShader(&ps, nullptr, nullptr);
    if (!ps) return false;

    Microsoft::WRL::ComPtr<ID3D11BlendState> bs;
    FLOAT blendFactor[4]{};
    UINT sampleMask = 0;
    context->OMGetBlendState(&bs, blendFactor, &sampleMask);
    if (sampleMask == 0u) return false;
    return isBlendStateOpaqueCached(bs.Get());
}

void WeaponMotionTracker::recordTrackedShipInstance(uint32_t startInstance) noexcept {
    if (startInstance == 0u) return;
    const uint32_t count = trackedShipInstanceCount_[curSlot_];
    for (uint32_t i = 0u; i < count; ++i) {
        if (trackedShipInstances_[curSlot_][i] == startInstance) return;
    }
    if (count < kMaxTrackedShipInstances) {
        trackedShipInstances_[curSlot_][count] = startInstance;
        trackedShipInstanceCount_[curSlot_] = count + 1u;
    }
}

bool WeaponMotionTracker::isTrackedShipInstance(uint32_t startInstance) const noexcept {
    if (startInstance == 0u) return false;
    for (uint32_t slot = 0u; slot < 2u; ++slot) {
        const uint32_t count = trackedShipInstanceCount_[slot];
        for (uint32_t i = 0u; i < count; ++i) {
            if (trackedShipInstances_[slot][i] == startInstance) return true;
        }
    }
    return false;
}

VsMotionClass WeaponMotionTracker::classifyVsCached(ID3D11VertexShader* vs, uint64_t vsHash) {
    if (isSkinnedNpcVertexShader(vsHash)) return VsMotionClass::SkinnedNpc;
    auto it = vsClassCache_.find(vsHash);
    if (it != vsClassCache_.end()) return it->second;

    VsMotionClass cls = VsMotionClass::None;
    UINT bcSize = 0;
    if (vs && SUCCEEDED(vs->GetPrivateData(kEdpeVertexBytecodeGuid, &bcSize, nullptr)) &&
        bcSize > 0 && bcSize <= 65536u) {
        std::vector<uint8_t> bytecode(bcSize);
        if (SUCCEEDED(vs->GetPrivateData(kEdpeVertexBytecodeGuid, &bcSize, bytecode.data()))) {
            if (isShipSeedDxbc(bytecode.data(), bytecode.size())) {
                cls = VsMotionClass::ShipSeed;
            } else {
                Microsoft::WRL::ComPtr<ID3D11ShaderReflection> refl;
                if (SUCCEEDED(D3DReflect(bytecode.data(), bytecode.size(),
                        __uuidof(ID3D11ShaderReflection), reinterpret_cast<void**>(refl.GetAddressOf()))) &&
                    refl) {
                    D3D11_SHADER_DESC sd{};
                    if (SUCCEEDED(refl->GetDesc(&sd))) {
                        bool hasPoolT33 = false;
                        bool hasBonesT38 = false;
                        for (UINT i = 0; i < sd.BoundResources; ++i) {
                            D3D11_SHADER_INPUT_BIND_DESC bd{};
                            if (SUCCEEDED(refl->GetResourceBindingDesc(i, &bd)) &&
                                bd.Type == D3D_SIT_STRUCTURED) {
                                if (bd.BindPoint == 33u) hasPoolT33 = true;
                                if (bd.BindPoint == 38u) hasBonesT38 = true;
                            }
                        }
                        if (hasPoolT33 && hasBonesT38) {
                            cls = isExcludedStaticWorldVertexShader(vsHash)
                                ? VsMotionClass::ExcludedWorldT33T38
                                : VsMotionClass::SkinnedNpc;
                        }
                    }
                }
            }
        }
    }
    vsClassCache_.emplace(vsHash, cls);
    return cls;
}

ID3D11GeometryShader* WeaponMotionTracker::getOrCreateStreamOutGs(
    ID3D11VertexShader* vs, uint64_t vsHash) {
    if (!device_ || !vs) return nullptr;
    auto it = soGsCache_.find(vsHash);
    if (it != soGsCache_.end()) {
        return it->second.Get();
    }

    Microsoft::WRL::ComPtr<ID3D11GeometryShader> soGs;
    UINT bcSize = 0;
    if (SUCCEEDED(vs->GetPrivateData(kEdpeVertexBytecodeGuid, &bcSize, nullptr)) &&
        bcSize > 0 && bcSize <= 65536u) {
        std::vector<uint8_t> bytecode(bcSize);
        if (SUCCEEDED(vs->GetPrivateData(kEdpeVertexBytecodeGuid, &bcSize, bytecode.data()))) {
            const char* semName = "SV_Position";
            UINT semIndex = 0;
            std::string reflectedName;
            Microsoft::WRL::ComPtr<ID3D11ShaderReflection> refl;
            if (SUCCEEDED(D3DReflect(bytecode.data(), bytecode.size(),
                    __uuidof(ID3D11ShaderReflection), reinterpret_cast<void**>(refl.GetAddressOf()))) &&
                refl) {
                D3D11_SHADER_DESC sd{};
                if (SUCCEEDED(refl->GetDesc(&sd))) {
                    for (UINT i = 0; i < sd.OutputParameters; ++i) {
                        D3D11_SIGNATURE_PARAMETER_DESC pd{};
                        if (SUCCEEDED(refl->GetOutputParameterDesc(i, &pd)) &&
                            pd.SystemValueType == D3D_NAME_POSITION && pd.SemanticName) {
                            reflectedName = pd.SemanticName;
                            semName = reflectedName.c_str();
                            semIndex = pd.SemanticIndex;
                            break;
                        }
                    }
                }
            }

            const UINT stride = 16u;
            D3D11_SO_DECLARATION_ENTRY decl{};
            decl.Stream = 0;
            decl.SemanticName = semName;
            decl.SemanticIndex = semIndex;
            decl.StartComponent = 0;
            decl.ComponentCount = 4;
            decl.OutputSlot = 0;
            if (FAILED(device_->CreateGeometryShaderWithStreamOutput(
                    bytecode.data(), bytecode.size(), &decl, 1u, &stride, 1u,
                    D3D11_SO_NO_RASTERIZED_STREAM, nullptr, &soGs))) {
                decl.SemanticName = "SV_POSITION";
                decl.SemanticIndex = 0;
                device_->CreateGeometryShaderWithStreamOutput(
                    bytecode.data(), bytecode.size(), &decl, 1u, &stride, 1u,
                    D3D11_SO_NO_RASTERIZED_STREAM, nullptr, &soGs);
            }
        }
    }

    soGsCache_.emplace(vsHash, soGs);
    return soGs.Get();
}

static uint32_t hashBufferIdentity(ID3D11DeviceContext* context, uint64_t vsHash,
                                   bool isSkinnedNpc, uint32_t instanceCount) {
    Microsoft::WRL::ComPtr<ID3D11Buffer> ib;
    DXGI_FORMAT ibFmt = DXGI_FORMAT_UNKNOWN;
    UINT ibOff = 0;
    context->IAGetIndexBuffer(&ib, &ibFmt, &ibOff);
    Microsoft::WRL::ComPtr<ID3D11Buffer> vb0;
    UINT vbStride = 0, vbOff = 0;
    context->IAGetVertexBuffers(0, 1, &vb0, &vbStride, &vbOff);
    uint64_t h = vsHash;
    h ^= reinterpret_cast<uintptr_t>(ib.Get()) * 11400714819323198485ull;
    h ^= (static_cast<uint64_t>(ibOff) << 17);
    h ^= reinterpret_cast<uintptr_t>(vb0.Get()) * 14029467366897019727ull;
    h ^= (static_cast<uint64_t>(vbOff) << 7) ^ (static_cast<uint64_t>(vbStride) << 29);
    if (isSkinnedNpc) {
        Microsoft::WRL::ComPtr<ID3D11PixelShader> ps;
        context->PSGetShader(&ps, nullptr, nullptr);
        if (ps) {
            uint64_t psHash = 0;
            UINT psHashSize = sizeof(psHash);
            if (SUCCEEDED(ps->GetPrivateData(kEdpeShaderHashGuid, &psHashSize, &psHash)) &&
                psHashSize == sizeof(psHash)) {
                h ^= psHash * 0x9E3779B97F4A7C15ull;
            }
        }
        h ^= (static_cast<uint64_t>(instanceCount) << 41) ^ 0x5A5A5A5A5A5A5A5Aull;
    }
    return static_cast<uint32_t>(h ^ (h >> 32)) & kWeaponSignatureMask;
}

template <typename DrawFn>
static bool captureDrawCommon(
    ID3D11Device* device,
    ID3D11DeviceContext* context,
    ID3D11Texture2D* expectedDepthTex,
    ID3D11DepthStencilView* expectedDsv,
    ID3D11Buffer* soBuffer,
    ID3D11Buffer* zeroSoChunk,
    std::vector<WeaponMotionTracker::CapturedDraw>& curDraws,
    UINT indexCount,
    UINT instanceCount,
    UINT startIndex,
    INT baseVertex,
    UINT startInstance,
    bool onFoot,
    const WeaponCaptureShadowHint* shadowHint,
    bool (*lookupVs)(void*, ID3D11VertexShader*, uint64_t&, VsMotionClass&),
    bool (*checkViewmodel)(void*, ID3D11DeviceContext*, ID3D11Texture2D*, ID3D11DepthStencilView*, bool),
    bool (*checkSkinnedNpc)(void*, ID3D11DeviceContext*, ID3D11Texture2D*, ID3D11DepthStencilView*, bool),
    bool (*isShipInst)(void*, uint32_t),
    void (*recShipInst)(void*, uint32_t),
    ID3D11GeometryShader* (*getSoGs)(void*, ID3D11VertexShader*, uint64_t),
    bool (*recordDraw)(void*, const WeaponDrawIdentity&, uint32_t, uint32_t*, bool),
    void* tracker,
    DrawFn&& invokeDraw) {
    if (!device || !context || !soBuffer) return false;
    if (indexCount < 3u || indexCount > kWeaponMaxSoVerticesPerDraw) return false;
    if (instanceCount == 0u || instanceCount > kSkinnedNpcMaxInstancesPerDraw) return false;
    if (!onFoot && instanceCount > 1u) return false;

    bool isSkinnedNpc = false;
    Microsoft::WRL::ComPtr<ID3D11VertexShader> vsCom;
    ID3D11VertexShader* activeVs = nullptr;
    uint64_t vsHash = 0;

    if (shadowHint && shadowHint->hasVs) {
        activeVs = static_cast<ID3D11VertexShader*>(shadowHint->vs);
    } else {
        context->VSGetShader(&vsCom, nullptr, nullptr);
        activeVs = vsCom.Get();
    }
    if (!activeVs) return false;
    VsMotionClass vsClass = VsMotionClass::None;
    if (!lookupVs(tracker, activeVs, vsHash, vsClass)) {
        return false;
    }
    const bool hasDynamicShadowStencil =
        (shadowHint && shadowHint->hasDs && shadowHint->dsNonNull &&
         (shadowHint->stencilRef & kDynamicViewmodelStencilMask) != 0u);
    if (vsClass == VsMotionClass::SkinnedNpc &&
        checkSkinnedNpc(tracker, context, expectedDepthTex, expectedDsv, false)) {
        isSkinnedNpc = true;
    } else if (vsClass == VsMotionClass::ShipSeed &&
               !hasDynamicShadowStencil &&
               checkSkinnedNpc(tracker, context, expectedDepthTex, expectedDsv, true)) {
        isSkinnedNpc = true;
        if (instanceCount == 1u && startInstance != 0u) {
            recShipInst(tracker, startInstance);
        }
    } else if (vsClass == VsMotionClass::ExcludedWorldT33T38 &&
               instanceCount == 1u &&
               startInstance != 0u &&
               !hasDynamicShadowStencil &&
               isShipInst(tracker, startInstance) &&
               checkSkinnedNpc(tracker, context, expectedDepthTex, expectedDsv, true)) {
        isSkinnedNpc = true;
    } else {
        if (instanceCount != 1u) return false;
        if (shadowHint && shadowHint->hasDs) {
            if (!shadowHint->dsNonNull) return false;
            const uint32_t masked = shadowHint->stencilRef & kDynamicViewmodelStencilMask;
            if (onFoot ? (masked != kWeaponStencilBit) : (masked == 0u)) return false;
        }
        if (!checkViewmodel(tracker, context, expectedDepthTex, expectedDsv, onFoot)) {
            return false;
        }
        isSkinnedNpc = false;
    }

    D3D11_PRIMITIVE_TOPOLOGY topo = D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;
    context->IAGetPrimitiveTopology(&topo);
    const bool isTriangleStrip = (topo == D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
    if (topo != D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST && !isTriangleStrip) return false;

    const uint32_t perInstanceVerts = computeWeaponSoVertexCapacity(isTriangleStrip, indexCount);
    if (perInstanceVerts == 0u) return false;
    const uint64_t totalVerts64 = static_cast<uint64_t>(perInstanceVerts) * instanceCount;
    if (totalVerts64 > kWeaponMaxSoVerticesPerDraw) return false;
    const uint32_t soVertexCount = static_cast<uint32_t>(totalVerts64);

    Microsoft::WRL::ComPtr<ID3D11GeometryShader> origGs;
    context->GSGetShader(&origGs, nullptr, nullptr);
    if (origGs) return false;

    ID3D11GeometryShader* soGs = getSoGs(tracker, activeVs, vsHash);
    if (!soGs) return false;

    WeaponDrawIdentity id{};
    id.indexCount = indexCount;
    id.boneBase = (startIndex & 0xFFFFu) | ((static_cast<uint32_t>(baseVertex) & 0xFFFFu) << 16);
    id.signature = hashBufferIdentity(
        context, vsHash, isSkinnedNpc || (vsClass == VsMotionClass::SkinnedNpc), instanceCount);
    uint32_t ordinal = 1u;
    for (const auto& prevCap : curDraws) {
        if (prevCap.isSkinnedNpc == isSkinnedNpc &&
            prevCap.identity.boneBase == id.boneBase &&
            prevCap.identity.signature == id.signature &&
            prevCap.identity.indexCount == id.indexCount) {
            ++ordinal;
        }
    }
    id.instanceCount = ordinal;

    uint32_t byteOffset = 0;
    if (!recordDraw(tracker, id, soVertexCount, &byteOffset, isSkinnedNpc)) return false;

    // Zero tail SO slots before strip capture so strip-cut restarts never leave stale w != 0 vertices.
    if (isTriangleStrip) {
        zeroClearSoRange(context, zeroSoChunk, soBuffer, byteOffset, soVertexCount * 16u);
    }

    Microsoft::WRL::ComPtr<ID3D11PixelShader> origPs;
    context->PSGetShader(&origPs, nullptr, nullptr);

    UINT soOff = byteOffset;
    context->PSSetShader(nullptr, nullptr, 0);
    context->GSSetShader(soGs, nullptr, 0);
    context->SOSetTargets(1u, &soBuffer, &soOff);

    invokeDraw();

    ID3D11Buffer* nullSo = nullptr;
    UINT zeroOff = 0;
    context->SOSetTargets(1u, &nullSo, &zeroOff);
    context->GSSetShader(nullptr, nullptr, 0);
    context->PSSetShader(origPs.Get(), nullptr, 0);
    return true;
}

bool WeaponMotionTracker::captureDrawIndexedInstanced(
    ID3D11DeviceContext* context,
    ID3D11Texture2D* expectedDepthTex,
    UINT indexCount,
    UINT instanceCount,
    UINT startIndex,
    INT baseVertex,
    UINT startInstance,
    DrawIndexedInstancedFn origDraw,
    bool onFoot,
    ID3D11DepthStencilView* expectedDsv,
    const WeaponCaptureShadowHint* shadowHint) {
    if (!origDraw || instanceCount == 0u || instanceCount > kSkinnedNpcMaxInstancesPerDraw) return false;
    return captureDrawCommon(
        device_.Get(), context, expectedDepthTex, expectedDsv, soBuffers_[curSlot_].Get(), zeroSoChunk_.Get(),
        draws_[curSlot_], indexCount, instanceCount, startIndex, baseVertex, startInstance, onFoot, shadowHint,
        [](void* t, ID3D11VertexShader* vs, uint64_t& h, VsMotionClass& cls) {
            return static_cast<WeaponMotionTracker*>(t)->lookupVsFrameCached(vs, h, cls);
        },
        [](void* t, ID3D11DeviceContext* ctx, ID3D11Texture2D* depthTex, ID3D11DepthStencilView* dsv, bool foot) {
            return static_cast<WeaponMotionTracker*>(t)->isOpaqueVisibleViewmodelDrawCached(ctx, depthTex, dsv, foot);
        },
        [](void* t, ID3D11DeviceContext* ctx, ID3D11Texture2D* depthTex, ID3D11DepthStencilView* dsv, bool rejectDyn) {
            return static_cast<WeaponMotionTracker*>(t)->isOpaqueVisibleSkinnedNpcDrawCached(ctx, depthTex, dsv, rejectDyn);
        },
        [](void* t, uint32_t inst) {
            return static_cast<WeaponMotionTracker*>(t)->isTrackedShipInstance(inst);
        },
        [](void* t, uint32_t inst) {
            static_cast<WeaponMotionTracker*>(t)->recordTrackedShipInstance(inst);
        },
        [](void* t, ID3D11VertexShader* vs, uint64_t h) {
            return static_cast<WeaponMotionTracker*>(t)->getOrCreateStreamOutGs(vs, h);
        },
        [](void* t, const WeaponDrawIdentity& id, uint32_t vc, uint32_t* off, bool isNpc) {
            return static_cast<WeaponMotionTracker*>(t)->recordCapturedDraw(id, vc, off, isNpc);
        },
        this,
        [&]() { origDraw(context, indexCount, instanceCount, startIndex, baseVertex, startInstance); });
}

bool WeaponMotionTracker::captureDrawIndexed(
    ID3D11DeviceContext* context,
    ID3D11Texture2D* expectedDepthTex,
    UINT indexCount,
    UINT startIndex,
    INT baseVertex,
    DrawIndexedFn origDraw,
    bool onFoot,
    ID3D11DepthStencilView* expectedDsv,
    const WeaponCaptureShadowHint* shadowHint) {
    if (!origDraw) return false;
    return captureDrawCommon(
        device_.Get(), context, expectedDepthTex, expectedDsv, soBuffers_[curSlot_].Get(), zeroSoChunk_.Get(),
        draws_[curSlot_], indexCount, 1u, startIndex, baseVertex, 0u, onFoot, shadowHint,
        [](void* t, ID3D11VertexShader* vs, uint64_t& h, VsMotionClass& cls) {
            return static_cast<WeaponMotionTracker*>(t)->lookupVsFrameCached(vs, h, cls);
        },
        [](void* t, ID3D11DeviceContext* ctx, ID3D11Texture2D* depthTex, ID3D11DepthStencilView* dsv, bool foot) {
            return static_cast<WeaponMotionTracker*>(t)->isOpaqueVisibleViewmodelDrawCached(ctx, depthTex, dsv, foot);
        },
        [](void* t, ID3D11DeviceContext* ctx, ID3D11Texture2D* depthTex, ID3D11DepthStencilView* dsv, bool rejectDyn) {
            return static_cast<WeaponMotionTracker*>(t)->isOpaqueVisibleSkinnedNpcDrawCached(ctx, depthTex, dsv, rejectDyn);
        },
        [](void* t, uint32_t inst) {
            return static_cast<WeaponMotionTracker*>(t)->isTrackedShipInstance(inst);
        },
        [](void* t, uint32_t inst) {
            static_cast<WeaponMotionTracker*>(t)->recordTrackedShipInstance(inst);
        },
        [](void* t, ID3D11VertexShader* vs, uint64_t h) {
            return static_cast<WeaponMotionTracker*>(t)->getOrCreateStreamOutGs(vs, h);
        },
        [](void* t, const WeaponDrawIdentity& id, uint32_t vc, uint32_t* off, bool isNpc) {
            return static_cast<WeaponMotionTracker*>(t)->recordCapturedDraw(id, vc, off, isNpc);
        },
        this,
        [&]() { origDraw(context, indexCount, startIndex, baseVertex); });
}

bool WeaponMotionTracker::resolve(ID3D11DeviceContext* context,
                                  float jitterNowX, float jitterNowY,
                                  float jitterPrevX, float jitterPrevY,
                                  bool viewmodelJittered,
                                  ID3D11ShaderResourceView* sceneDepthSrv) {
    hasResolvedMotion_ = false;
    matchedDraws_ = 0;
    matchedNpcDraws_ = 0;
    if (!device_ || !context || pendingWidth_ == 0 || pendingHeight_ == 0) return false;

    const auto& curDraws = draws_[curSlot_];
    const auto& prevDraws = draws_[curSlot_ ^ 1u];
    if (curDraws.empty() || prevDraws.empty()) return false;

    auto& weaponPairs = resolveWeaponPairs_;
    auto& npcPairs = resolveNpcPairs_;
    auto& usedPrev = resolveUsedPrev_;
    weaponPairs.clear();
    npcPairs.clear();
    usedPrev.assign(prevDraws.size(), 0u);
    for (const auto& cur : curDraws) {
        for (size_t j = 0; j < prevDraws.size(); ++j) {
            if (usedPrev[j]) continue;
            const auto& prev = prevDraws[j];
            if (cur.isSkinnedNpc == prev.isSkinnedNpc &&
                sameWeaponIdentity(cur.identity, prev.identity) &&
                cur.vertexCount == prev.vertexCount) {
                usedPrev[j] = 1u;
                const MatchedPair mp{cur.vertexOffsetBytes, prev.vertexOffsetBytes, cur.vertexCount, cur.isSkinnedNpc};
                if (cur.isSkinnedNpc) {
                    npcPairs.push_back(mp);
                } else {
                    weaponPairs.push_back(mp);
                }
                break;
            }
        }
    }
    if (weaponPairs.empty() && npcPairs.empty()) return false;
    if (!ensureTargets(pendingWidth_, pendingHeight_) || !motionRtv_ || !depthDsv_) return false;

    const float clearColor[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    context->ClearRenderTargetView(motionRtv_.Get(), clearColor);
    context->ClearDepthStencilView(depthDsv_.Get(), D3D11_CLEAR_DEPTH, 0.0f, 0);

    ID3D11RenderTargetView* rtv = motionRtv_.Get();
    const D3D11_VIEWPORT vp{0.0f, 0.0f, static_cast<float>(width_), static_cast<float>(height_), 0.0f, 1.0f};
    const float blendFactor[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    ID3D11Buffer* cbPtr = constants_.Get();

    context->OMSetRenderTargets(1, &rtv, depthDsv_.Get());
    context->OMSetDepthStencilState(depthStencilState_.Get(), 0);
    context->OMSetBlendState(blendState_.Get(), blendFactor, 0xFFFFFFFFu);
    context->RSSetState(rasterizerState_.Get());
    context->RSSetViewports(1, &vp);
    context->IASetInputLayout(inputLayout_.Get());
    context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    context->VSSetShader(rasterVs_.Get(), nullptr, 0);
    context->PSSetShader(rasterPs_.Get(), nullptr, 0);
    context->PSSetConstantBuffers(0, 1, &cbPtr);
    context->PSSetShaderResources(0, 1, &sceneDepthSrv);

    ID3D11Buffer* vbs[2] = {soBuffers_[curSlot_].Get(), soBuffers_[curSlot_ ^ 1u].Get()};
    const UINT strides[2] = {16u, 16u};

    auto uploadResolveCb = [&](float nearDenom, float coverageTag) {
        const float cb[12] = {
            static_cast<float>(width_),
            static_cast<float>(height_),
            worldNear_,
            nearDenom,
            jitterNowX - jitterPrevX,
            jitterNowY - jitterPrevY,
            viewmodelJittered ? 1.0f : 0.0f,
            (sceneDepthSrv != nullptr) ? 1.0f : 0.0f,
            coverageTag,
            0.0f,
            0.0f,
            0.0f
        };
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (SUCCEEDED(context->Map(constants_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped)) && mapped.pData) {
            std::memcpy(mapped.pData, cb, sizeof(cb));
            context->Unmap(constants_.Get(), 0);
        }
    };

    if (!weaponPairs.empty()) {
        uploadResolveCb(weaponNear_, 1.0f);
        for (const auto& mp : weaponPairs) {
            const UINT offsets[2] = {mp.curOffset, mp.prevOffset};
            context->IASetVertexBuffers(0, 2, vbs, strides, offsets);
            context->Draw(mp.vertexCount, 0);
            ++matchedDraws_;
        }
    }
    if (!npcPairs.empty()) {
        uploadResolveCb(worldNear_, 2.0f);
        for (const auto& mp : npcPairs) {
            const UINT offsets[2] = {mp.curOffset, mp.prevOffset};
            context->IASetVertexBuffers(0, 2, vbs, strides, offsets);
            context->Draw(mp.vertexCount, 0);
            ++matchedDraws_;
            ++matchedNpcDraws_;
        }
    }

    ID3D11ShaderResourceView* nullSrv = nullptr;
    context->PSSetShaderResources(0, 1, &nullSrv);
    ID3D11Buffer* nullVbs[2] = {nullptr, nullptr};
    const UINT zeroArr[2] = {0u, 0u};
    context->IASetVertexBuffers(0, 2, nullVbs, zeroArr, zeroArr);
    context->VSSetShader(nullptr, nullptr, 0);
    context->PSSetShader(nullptr, nullptr, 0);
    context->OMSetDepthStencilState(nullptr, 0);
    context->OMSetRenderTargets(0, nullptr, nullptr);
    hasResolvedMotion_ = (matchedDraws_ > 0);
    return hasResolvedMotion_;
}

} // namespace edpe
