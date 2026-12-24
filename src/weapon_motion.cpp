#include "weapon_motion.h"
#include "guarded_call.h"
#include "log.h"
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

edpe::FaultBudget g_weaponMotionFaultBudget("weapon_motion", 4u);

void logWeaponMotionFault(const char* site, const edpe::FaultLocation& loc, bool nowTripped) {
    wchar_t msg[256]{};
    edpe::formatFaultBudgetMessage(
        msg, 256u, site, loc,
        g_weaponMotionFaultBudget.faultCount(), g_weaponMotionFaultBudget.maxFaults(), nowTripped);
    EdpeLog(msg);
}

constexpr uint32_t kWeaponZeroChunkBytes = 1024u * 1024u;
constexpr uint32_t kInitialDrawMetaCapacity = 256u;

struct WeaponFrameConstantsData {
    float frameParams[4]; // x: width, y: height, z: worldNear, w: hasSceneDepth (0 or 1)
};
static_assert(sizeof(WeaponFrameConstantsData) == 16u, "WeaponFrameConstantsData must be 16 bytes");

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
    soDesc.BindFlags = D3D11_BIND_STREAM_OUTPUT | D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_VERTEX_BUFFER;
    D3D11_SHADER_RESOURCE_VIEW_DESC soSrvDesc{};
    soSrvDesc.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
    soSrvDesc.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
    soSrvDesc.Buffer.FirstElement = 0u;
    soSrvDesc.Buffer.NumElements = kWeaponSoPoolBytes / 16u;
    for (int i = 0; i < 2; ++i) {
        if (FAILED(device->CreateBuffer(&soDesc, nullptr, &soBuffers_[i])) ||
            FAILED(device->CreateShaderResourceView(soBuffers_[i].Get(), &soSrvDesc, &soSrvs_[i]))) {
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

    const D3D11_INPUT_ELEMENT_DESC drawIdxElement{
        "DRAW_INDEX", 0, DXGI_FORMAT_R32_UINT, 0, 0, D3D11_INPUT_PER_INSTANCE_DATA, 1
    };
    if (FAILED(device->CreateInputLayout(&drawIdxElement, 1u,
            vsBlob->GetBufferPointer(), vsBlob->GetBufferSize(), &rasterInputLayout_))) {
        shutdown();
        return false;
    }

    D3D11_BUFFER_DESC cbDesc{};
    cbDesc.ByteWidth = sizeof(WeaponFrameConstantsData);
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
    if (!ensureDrawMetaCapacity(kInitialDrawMetaCapacity)) {
        shutdown();
        return false;
    }
    return true;
}

void WeaponMotionTracker::shutdown() {
    soSrvs_[0].Reset();
    soSrvs_[1].Reset();
    soBuffers_[0].Reset();
    soBuffers_[1].Reset();
    zeroSoChunk_.Reset();
    rasterVs_.Reset();
    rasterPs_.Reset();
    rasterInputLayout_.Reset();
    constants_.Reset();
    drawMetaSrv_.Reset();
    drawMetaBuf_.Reset();
    drawIndexVb_.Reset();
    drawMetaCapacity_ = 0u;
    depthStencilState_.Reset();
    rasterizerState_.Reset();
    blendState_.Reset();
    motionTex_.Reset();
    motionRtv_.Reset();
    motionSrv_.Reset();
    depthTex_.Reset();
    depthDsv_.Reset();
    std::memset(vsFrameCache_, 0, sizeof(vsFrameCache_));
    lastVs_ = nullptr;
    lastVsHash_ = 0u;
    lastVsState_ = 0u;
    std::memset(dsFrameCache_, 0, sizeof(dsFrameCache_));
    std::memset(bsFrameCache_, 0, sizeof(bsFrameCache_));
    seenVsCacheEpoch_ = 0u;
    seenBsCacheEpoch_ = 0u;
    seenDsCacheEpoch_ = 0u;
    vsClassCache_.clear();
    soGsCache_.clear();
    trackedShipInstanceCount_[0] = 0u;
    trackedShipInstanceCount_[1] = 0u;
    {
        std::lock_guard<std::mutex> lock(shipPoolMutex_);
        trackedShipSphereCount_[0] = 0u;
        trackedShipSphereCount_[1] = 0u;
        hasTrackedShips_.store(false, std::memory_order_release);
        vb0Lease_.resource = nullptr;
        vb0Lease_.context = nullptr;
        vb0Lease_.realPtr = nullptr;
        vb0Lease_.byteWidth = 0u;
        vb0Lease_.active = false;
        vb0Lease_.flushed = false;
        vb0Lease_.ramBuffer.clear();
        vb0Lease_.ramBuffer.shrink_to_fit();
        vb0LeaseActive_.store(false, std::memory_order_release);
        observedVb0Res_.store(nullptr, std::memory_order_release);
        observedVb0Bytes_.store(0u, std::memory_order_release);
        observedT33Res_.store(nullptr, std::memory_order_release);
        curFrame_.store(0u, std::memory_order_release);
        lastShipSeedFrame_.store(0u, std::memory_order_release);
        vb0T33Indices_.clear();
        vb0T33Count_.store(0u, std::memory_order_release);
        t33Snapshot_.clear();
    }
    device_.Reset();
    draws_[0].clear();
    draws_[1].clear();
    captureOrdinals_.clear();
    resolveMatcher_.clear();
    resolveWeaponPairs_.clear();
    resolveNpcPairs_.clear();
    resolveMetaBatch_.clear();
    resolveDrawVerts_.clear();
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

bool WeaponMotionTracker::ensureDrawMetaCapacity(uint32_t required) {
    if (!device_ || required == 0u) return false;
    if (required <= drawMetaCapacity_ && drawMetaBuf_ && drawMetaSrv_ && drawIndexVb_) {
        return true;
    }
    uint32_t newCap = (drawMetaCapacity_ > kInitialDrawMetaCapacity) ? drawMetaCapacity_ : kInitialDrawMetaCapacity;
    while (newCap < required) {
        if (newCap > (UINT32_MAX / 2u)) return false;
        newCap *= 2u;
    }
    const uint64_t metaBytes = static_cast<uint64_t>(newCap) * sizeof(WeaponDrawMetaData);
    const uint64_t idxBytes = static_cast<uint64_t>(newCap) * sizeof(uint32_t);
    if (metaBytes > UINT32_MAX || idxBytes > UINT32_MAX) return false;

    D3D11_BUFFER_DESC metaDesc{};
    metaDesc.ByteWidth = static_cast<UINT>(metaBytes);
    metaDesc.Usage = D3D11_USAGE_DYNAMIC;
    metaDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    metaDesc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    metaDesc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
    metaDesc.StructureByteStride = sizeof(WeaponDrawMetaData);

    D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
    srvDesc.Format = DXGI_FORMAT_UNKNOWN;
    srvDesc.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
    srvDesc.Buffer.FirstElement = 0u;
    srvDesc.Buffer.NumElements = newCap;

    std::vector<uint32_t> indices(newCap);
    for (uint32_t i = 0u; i < newCap; ++i) {
        indices[i] = i;
    }
    D3D11_BUFFER_DESC vbDesc{};
    vbDesc.ByteWidth = static_cast<UINT>(idxBytes);
    vbDesc.Usage = D3D11_USAGE_IMMUTABLE;
    vbDesc.BindFlags = D3D11_BIND_VERTEX_BUFFER;
    D3D11_SUBRESOURCE_DATA vbInit{};
    vbInit.pSysMem = indices.data();

    Microsoft::WRL::ComPtr<ID3D11Buffer> newMetaBuf;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> newMetaSrv;
    Microsoft::WRL::ComPtr<ID3D11Buffer> newIdxVb;
    if (FAILED(device_->CreateBuffer(&metaDesc, nullptr, &newMetaBuf)) ||
        FAILED(device_->CreateShaderResourceView(newMetaBuf.Get(), &srvDesc, &newMetaSrv)) ||
        FAILED(device_->CreateBuffer(&vbDesc, &vbInit, &newIdxVb))) {
        return false;
    }

    drawMetaBuf_ = std::move(newMetaBuf);
    drawMetaSrv_ = std::move(newMetaSrv);
    drawIndexVb_ = std::move(newIdxVb);
    drawMetaCapacity_ = newCap;
    return true;
}

void WeaponMotionTracker::beginFrame(ID3D11DeviceContext* context, UINT width, UINT height,
                                     float worldNear, float weaponNear) {
    (void)context;
    curSlot_ ^= 1u;
    draws_[curSlot_].clear();
    captureOrdinals_.reset();
    trackedShipInstanceCount_[curSlot_] = 0u;
    {
        std::lock_guard<std::mutex> lock(shipPoolMutex_);
        trackedShipSphereCount_[curSlot_] = 0u;
        refreshHasTrackedShipsLocked();
    }
    const uint64_t curVsEpoch = vsCacheEpoch_.load(std::memory_order_acquire);
    if (seenVsCacheEpoch_ != curVsEpoch) {
        std::memset(vsFrameCache_, 0, sizeof(vsFrameCache_));
        lastVs_ = nullptr;
        lastVsHash_ = 0u;
        lastVsState_ = 0u;
        seenVsCacheEpoch_ = curVsEpoch;
    }
    const uint64_t curDsEpoch = dsCacheEpoch_.load(std::memory_order_acquire);
    if (seenDsCacheEpoch_ != curDsEpoch) {
        std::memset(dsFrameCache_, 0, sizeof(dsFrameCache_));
        seenDsCacheEpoch_ = curDsEpoch;
    } else {
        std::memset(dsFrameCache_, 0, sizeof(dsFrameCache_));
    }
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
                                             bool isSkinnedNpc,
                                             bool isKnownSkinnedNpc) {
    if (!vertexCount) return false;
    const uint32_t bytes = vertexCount * 16u; // float4 clipPos
    if (bytes > kWeaponSoPoolBytes || writeCursorBytes_ > kWeaponSoPoolBytes - bytes) {
        return false;
    }
    const uint32_t offset = writeCursorBytes_;
    writeCursorBytes_ += bytes;
    draws_[curSlot_].push_back({identity, offset, vertexCount, isSkinnedNpc, isSkinnedNpc && isKnownSkinnedNpc});
    if (outByteOffset) *outByteOffset = offset;
    return true;
}

bool WeaponMotionTracker::lookupVsFrameCached(ID3D11VertexShader* vs,
                                              uint64_t& outHash,
                                              VsMotionClass& outClass) {
    if (!vs) return false;
    const uint32_t epochNow = vsCacheEpoch_.load(std::memory_order_acquire);
    if (vsFrameCacheLastEpoch_ != epochNow) {
        std::memset(static_cast<void*>(vsFrameCache_), 0, sizeof(vsFrameCache_));
        lastVs_ = nullptr;
        lastVsHash_ = 0u;
        lastVsState_ = 0u;
        vsFrameCacheLastEpoch_ = epochNow;
    }
    if (lastVs_ == vs && lastVsState_ != 0u) {
        if (lastVsState_ == 1u) return false;
        outHash = lastVsHash_;
        outClass = static_cast<VsMotionClass>(lastVsState_ - 2u);
        return true;
    }
    const uintptr_t addr = reinterpret_cast<uintptr_t>(vs);
    const size_t idx = ((addr >> 4) ^ (addr >> 13)) & (kVsFrameCacheSize - 1u);
    auto& entry = vsFrameCache_[idx];
    if (entry.vs == vs && entry.state != 0u) {
        lastVs_ = vs;
        lastVsHash_ = entry.hash;
        lastVsState_ = entry.state;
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
        lastVs_ = vs;
        lastVsHash_ = 0u;
        lastVsState_ = 1u;
        return false;
    }
    const VsMotionClass cls = classifyVsCached(vs, vsHash);
    entry.vs = vs;
    entry.hash = vsHash;
    entry.state = static_cast<uint8_t>(2u + static_cast<uint8_t>(cls));
    lastVs_ = vs;
    lastVsHash_ = vsHash;
    lastVsState_ = entry.state;
    outHash = vsHash;
    outClass = cls;
    return true;
}

uint8_t WeaponMotionTracker::lookupDsFlagsCached(ID3D11DepthStencilState* ds) {
    if (!ds) return 0u;
    const uint64_t epochNow = dsCacheEpoch_.load(std::memory_order_acquire);
    if (seenDsCacheEpoch_ != epochNow) {
        std::memset(static_cast<void*>(dsFrameCache_), 0, sizeof(dsFrameCache_));
        seenDsCacheEpoch_ = epochNow;
    }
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
    const uint64_t epochNow = bsCacheEpoch_.load(std::memory_order_acquire);
    if (seenBsCacheEpoch_ != epochNow) {
        std::memset(static_cast<void*>(bsFrameCache_), 0, sizeof(bsFrameCache_));
        seenBsCacheEpoch_ = epochNow;
    }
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
                                                             bool onFoot,
                                                             const WeaponCaptureShadowHint* shadowHint) {
    if (!context || !expectedDepthTex) return false;

    if (shadowHint && shadowHint->hasPs) {
        if (!shadowHint->ps) return false;
    }
    if (shadowHint && shadowHint->hasBs) {
        if (shadowHint->bsSampleMask == 0u || !shadowHint->bsOpaque) return false;
    }
    if (shadowHint && shadowHint->hasOm) {
        if (!shadowHint->rtv0NonNull || !shadowHint->dsv) return false;
    }

    const bool haveShadowDsFlags =
        (shadowHint && shadowHint->hasDs && (!shadowHint->dsNonNull || (shadowHint->dsFlags & 0x01u) != 0u));
    if (haveShadowDsFlags) {
        if (!shadowHint->dsNonNull) return false;
        const uint32_t maskedRef = shadowHint->stencilRef & kDynamicViewmodelStencilMask;
        if (onFoot ? (maskedRef != kWeaponStencilBit) : (maskedRef == 0u)) return false;
        const uint8_t dsFlags = shadowHint->dsFlags;
        if ((dsFlags & 0x06u) != 0x06u) return false; // depthOk + stencilWrites
        if (onFoot ? ((dsFlags & 0x08u) == 0u) : ((dsFlags & 0x10u) == 0u)) return false;
    } else {
        Microsoft::WRL::ComPtr<ID3D11DepthStencilState> ds;
        UINT stencilRef = 0;
        context->OMGetDepthStencilState(&ds, &stencilRef);
        if (!ds) return false;
        const uint32_t maskedRef = stencilRef & kDynamicViewmodelStencilMask;
        if (onFoot ? (maskedRef != kWeaponStencilBit) : (maskedRef == 0u)) return false;

        const uint8_t dsFlags = lookupDsFlagsCached(ds.Get());
        if ((dsFlags & 0x06u) != 0x06u) return false; // depthOk + stencilWrites
        if (onFoot ? ((dsFlags & 0x08u) == 0u) : ((dsFlags & 0x10u) == 0u)) return false;
    }

    const bool haveShadowOmMatch =
        (shadowHint && shadowHint->hasOm && shadowHint->rtv0NonNull &&
         expectedDsv && shadowHint->dsv == expectedDsv);
    if (!haveShadowOmMatch) {
        Microsoft::WRL::ComPtr<ID3D11RenderTargetView> rtv0;
        Microsoft::WRL::ComPtr<ID3D11DepthStencilView> dsv;
        context->OMGetRenderTargets(1u, rtv0.GetAddressOf(), dsv.GetAddressOf());
        if (!rtv0 || !dsv) return false;
        if (!expectedDsv || dsv.Get() != expectedDsv) {
            Microsoft::WRL::ComPtr<ID3D11Resource> dsvRes;
            dsv->GetResource(&dsvRes);
            if (dsvRes.Get() != static_cast<ID3D11Resource*>(expectedDepthTex)) return false;
        }
    }

    if (!(shadowHint && shadowHint->hasPs)) {
        Microsoft::WRL::ComPtr<ID3D11PixelShader> ps;
        context->PSGetShader(&ps, nullptr, nullptr);
        if (!ps) return false;
    }

    if (!(shadowHint && shadowHint->hasBs)) {
        Microsoft::WRL::ComPtr<ID3D11BlendState> bs;
        FLOAT blendFactor[4]{};
        UINT sampleMask = 0;
        context->OMGetBlendState(&bs, blendFactor, &sampleMask);
        if (sampleMask == 0u) return false;
        if (!isBlendStateOpaqueCached(bs.Get())) return false;
    }
    return true;
}

bool WeaponMotionTracker::isOpaqueVisibleSkinnedNpcDrawCached(ID3D11DeviceContext* context,
                                                              ID3D11Texture2D* expectedDepthTex,
                                                              ID3D11DepthStencilView* expectedDsv,
                                                              bool rejectDynamicStencil,
                                                              const WeaponCaptureShadowHint* shadowHint) {
    if (!context || !expectedDepthTex) return false;

    if (shadowHint && shadowHint->hasPs) {
        if (!shadowHint->ps) return false;
    }
    if (shadowHint && shadowHint->hasBs) {
        if (shadowHint->bsSampleMask == 0u || !shadowHint->bsOpaque) return false;
    }
    if (shadowHint && shadowHint->hasOm) {
        if (!shadowHint->rtv0NonNull || !shadowHint->dsv) return false;
    }
    if (rejectDynamicStencil && shadowHint && shadowHint->hasDs && shadowHint->dsNonNull &&
        (shadowHint->stencilRef & kDynamicViewmodelStencilMask) != 0u) {
        return false;
    }

    const bool haveShadowOmMatch =
        (shadowHint && shadowHint->hasOm && shadowHint->rtv0NonNull &&
         expectedDsv && shadowHint->dsv == expectedDsv);
    if (!haveShadowOmMatch) {
        Microsoft::WRL::ComPtr<ID3D11RenderTargetView> rtv0;
        Microsoft::WRL::ComPtr<ID3D11DepthStencilView> dsv;
        context->OMGetRenderTargets(1u, rtv0.GetAddressOf(), dsv.GetAddressOf());
        if (!rtv0 || !dsv) return false;
        if (!expectedDsv || dsv.Get() != expectedDsv) {
            Microsoft::WRL::ComPtr<ID3D11Resource> dsvRes;
            dsv->GetResource(&dsvRes);
            if (dsvRes.Get() != static_cast<ID3D11Resource*>(expectedDepthTex)) return false;
        }
    }

    const bool haveShadowDsFlags =
        (shadowHint && shadowHint->hasDs && (!shadowHint->dsNonNull || (shadowHint->dsFlags & 0x01u) != 0u));
    if (haveShadowDsFlags) {
        if (shadowHint->dsNonNull) {
            if ((shadowHint->dsFlags & 0x02u) == 0u) return false;
            if (rejectDynamicStencil && (shadowHint->stencilRef & kDynamicViewmodelStencilMask) != 0u) return false;
        }
    } else {
        Microsoft::WRL::ComPtr<ID3D11DepthStencilState> ds;
        UINT stencilRef = 0;
        context->OMGetDepthStencilState(&ds, &stencilRef);
        if (ds) {
            if ((lookupDsFlagsCached(ds.Get()) & 0x02u) == 0u) return false;
            if (rejectDynamicStencil && (stencilRef & kDynamicViewmodelStencilMask) != 0u) return false;
        }
    }

    if (!(shadowHint && shadowHint->hasPs)) {
        Microsoft::WRL::ComPtr<ID3D11PixelShader> ps;
        context->PSGetShader(&ps, nullptr, nullptr);
        if (!ps) return false;
    }

    if (!(shadowHint && shadowHint->hasBs)) {
        Microsoft::WRL::ComPtr<ID3D11BlendState> bs;
        FLOAT blendFactor[4]{};
        UINT sampleMask = 0;
        context->OMGetBlendState(&bs, blendFactor, &sampleMask);
        if (sampleMask == 0u) return false;
        if (!isBlendStateOpaqueCached(bs.Get())) return false;
    }
    return true;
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
        hasTrackedShips_.store(true, std::memory_order_release);
    }
}

void WeaponMotionTracker::resetTrackedShips() noexcept {
    trackedShipInstanceCount_[0] = 0u;
    trackedShipInstanceCount_[1] = 0u;
    std::lock_guard<std::mutex> lock(shipPoolMutex_);
    trackedShipSphereCount_[0] = 0u;
    trackedShipSphereCount_[1] = 0u;
    hasTrackedShips_.store(false, std::memory_order_release);
}

bool WeaponMotionTracker::isTrackedShipInstance(uint32_t startInstance) const noexcept {
    if (startInstance == 0u) return false;
    const uint32_t cur = curSlot_;
    const uint32_t curCount = trackedShipInstanceCount_[cur];
    for (uint32_t i = 0u; i < curCount; ++i) {
        if (trackedShipInstances_[cur][i] == startInstance) return true;
    }
    bool allowPrevSlot = false;
    {
        std::lock_guard<std::mutex> lock(shipPoolMutex_);
        allowPrevSlot = (t33Snapshot_.empty() && vb0T33Indices_.empty());
    }
    if (!allowPrevSlot) return false;
    const uint32_t prev = cur ^ 1u;
    const uint32_t prevCount = trackedShipInstanceCount_[prev];
    for (uint32_t i = 0u; i < prevCount; ++i) {
        if (trackedShipInstances_[prev][i] == startInstance) return true;
    }
    return false;
}

void* WeaponMotionTracker::onVb0MapDiscard(ID3D11Resource* resource,
                                           ID3D11DeviceContext* context,
                                           void* realPtr,
                                           uint32_t byteWidth) {
    if (!resource || !context || !realPtr || byteWidth < 64u ||
        (byteWidth % 8u) != 0u || byteWidth > kMaxVb0BounceBytes) {
        return realPtr;
    }
    std::lock_guard<std::mutex> lock(shipPoolMutex_);
    if (vb0Lease_.active) {
        return realPtr;
    }
    if (vb0Lease_.ramBuffer.size() < byteWidth) {
        vb0Lease_.ramBuffer.resize(byteWidth, 0u);
    } else {
        std::memset(vb0Lease_.ramBuffer.data(), 0, byteWidth);
    }
    vb0Lease_.resource = resource;
    vb0Lease_.context = context;
    vb0Lease_.realPtr = realPtr;
    vb0Lease_.byteWidth = byteWidth;
    vb0Lease_.active = true;
    vb0Lease_.flushed = false;
    vb0LeaseActive_.store(true, std::memory_order_release);
    return vb0Lease_.ramBuffer.data();
}

bool WeaponMotionTracker::flushVb0BeforeUnmap(ID3D11Resource* resource,
                                              ID3D11DeviceContext* context) {
    if (!vb0LeaseActive_.load(std::memory_order_acquire) || !resource || !context) {
        return false;
    }
    std::lock_guard<std::mutex> lock(shipPoolMutex_);
    if (vb0Lease_.active && !vb0Lease_.flushed &&
        vb0Lease_.resource == resource && vb0Lease_.context == context) {
        if (vb0Lease_.realPtr && vb0Lease_.byteWidth > 0u &&
            vb0Lease_.ramBuffer.size() >= vb0Lease_.byteWidth) {
            std::memcpy(vb0Lease_.realPtr, vb0Lease_.ramBuffer.data(), vb0Lease_.byteWidth);
        }
        vb0Lease_.realPtr = nullptr;
        vb0Lease_.flushed = true;
        return true;
    }
    return false;
}

void WeaponMotionTracker::extractVb0AfterUnmap() {
    if (!vb0LeaseActive_.load(std::memory_order_acquire)) {
        return;
    }
    std::lock_guard<std::mutex> lock(shipPoolMutex_);
    if (vb0Lease_.active && vb0Lease_.flushed) {
        const size_t count = static_cast<size_t>(vb0Lease_.byteWidth) / 8u;
        vb0T33Indices_.resize(count);
        vb0T33Count_.store(count, std::memory_order_release);
        const uint8_t* src = vb0Lease_.ramBuffer.data();
        for (size_t i = 0; i < count; ++i) {
            uint32_t idx = 0u;
            std::memcpy(&idx, src + i * 8u, sizeof(idx));
            vb0T33Indices_[i] = idx;
        }
        vb0Lease_.resource = nullptr;
        vb0Lease_.context = nullptr;
        vb0Lease_.realPtr = nullptr;
        vb0Lease_.byteWidth = 0u;
        vb0Lease_.active = false;
        vb0Lease_.flushed = false;
        vb0LeaseActive_.store(false, std::memory_order_release);
    }
}

void WeaponMotionTracker::updateVb0Snapshot(const void* data, size_t byteWidth) {
    if (!data || byteWidth < 8u || byteWidth > kMaxVb0BounceBytes) return;
    const size_t count = byteWidth / 8u;
    const auto* src = static_cast<const uint8_t*>(data);
    std::lock_guard<std::mutex> lock(shipPoolMutex_);
    vb0T33Indices_.resize(count);
    vb0T33Count_.store(count, std::memory_order_release);
    for (size_t i = 0; i < count; ++i) {
        uint32_t idx = 0u;
        std::memcpy(&idx, src + i * 8u, sizeof(idx));
        vb0T33Indices_[i] = idx;
    }
}

void WeaponMotionTracker::updateT33Snapshot(const uint8_t* data, size_t byteWidth, ID3D11Resource* res) {
    constexpr size_t kT33Stride = 336u;
    constexpr size_t kMaxT33Records = 32768u;
    if (!data || byteWidth < kT33Stride) return;
    if (res != nullptr) {
        ID3D11Resource* expected = observedT33Res_.load(std::memory_order_relaxed);
        if (expected != nullptr && expected != res) return;
    }
    const size_t count = (std::min)(byteWidth / kT33Stride, kMaxT33Records);
    std::lock_guard<std::mutex> lock(shipPoolMutex_);
    t33Snapshot_.resize(count);
    for (size_t i = 0; i < count; ++i) {
        const uint8_t* rec = data + i * kT33Stride;
        ShipPoolEntry entry{};
        std::memcpy(entry.pos, rec + 16u, sizeof(entry.pos));
        std::memcpy(&entry.dynRadius, rec + 288u, sizeof(entry.dynRadius));
        t33Snapshot_[i] = entry;
    }
}

void WeaponMotionTracker::recordTrackedShipSphereLocked(const float pos[3], float radius) noexcept {
    const uint32_t slot = curSlot_;
    const uint32_t count = trackedShipSphereCount_[slot];
    for (uint32_t i = 0u; i < count; ++i) {
        auto& s = trackedShipSpheres_[slot][i];
        const float dx = pos[0] - s.pos[0];
        const float dy = pos[1] - s.pos[1];
        const float dz = pos[2] - s.pos[2];
        if (dx * dx + dy * dy + dz * dz <= 64.0f) {
            if (radius > s.radius) s.radius = radius;
            return;
        }
    }
    if (count < kMaxTrackedShipSpheres) {
        auto& dst = trackedShipSpheres_[slot][count];
        dst.pos[0] = pos[0];
        dst.pos[1] = pos[1];
        dst.pos[2] = pos[2];
        dst.radius = radius;
        trackedShipSphereCount_[slot] = count + 1u;
        hasTrackedShips_.store(true, std::memory_order_release);
    }
}

void WeaponMotionTracker::observeShipSeedBuffers(ID3D11DeviceContext* context,
                                                 uint32_t startInstance,
                                                 uint32_t instanceCount) {
    const uint64_t frame = curFrame_.load(std::memory_order_relaxed);
    lastShipSeedFrame_.store(frame != 0u ? frame : 1u, std::memory_order_release);

    if (context) {
        Microsoft::WRL::ComPtr<ID3D11Buffer> vb0;
        UINT vbStride = 0u, vbOff = 0u;
        context->IAGetVertexBuffers(0u, 1u, vb0.GetAddressOf(), &vbStride, &vbOff);
        if (vb0 && vbStride == 8u && vbOff == 0u) {
            ID3D11Resource* vbRes = static_cast<ID3D11Resource*>(vb0.Get());
            if (vbRes != observedVb0Res_.load(std::memory_order_relaxed)) {
                D3D11_BUFFER_DESC desc{};
                vb0->GetDesc(&desc);
                if (desc.Usage == D3D11_USAGE_DYNAMIC &&
                    (desc.BindFlags & D3D11_BIND_VERTEX_BUFFER) != 0u &&
                    desc.ByteWidth >= 64u && (desc.ByteWidth % 8u) == 0u &&
                    desc.ByteWidth <= kMaxVb0BounceBytes) {
                    observedVb0Bytes_.store(desc.ByteWidth, std::memory_order_release);
                    observedVb0Res_.store(vbRes, std::memory_order_release);
                }
            }
        }
        {
            Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> t33Srv;
            context->VSGetShaderResources(33u, 1u, t33Srv.GetAddressOf());
            if (t33Srv) {
                Microsoft::WRL::ComPtr<ID3D11Resource> t33Res;
                t33Srv->GetResource(t33Res.GetAddressOf());
                if (t33Res && t33Res.Get() != observedT33Res_.load(std::memory_order_relaxed)) {
                    observedT33Res_.store(t33Res.Get(), std::memory_order_release);
                }
            }
        }
    }

    std::lock_guard<std::mutex> lock(shipPoolMutex_);
    if (instanceCount == 0u || vb0T33Indices_.empty() || t33Snapshot_.empty()) return;
    if (startInstance > vb0T33Indices_.size() ||
        instanceCount > vb0T33Indices_.size() - startInstance) {
        return;
    }
    for (uint32_t k = 0u; k < instanceCount; ++k) {
        const uint32_t t33Idx = vb0T33Indices_[startInstance + k];
        if (t33Idx >= t33Snapshot_.size()) continue;
        const ShipPoolEntry& e = t33Snapshot_[t33Idx];
        if (!std::isfinite(e.pos[0]) || !std::isfinite(e.pos[1]) || !std::isfinite(e.pos[2])) {
            continue;
        }
        if (!std::isfinite(e.dynRadius) || e.dynRadius >= 125.0f) {
            continue;
        }
        const float rad = (e.dynRadius > 0.5f) ? e.dynRadius : 15.0f;
        recordTrackedShipSphereLocked(e.pos, rad);
    }
}

bool WeaponMotionTracker::isTrackedShipAttachmentDraw(ID3D11DeviceContext* context,
                                                      uint32_t startInstance,
                                                      uint32_t instanceCount) const {
    if (instanceCount == 0u || !context ||
        !hasTrackedShips_.load(std::memory_order_acquire)) {
        return false;
    }
    if (!(instanceCount == 1u && isTrackedShipInstance(startInstance))) {
        const size_t t33Count = vb0T33Count_.load(std::memory_order_acquire);
        if (t33Count == 0u ||
            static_cast<size_t>(startInstance) > t33Count ||
            static_cast<size_t>(instanceCount) > t33Count - static_cast<size_t>(startInstance)) {
            return false;
        }
    }
    if (ID3D11Resource* expectedVb0 = observedVb0Res_.load(std::memory_order_acquire)) {
        Microsoft::WRL::ComPtr<ID3D11Buffer> vb0;
        UINT stride = 0u;
        UINT off = 0u;
        context->IAGetVertexBuffers(0u, 1u, vb0.GetAddressOf(), &stride, &off);
        if (vb0.Get() != expectedVb0 || stride != 8u || off != 0u) {
            return false;
        }
    }
    if (ID3D11Resource* expectedT33 = observedT33Res_.load(std::memory_order_acquire)) {
        Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> t33Srv;
        context->VSGetShaderResources(33u, 1u, t33Srv.GetAddressOf());
        Microsoft::WRL::ComPtr<ID3D11Resource> t33Res;
        if (t33Srv) {
            t33Srv->GetResource(t33Res.GetAddressOf());
        }
        if (t33Res.Get() != expectedT33) {
            return false;
        }
    }
    if (instanceCount == 1u && isTrackedShipInstance(startInstance)) return true;

    std::lock_guard<std::mutex> lock(shipPoolMutex_);
    if (trackedShipSphereCount_[0] == 0u && trackedShipSphereCount_[1] == 0u) return false;
    if (vb0T33Indices_.empty() || t33Snapshot_.empty()) return false;
    if (startInstance > vb0T33Indices_.size() ||
        instanceCount > vb0T33Indices_.size() - startInstance) {
        return false;
    }
    for (uint32_t k = 0u; k < instanceCount; ++k) {
        const uint32_t t33Idx = vb0T33Indices_[startInstance + k];
        if (t33Idx >= t33Snapshot_.size()) return false;
        const ShipPoolEntry& e = t33Snapshot_[t33Idx];
        if (!std::isfinite(e.dynRadius) || e.dynRadius <= 0.05f || e.dynRadius >= 125.0f ||
            !std::isfinite(e.pos[0]) || !std::isfinite(e.pos[1]) || !std::isfinite(e.pos[2])) {
            return false;
        }
        bool matched = false;
        for (uint32_t slot = 0u; slot < 2u && !matched; ++slot) {
            const uint32_t count = trackedShipSphereCount_[slot];
            for (uint32_t i = 0u; i < count; ++i) {
                const auto& s = trackedShipSpheres_[slot][i];
                const float maxDist = (std::max)(s.radius, 10.0f) + e.dynRadius + 6.0f;
                const float dx = e.pos[0] - s.pos[0];
                const float dy = e.pos[1] - s.pos[1];
                const float dz = e.pos[2] - s.pos[2];
                if (dx * dx + dy * dy + dz * dz <= maxDist * maxDist) {
                    matched = true;
                    break;
                }
            }
        }
        if (!matched) return false;
    }
    return true;
}

uint32_t WeaponMotionTracker::computeObjectKey(uint32_t startInstance, uint32_t instanceCount) const noexcept {
    std::lock_guard<std::mutex> lock(shipPoolMutex_);
    return computeWeaponObjectKey(vb0T33Indices_.data(), vb0T33Indices_.size(), startInstance, instanceCount);
}

VsMotionClass WeaponMotionTracker::classifyVsCached(ID3D11VertexShader* vs, uint64_t vsHash) {
    if (isSkinnedNpcVertexShader(vsHash)) return VsMotionClass::KnownSkinnedNpc;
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
                                   bool isSkinnedNpc, ID3D11PixelShader* boundPs,
                                   uint32_t instanceCount, uint32_t startIndex, int32_t baseVertex) {
    Microsoft::WRL::ComPtr<ID3D11Buffer> ib;
    DXGI_FORMAT ibFmt = DXGI_FORMAT_UNKNOWN;
    UINT ibOff = 0;
    context->IAGetIndexBuffer(&ib, &ibFmt, &ibOff);
    ID3D11Buffer* vbs[2]{};
    UINT vbStrides[2]{};
    UINT vbOffs[2]{};
    context->IAGetVertexBuffers(0, 2, vbs, vbStrides, vbOffs);
    uint64_t h = vsHash;
    h ^= reinterpret_cast<uintptr_t>(ib.Get()) * 11400714819323198485ull;
    h ^= (static_cast<uint64_t>(ibOff) << 17);
    for (UINT slot = 0; slot < 2; ++slot) {
        if (vbs[slot]) {
            h ^= reinterpret_cast<uintptr_t>(vbs[slot]) *
                 (slot == 0 ? 14029467366897019727ull : 9650029242287828579ull);
            h ^= (static_cast<uint64_t>(vbOffs[slot]) << (7 + slot * 11)) ^
                 (static_cast<uint64_t>(vbStrides[slot]) << (29 + slot * 7));
            vbs[slot]->Release();
        }
    }
    h ^= static_cast<uint64_t>(startIndex) * 1609587929392839161ull;
    h ^= static_cast<uint64_t>(static_cast<uint32_t>(baseVertex)) * 2862933555777941757ull;
    if (isSkinnedNpc) {
        if (boundPs) {
            uint64_t psHash = 0;
            UINT psHashSize = sizeof(psHash);
            if (SUCCEEDED(boundPs->GetPrivateData(kEdpeShaderHashGuid, &psHashSize, &psHash)) &&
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
    WeaponCaptureOrdinalTable& captureOrdinals,
    UINT indexCount,
    UINT instanceCount,
    UINT startIndex,
    INT baseVertex,
    UINT startInstance,
    bool onFoot,
    const WeaponCaptureShadowHint* shadowHint,
    bool (*lookupVs)(void*, ID3D11VertexShader*, uint64_t&, VsMotionClass&),
    bool (*checkViewmodel)(void*, ID3D11DeviceContext*, ID3D11Texture2D*, ID3D11DepthStencilView*, bool, const WeaponCaptureShadowHint*),
    bool (*checkSkinnedNpc)(void*, ID3D11DeviceContext*, ID3D11Texture2D*, ID3D11DepthStencilView*, bool, const WeaponCaptureShadowHint*),
    bool (*isShipAttach)(void*, ID3D11DeviceContext*, uint32_t, uint32_t),
    void (*recShipInst)(void*, uint32_t),
    void (*observeShipSeed)(void*, ID3D11DeviceContext*, uint32_t, uint32_t),
    uint32_t (*computeObjKey)(void*, uint32_t, uint32_t),
    ID3D11GeometryShader* (*getSoGs)(void*, ID3D11VertexShader*, uint64_t),
    bool (*recordDraw)(void*, const WeaponDrawIdentity&, uint32_t, uint32_t*, bool, bool),
    void* tracker,
    DrawFn&& invokeDraw) {
    if (!device || !context || !soBuffer) return false;
    if (indexCount < 3u || indexCount > kWeaponMaxSoVerticesPerDraw) return false;
    if (instanceCount == 0u || instanceCount > kSkinnedNpcMaxInstancesPerDraw) return false;
    if (shadowHint) {
        if (shadowHint->hasOm && (!shadowHint->rtv0NonNull || !shadowHint->dsv ||
                                  (expectedDsv && shadowHint->dsv != expectedDsv))) {
            return false;
        }
        if (shadowHint->hasPs && !shadowHint->ps) return false;
        if (shadowHint->hasBs && (shadowHint->bsSampleMask == 0u || !shadowHint->bsOpaque)) return false;
        if (shadowHint->hasDs && shadowHint->dsNonNull &&
            (shadowHint->dsFlags & 0x01u) != 0u && (shadowHint->dsFlags & 0x02u) == 0u) {
            return false;
        }
    }

    bool isSkinnedNpc = false;
    bool isKnownSkinnedNpc = false;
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
    if ((vsClass == VsMotionClass::KnownSkinnedNpc || vsClass == VsMotionClass::SkinnedNpc) &&
        checkSkinnedNpc(tracker, context, expectedDepthTex, expectedDsv, false, shadowHint)) {
        isSkinnedNpc = true;
        isKnownSkinnedNpc = (vsClass == VsMotionClass::KnownSkinnedNpc);
    } else if (vsClass == VsMotionClass::ShipSeed &&
               !hasDynamicShadowStencil &&
               checkSkinnedNpc(tracker, context, expectedDepthTex, expectedDsv, true, shadowHint)) {
        isSkinnedNpc = true;
        if (instanceCount == 1u && startInstance != 0u) {
            recShipInst(tracker, startInstance);
        }
        observeShipSeed(tracker, context, startInstance, instanceCount);
    } else if (vsClass == VsMotionClass::ExcludedWorldT33T38 &&
               !hasDynamicShadowStencil &&
               isShipAttach(tracker, context, startInstance, instanceCount) &&
               checkSkinnedNpc(tracker, context, expectedDepthTex, expectedDsv, true, shadowHint)) {
        isSkinnedNpc = true;
    } else {
        if (instanceCount != 1u) return false;
        if (shadowHint && shadowHint->hasDs) {
            if (!shadowHint->dsNonNull) return false;
            const uint32_t masked = shadowHint->stencilRef & kDynamicViewmodelStencilMask;
            if (onFoot ? (masked != kWeaponStencilBit) : (masked == 0u)) return false;
        }
        if (!checkViewmodel(tracker, context, expectedDepthTex, expectedDsv, onFoot, shadowHint)) {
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

    Microsoft::WRL::ComPtr<ID3D11PixelShader> origPs;
    context->PSGetShader(&origPs, nullptr, nullptr);

    WeaponDrawIdentity id{};
    id.indexCount = indexCount;
    id.boneBase = (startIndex & 0xFFFFu) | ((static_cast<uint32_t>(baseVertex) & 0xFFFFu) << 16);
    id.signature = hashBufferIdentity(
        context, vsHash,
        isSkinnedNpc || vsClass == VsMotionClass::SkinnedNpc || vsClass == VsMotionClass::KnownSkinnedNpc,
        origPs.Get(), instanceCount, startIndex, baseVertex);
    id.objectKey = isSkinnedNpc ? computeObjKey(tracker, startInstance, instanceCount) : 0u;
    const auto ordKey = WeaponCaptureOrdinalTable::makeKey(id, isSkinnedNpc, isKnownSkinnedNpc);
    id.instanceCount = captureOrdinals.peekNextOrdinal(ordKey);

    uint32_t byteOffset = 0;
    if (!recordDraw(tracker, id, soVertexCount, &byteOffset, isSkinnedNpc, isKnownSkinnedNpc)) return false;
    captureOrdinals.record(ordKey);

    // Zero tail SO slots before strip capture so strip-cut restarts never leave stale w != 0 vertices.
    if (isTriangleStrip) {
        zeroClearSoRange(context, zeroSoChunk, soBuffer, byteOffset, soVertexCount * 16u);
    }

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
    if (!origDraw || instanceCount == 0u || instanceCount > kSkinnedNpcMaxInstancesPerDraw ||
        g_weaponMotionFaultBudget.isTripped()) return false;
    struct CaptureInstCtx {
        WeaponMotionTracker* self;
        ID3D11DeviceContext* context;
        ID3D11Texture2D* expectedDepthTex;
        UINT indexCount;
        UINT instanceCount;
        UINT startIndex;
        INT baseVertex;
        UINT startInstance;
        DrawIndexedInstancedFn origDraw;
        bool onFoot;
        ID3D11DepthStencilView* expectedDsv;
        const WeaponCaptureShadowHint* shadowHint;
        bool captured;
    } callCtx{
        this, context, expectedDepthTex, indexCount, instanceCount,
        startIndex, baseVertex, startInstance, origDraw, onFoot,
        expectedDsv, shadowHint, false
    };
    const bool ok = edpe::runWithSehBudget(
        g_weaponMotionFaultBudget,
        [](void* raw) {
            auto* c = static_cast<CaptureInstCtx*>(raw);
            c->captured = captureDrawCommon(
                c->self->device_.Get(), c->context, c->expectedDepthTex, c->expectedDsv,
                c->self->soBuffers_[c->self->curSlot_].Get(), c->self->zeroSoChunk_.Get(),
                c->self->captureOrdinals_, c->indexCount, c->instanceCount, c->startIndex,
                c->baseVertex, c->startInstance, c->onFoot, c->shadowHint,
                [](void* t, ID3D11VertexShader* vs, uint64_t& h, VsMotionClass& cls) {
                    return static_cast<WeaponMotionTracker*>(t)->lookupVsFrameCached(vs, h, cls);
                },
                [](void* t, ID3D11DeviceContext* ctx, ID3D11Texture2D* depthTex, ID3D11DepthStencilView* dsv, bool foot, const WeaponCaptureShadowHint* hint) {
                    return static_cast<WeaponMotionTracker*>(t)->isOpaqueVisibleViewmodelDrawCached(ctx, depthTex, dsv, foot, hint);
                },
                [](void* t, ID3D11DeviceContext* ctx, ID3D11Texture2D* depthTex, ID3D11DepthStencilView* dsv, bool rejectDyn, const WeaponCaptureShadowHint* hint) {
                    return static_cast<WeaponMotionTracker*>(t)->isOpaqueVisibleSkinnedNpcDrawCached(ctx, depthTex, dsv, rejectDyn, hint);
                },
                [](void* t, ID3D11DeviceContext* ctx, uint32_t sInst, uint32_t iCnt) {
                    return static_cast<WeaponMotionTracker*>(t)->isTrackedShipAttachmentDraw(ctx, sInst, iCnt);
                },
                [](void* t, uint32_t inst) {
                    static_cast<WeaponMotionTracker*>(t)->recordTrackedShipInstance(inst);
                },
                [](void* t, ID3D11DeviceContext* ctx, uint32_t sInst, uint32_t iCnt) {
                    static_cast<WeaponMotionTracker*>(t)->observeShipSeedBuffers(ctx, sInst, iCnt);
                },
                [](void* t, uint32_t sInst, uint32_t iCnt) {
                    return static_cast<const WeaponMotionTracker*>(t)->computeObjectKey(sInst, iCnt);
                },
                [](void* t, ID3D11VertexShader* vs, uint64_t h) {
                    return static_cast<WeaponMotionTracker*>(t)->getOrCreateStreamOutGs(vs, h);
                },
                [](void* t, const WeaponDrawIdentity& id, uint32_t vc, uint32_t* off, bool isNpc, bool isKnownNpc) {
                    return static_cast<WeaponMotionTracker*>(t)->recordCapturedDraw(id, vc, off, isNpc, isKnownNpc);
                },
                c->self,
                [&]() { c->origDraw(c->context, c->indexCount, c->instanceCount, c->startIndex, c->baseVertex, c->startInstance); });
        },
        &callCtx,
        &logWeaponMotionFault);
    return ok && callCtx.captured;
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
    if (!origDraw || g_weaponMotionFaultBudget.isTripped()) return false;
    struct CaptureIdxCtx {
        WeaponMotionTracker* self;
        ID3D11DeviceContext* context;
        ID3D11Texture2D* expectedDepthTex;
        UINT indexCount;
        UINT startIndex;
        INT baseVertex;
        DrawIndexedFn origDraw;
        bool onFoot;
        ID3D11DepthStencilView* expectedDsv;
        const WeaponCaptureShadowHint* shadowHint;
        bool captured;
    } callCtx{
        this, context, expectedDepthTex, indexCount, startIndex,
        baseVertex, origDraw, onFoot, expectedDsv, shadowHint, false
    };
    const bool ok = edpe::runWithSehBudget(
        g_weaponMotionFaultBudget,
        [](void* raw) {
            auto* c = static_cast<CaptureIdxCtx*>(raw);
            c->captured = captureDrawCommon(
                c->self->device_.Get(), c->context, c->expectedDepthTex, c->expectedDsv,
                c->self->soBuffers_[c->self->curSlot_].Get(), c->self->zeroSoChunk_.Get(),
                c->self->captureOrdinals_, c->indexCount, 1u, c->startIndex, c->baseVertex,
                0u, c->onFoot, c->shadowHint,
                [](void* t, ID3D11VertexShader* vs, uint64_t& h, VsMotionClass& cls) {
                    return static_cast<WeaponMotionTracker*>(t)->lookupVsFrameCached(vs, h, cls);
                },
                [](void* t, ID3D11DeviceContext* ctx, ID3D11Texture2D* depthTex, ID3D11DepthStencilView* dsv, bool foot, const WeaponCaptureShadowHint* hint) {
                    return static_cast<WeaponMotionTracker*>(t)->isOpaqueVisibleViewmodelDrawCached(ctx, depthTex, dsv, foot, hint);
                },
                [](void* t, ID3D11DeviceContext* ctx, ID3D11Texture2D* depthTex, ID3D11DepthStencilView* dsv, bool rejectDyn, const WeaponCaptureShadowHint* hint) {
                    return static_cast<WeaponMotionTracker*>(t)->isOpaqueVisibleSkinnedNpcDrawCached(ctx, depthTex, dsv, rejectDyn, hint);
                },
                [](void* t, ID3D11DeviceContext* ctx, uint32_t sInst, uint32_t iCnt) {
                    return static_cast<WeaponMotionTracker*>(t)->isTrackedShipAttachmentDraw(ctx, sInst, iCnt);
                },
                [](void* t, uint32_t inst) {
                    static_cast<WeaponMotionTracker*>(t)->recordTrackedShipInstance(inst);
                },
                [](void* t, ID3D11DeviceContext* ctx, uint32_t sInst, uint32_t iCnt) {
                    static_cast<WeaponMotionTracker*>(t)->observeShipSeedBuffers(ctx, sInst, iCnt);
                },
                [](void* t, uint32_t sInst, uint32_t iCnt) {
                    return static_cast<const WeaponMotionTracker*>(t)->computeObjectKey(sInst, iCnt);
                },
                [](void* t, ID3D11VertexShader* vs, uint64_t h) {
                    return static_cast<WeaponMotionTracker*>(t)->getOrCreateStreamOutGs(vs, h);
                },
                [](void* t, const WeaponDrawIdentity& id, uint32_t vc, uint32_t* off, bool isNpc, bool isKnownNpc) {
                    return static_cast<WeaponMotionTracker*>(t)->recordCapturedDraw(id, vc, off, isNpc, isKnownNpc);
                },
                c->self,
                [&]() { c->origDraw(c->context, c->indexCount, c->startIndex, c->baseVertex); });
        },
        &callCtx,
        &logWeaponMotionFault);
    return ok && callCtx.captured;
}

bool WeaponMotionTracker::resolve(ID3D11DeviceContext* context,
                                  float jitterNowX, float jitterNowY,
                                  float jitterPrevX, float jitterPrevY,
                                  bool viewmodelJittered,
                                  ID3D11ShaderResourceView* sceneDepthSrv,
                                  const WeaponResolveJitter* npcJitterOverride) {
    hasResolvedMotion_ = false;
    matchedDraws_ = 0;
    matchedNpcDraws_ = 0;
    if (!device_ || !context || pendingWidth_ == 0 || pendingHeight_ == 0) return false;

    const auto& curDraws = draws_[curSlot_];
    const auto& prevDraws = draws_[curSlot_ ^ 1u];
    if (curDraws.empty() || prevDraws.empty()) return false;

    auto& weaponPairs = resolveWeaponPairs_;
    auto& npcPairs = resolveNpcPairs_;
    resolveMatcher_.match(curDraws, prevDraws, weaponPairs, npcPairs);
    if (weaponPairs.empty() && npcPairs.empty()) return false;

    const WeaponResolveJitter vmJit{jitterNowX, jitterNowY, jitterPrevX, jitterPrevY, viewmodelJittered};
    const WeaponResolveJitter npcJit = npcJitterOverride ? *npcJitterOverride : vmJit;

    resolveMetaBatch_.clear();
    resolveDrawVerts_.clear();
    resolveMetaBatch_.reserve(weaponPairs.size() + npcPairs.size());
    resolveDrawVerts_.reserve(weaponPairs.size() + npcPairs.size());

    uint32_t drawableNpcCount = 0u;
    for (const auto& mp : weaponPairs) {
        const uint32_t drawVerts = (mp.vertexCount / 3u) * 3u;
        if (drawVerts < 3u) continue;
        resolveMetaBatch_.push_back(WeaponDrawMetaData{
            mp.curOffset / 16u,
            mp.prevOffset / 16u,
            weaponNear_,
            1.0f,
            vmJit.nowX - vmJit.prevX,
            vmJit.nowY - vmJit.prevY,
            vmJit.apply ? 1.0f : 0.0f,
            0.0f
        });
        resolveDrawVerts_.push_back(drawVerts);
    }
    for (const auto& mp : npcPairs) {
        const uint32_t drawVerts = (mp.vertexCount / 3u) * 3u;
        if (drawVerts < 3u) continue;
        const float coverageTag = mp.isKnownSkinnedNpc ? 3.0f : 2.0f;
        resolveMetaBatch_.push_back(WeaponDrawMetaData{
            mp.curOffset / 16u,
            mp.prevOffset / 16u,
            worldNear_,
            coverageTag,
            npcJit.nowX - npcJit.prevX,
            npcJit.nowY - npcJit.prevY,
            npcJit.apply ? 1.0f : 0.0f,
            0.0f
        });
        resolveDrawVerts_.push_back(drawVerts);
        ++drawableNpcCount;
    }
    if (resolveMetaBatch_.empty()) return false;
    const uint32_t drawCount = static_cast<uint32_t>(resolveMetaBatch_.size());
    if (!ensureTargets(pendingWidth_, pendingHeight_) || !motionRtv_ || !depthDsv_ ||
        !rasterInputLayout_ || !ensureDrawMetaCapacity(drawCount)) {
        return false;
    }

    WeaponFrameConstantsData frameCb{};
    frameCb.frameParams[0] = static_cast<float>(width_);
    frameCb.frameParams[1] = static_cast<float>(height_);
    frameCb.frameParams[2] = worldNear_;
    frameCb.frameParams[3] = (sceneDepthSrv != nullptr) ? 1.0f : 0.0f;
    D3D11_MAPPED_SUBRESOURCE mappedCb{};
    if (FAILED(context->Map(constants_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mappedCb)) || !mappedCb.pData) {
        return false;
    }
    std::memcpy(mappedCb.pData, &frameCb, sizeof(frameCb));
    context->Unmap(constants_.Get(), 0);

    D3D11_MAPPED_SUBRESOURCE mappedMeta{};
    if (FAILED(context->Map(drawMetaBuf_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mappedMeta)) || !mappedMeta.pData) {
        return false;
    }
    std::memcpy(mappedMeta.pData, resolveMetaBatch_.data(),
                resolveMetaBatch_.size() * sizeof(WeaponDrawMetaData));
    context->Unmap(drawMetaBuf_.Get(), 0);

    const float clearColor[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    context->ClearRenderTargetView(motionRtv_.Get(), clearColor);
    context->ClearDepthStencilView(depthDsv_.Get(), D3D11_CLEAR_DEPTH, 0.0f, 0);

    ID3D11RenderTargetView* rtv = motionRtv_.Get();
    const D3D11_VIEWPORT vp{0.0f, 0.0f, static_cast<float>(width_), static_cast<float>(height_), 0.0f, 1.0f};
    const float blendFactor[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    ID3D11Buffer* cbPtr = constants_.Get();
    ID3D11Buffer* idxVbPtr = drawIndexVb_.Get();
    const UINT idxStride = sizeof(uint32_t);
    const UINT idxOffset = 0u;
    ID3D11ShaderResourceView* metaSrv = drawMetaSrv_.Get();

    context->OMSetRenderTargets(1, &rtv, depthDsv_.Get());
    context->OMSetDepthStencilState(depthStencilState_.Get(), 0);
    context->OMSetBlendState(blendState_.Get(), blendFactor, 0xFFFFFFFFu);
    context->RSSetState(rasterizerState_.Get());
    context->RSSetViewports(1, &vp);
    context->IASetInputLayout(rasterInputLayout_.Get());
    context->IASetVertexBuffers(0, 1, &idxVbPtr, &idxStride, &idxOffset);
    context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ID3D11ShaderResourceView* vsSrvs[2] = {soSrvs_[curSlot_].Get(), soSrvs_[curSlot_ ^ 1u].Get()};
    ID3D11ShaderResourceView* psSrvs[2] = {sceneDepthSrv, metaSrv};
    context->VSSetShader(rasterVs_.Get(), nullptr, 0);
    context->VSSetShaderResources(0, 2, vsSrvs);
    context->VSSetShaderResources(3, 1, &metaSrv);
    context->VSSetConstantBuffers(0, 1, &cbPtr);
    context->PSSetShader(rasterPs_.Get(), nullptr, 0);
    context->PSSetConstantBuffers(0, 1, &cbPtr);
    context->PSSetShaderResources(2, 2, psSrvs);

    for (uint32_t drawIdx = 0u; drawIdx < drawCount; ++drawIdx) {
        context->DrawInstanced(resolveDrawVerts_[drawIdx], 1u, 0u, drawIdx);
    }
    matchedDraws_ = drawCount;
    matchedNpcDraws_ = drawableNpcCount;

    ID3D11ShaderResourceView* nullSrvs[2] = {nullptr, nullptr};
    ID3D11ShaderResourceView* nullSrv = nullptr;
    ID3D11Buffer* nullCb = nullptr;
    ID3D11Buffer* nullVb = nullptr;
    const UINT zeroVal = 0u;
    context->VSSetShaderResources(0, 2, nullSrvs);
    context->VSSetShaderResources(3, 1, &nullSrv);
    context->VSSetConstantBuffers(0, 1, &nullCb);
    context->PSSetShaderResources(2, 2, nullSrvs);
    context->PSSetConstantBuffers(0, 1, &nullCb);
    context->IASetVertexBuffers(0, 1, &nullVb, &zeroVal, &zeroVal);
    context->IASetInputLayout(nullptr);
    context->VSSetShader(nullptr, nullptr, 0);
    context->PSSetShader(nullptr, nullptr, 0);
    context->OMSetDepthStencilState(nullptr, 0);
    context->OMSetRenderTargets(0, nullptr, nullptr);
    hasResolvedMotion_ = (matchedDraws_ > 0);
    return hasResolvedMotion_;
}

} // namespace edpe
