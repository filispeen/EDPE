#include "skinned_motion_tracker.h"

#ifdef _WIN32

#include "config.h"
#include "log.h"
#include "shader_probe.h"

#include <algorithm>
#include <vector>

namespace edpe {

FaultBudget g_skinCloneFaultBudget("dxbc_skin_clone", 4u);

namespace {

void logSkinCloneFault(const char* site, const FaultLocation& loc, bool nowTripped) {
    wchar_t msg[256]{};
    formatFaultBudgetMessage(
        msg, 256u, site, loc,
        g_skinCloneFaultBudget.faultCount(),
        g_skinCloneFaultBudget.maxFaults(),
        nowTripped);
    EdpeLog(msg);
}

uint64_t hashBoundIaBuffers(ID3D11DeviceContext* context) noexcept {
    ID3D11Buffer* vbs[2]{};
    UINT strides[2]{};
    UINT offsets[2]{};
    context->IAGetVertexBuffers(0u, 2u, vbs, strides, offsets);

    uint64_t h = 1469598103934665603ull;
    for (UINT i = 0u; i < 2u; ++i) {
        if (vbs[i]) {
            h ^= reinterpret_cast<uintptr_t>(vbs[i]) *
                 (i == 0u ? 14029467366897019727ull : 9650029242287828579ull);
            h ^= (static_cast<uint64_t>(offsets[i]) << (7u + i * 11u)) ^
                 (static_cast<uint64_t>(strides[i]) << (29u + i * 7u));
            vbs[i]->Release();
        }
    }

    ID3D11Buffer* ib = nullptr;
    DXGI_FORMAT ibFmt = DXGI_FORMAT_UNKNOWN;
    UINT ibOff = 0u;
    context->IAGetIndexBuffer(&ib, &ibFmt, &ibOff);
    if (ib) {
        h ^= reinterpret_cast<uintptr_t>(ib) * 0x9E3779B97F4A7C15ull;
        h ^= (static_cast<uint64_t>(ibOff) << 5u) ^ static_cast<uint64_t>(ibFmt);
        ib->Release();
    }
    return h;
}

} // namespace

void SkinnedMotionTracker::beginFrame(uint64_t frameIndex) {
    std::lock_guard<std::mutex> lock(mutex_);
    ringCache_.beginFrame(frameIndex);
}

void SkinnedMotionTracker::notifyVertexShaderCreated() {
    std::lock_guard<std::mutex> lock(mutex_);
    ++vsGeneration_;
    // Clear cached entries on new shader creation waves so freed/reused COM addresses never alias.
    if (vsCache_.size() > 256u) {
        vsCache_.clear();
    }
}

void SkinnedMotionTracker::reset() {
    std::lock_guard<std::mutex> lock(mutex_);
    ringCache_.reset();
    for (auto& s : gpuSlots_) {
        for (int b = 0; b < 2; ++b) {
            s.srv[b].Reset();
            s.buf[b].Reset();
            s.byteWidth[b] = 0u;
            s.strideBytes[b] = 0u;
        }
    }
}

void SkinnedMotionTracker::shutdown() {
    std::lock_guard<std::mutex> lock(mutex_);
    ringCache_.reset();
    vsCache_.clear();
    for (auto& s : gpuSlots_) {
        for (int b = 0; b < 2; ++b) {
            s.srv[b].Reset();
            s.buf[b].Reset();
            s.byteWidth[b] = 0u;
            s.strideBytes[b] = 0u;
        }
    }
}

const SkinnedMotionTracker::ClonedShaderEntry* SkinnedMotionTracker::lookupOrCloneVs(
    ID3D11Device* device, ID3D11VertexShader* vs) {
    if (!device || !vs) return nullptr;
    const auto it = vsCache_.find(vs);
    if (it != vsCache_.end()) {
        return &it->second;
    }

    ClonedShaderEntry entry{};
    entry.state = ShaderCacheState::Unsupported;

    UINT hashSize = sizeof(entry.vsHash);
    if (FAILED(vs->GetPrivateData(kEdpeShaderHashGuid, &hashSize, &entry.vsHash)) ||
        hashSize != sizeof(entry.vsHash)) {
        entry.vsHash = reinterpret_cast<uintptr_t>(vs);
    }

    UINT bcSize = 0u;
    if (SUCCEEDED(vs->GetPrivateData(kEdpeVertexBytecodeGuid, &bcSize, nullptr)) &&
        bcSize >= 32u && bcSize <= 256u * 1024u) {
        std::vector<uint8_t> bytecode(bcSize);
        if (SUCCEEDED(vs->GetPrivateData(kEdpeVertexBytecodeGuid, &bcSize, bytecode.data()))) {
            uint32_t stride = 0u;
            if (hasSkinningPaletteSignature(bytecode, kCurPaletteSlot, &stride)) {
                SkinCloneConfig cfg{};
                cfg.curPaletteSlot = kCurPaletteSlot;
                cfg.prevPaletteSlot = kPrevPaletteSlot;
                SkinCloneResult cloned{};
                if (cloneSkinningVertexShader(bytecode, cfg, cloned) == CloneStatus::Ok) {
                    Microsoft::WRL::ComPtr<ID3D11VertexShader> clonedVs;
                    if (SUCCEEDED(device->CreateVertexShader(
                            cloned.clonedDxbc.data(), cloned.clonedDxbc.size(), nullptr, &clonedVs)) &&
                        clonedVs) {
                        entry.state = ShaderCacheState::Supported;
                        entry.clonedVs = std::move(clonedVs);
                        entry.paletteStrideBytes = cloned.paletteStrideBytes;
                        entry.outputRegister = cloned.outputRegister;
                    }
                }
            }
        }
    }

    auto [insertedIt, _] = vsCache_.emplace(vs, std::move(entry));
    return &insertedIt->second;
}

bool SkinnedMotionTracker::ensureGpuSlotBuffer(ID3D11Device* device,
                                               uint32_t slotIndex,
                                               uint32_t bufIdx,
                                               uint32_t byteWidth,
                                               uint32_t strideBytes) {
    if (!device || slotIndex >= gpuSlots_.size() || bufIdx >= 2u ||
        byteWidth == 0u || strideBytes == 0u || (byteWidth % strideBytes) != 0u) {
        return false;
    }
    auto& slot = gpuSlots_[slotIndex];
    if (slot.buf[bufIdx] && slot.srv[bufIdx] &&
        slot.byteWidth[bufIdx] == byteWidth &&
        slot.strideBytes[bufIdx] == strideBytes) {
        return true;
    }

    slot.srv[bufIdx].Reset();
    slot.buf[bufIdx].Reset();
    slot.byteWidth[bufIdx] = 0u;
    slot.strideBytes[bufIdx] = 0u;

    D3D11_BUFFER_DESC bd{};
    bd.ByteWidth = byteWidth;
    bd.Usage = D3D11_USAGE_DEFAULT;
    bd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
    bd.StructureByteStride = strideBytes;

    Microsoft::WRL::ComPtr<ID3D11Buffer> buf;
    if (FAILED(device->CreateBuffer(&bd, nullptr, &buf)) || !buf) {
        return false;
    }

    D3D11_SHADER_RESOURCE_VIEW_DESC srvd{};
    srvd.Format = DXGI_FORMAT_UNKNOWN;
    srvd.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
    srvd.Buffer.FirstElement = 0u;
    srvd.Buffer.NumElements = byteWidth / strideBytes;

    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> srv;
    if (FAILED(device->CreateShaderResourceView(buf.Get(), &srvd, &srv)) || !srv) {
        return false;
    }

    slot.buf[bufIdx] = std::move(buf);
    slot.srv[bufIdx] = std::move(srv);
    slot.byteWidth[bufIdx] = byteWidth;
    slot.strideBytes[bufIdx] = strideBytes;
    return true;
}

bool SkinnedMotionTracker::tryBeginSkinnedDrawImpl(ID3D11DeviceContext* context,
                                                   uint32_t indexCount,
                                                   uint32_t instanceCount,
                                                   uint32_t startIndex,
                                                   int32_t baseVertex,
                                                   ActiveOverride& outOverride) {
    Microsoft::WRL::ComPtr<ID3D11VertexShader> boundVs;
    context->VSGetShader(&boundVs, nullptr, nullptr);
    if (!boundVs) return false;

    Microsoft::WRL::ComPtr<ID3D11Device> device;
    context->GetDevice(&device);
    if (!device) return false;

    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> curPaletteSrv;
    context->VSGetShaderResources(kCurPaletteSlot, 1u, &curPaletteSrv);
    if (!curPaletteSrv) return false;

    Microsoft::WRL::ComPtr<ID3D11Resource> paletteRes;
    curPaletteSrv->GetResource(&paletteRes);
    if (!paletteRes) return false;

    Microsoft::WRL::ComPtr<ID3D11Buffer> paletteBuf;
    if (FAILED(paletteRes.As(&paletteBuf)) || !paletteBuf) return false;

    D3D11_BUFFER_DESC pDesc{};
    paletteBuf->GetDesc(&pDesc);
    if ((pDesc.MiscFlags & D3D11_RESOURCE_MISC_BUFFER_STRUCTURED) == 0u ||
        (pDesc.StructureByteStride != 48u && pDesc.StructureByteStride != 64u) ||
        pDesc.ByteWidth == 0u) {
        return false;
    }

    std::lock_guard<std::mutex> lock(mutex_);
    const ClonedShaderEntry* entry = lookupOrCloneVs(device.Get(), boundVs.Get());
    if (!entry || entry->state != ShaderCacheState::Supported || !entry->clonedVs) {
        return false;
    }
    if (entry->paletteStrideBytes != pDesc.StructureByteStride) {
        return false;
    }

    SkinnedDrawKey key{};
    key.vsHash = entry->vsHash;
    key.vbIbHash = hashBoundIaBuffers(context);
    key.indexCount = indexCount;
    key.startIndex = startIndex;
    key.baseVertex = baseVertex;
    key.instanceCount = instanceCount;
    key.paletteByteWidth = pDesc.ByteWidth;
    key.paletteStrideBytes = pDesc.StructureByteStride;

    const auto match = ringCache_.recordAndMatch(key);
    if (match.slotIndex >= gpuSlots_.size()) {
        return false;
    }

    // Snapshot current-frame bone palette for next frame (N+1).
    if (!ensureGpuSlotBuffer(device.Get(), match.slotIndex, match.curBufIdx,
                             pDesc.ByteWidth, pDesc.StructureByteStride)) {
        return false;
    }
    context->CopyResource(gpuSlots_[match.slotIndex].buf[match.curBufIdx].Get(), paletteBuf.Get());

    // First frame or mismatch -> fail-open (original VS + residual_flow_pass handles frame 0).
    if (!match.hit) {
        return false;
    }

    auto& prevSrv = gpuSlots_[match.slotIndex].srv[match.prevBufIdx];
    if (!prevSrv || gpuSlots_[match.slotIndex].byteWidth[match.prevBufIdx] != pDesc.ByteWidth) {
        return false;
    }

    outOverride.context = context;
    outOverride.originalVs = boundVs;
    context->VSGetShaderResources(kPrevPaletteSlot, 1u, &outOverride.originalPrevSrv);

    ID3D11ShaderResourceView* bindPrev = prevSrv.Get();
    context->VSSetShaderResources(kPrevPaletteSlot, 1u, &bindPrev);
    context->VSSetShader(entry->clonedVs.Get(), nullptr, 0u);
    outOverride.active = true;
    return true;
}

bool SkinnedMotionTracker::tryBeginSkinnedDraw(ID3D11DeviceContext* context,
                                               uint32_t indexCount,
                                               uint32_t instanceCount,
                                               uint32_t startIndex,
                                               int32_t baseVertex,
                                               ActiveOverride& outOverride) {
    if (!context || !Config::instance().skinnedMotionCloneEnabled || g_skinCloneFaultBudget.isTripped()) {
        return false;
    }

    struct CallCtx {
        SkinnedMotionTracker* self;
        ID3D11DeviceContext* context;
        uint32_t indexCount;
        uint32_t instanceCount;
        uint32_t startIndex;
        int32_t baseVertex;
        ActiveOverride* outOverride;
        bool activated;
    } ctx{this, context, indexCount, instanceCount, startIndex, baseVertex, &outOverride, false};

    const bool ok = runWithSehBudget(
        g_skinCloneFaultBudget,
        [](void* raw) {
            auto* c = static_cast<CallCtx*>(raw);
            c->activated = c->self->tryBeginSkinnedDrawImpl(
                c->context, c->indexCount, c->instanceCount, c->startIndex, c->baseVertex, *c->outOverride);
        },
        &ctx,
        logSkinCloneFault);

    if (!ok) {
        outOverride.restore();
        return false;
    }
    return ctx.activated;
}

} // namespace edpe

#endif // _WIN32
