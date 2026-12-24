#include "skinned_motion_tracker.h"

#include <cstdio>
#include <iterator>

namespace edpe {

std::string formatSkinnedMotionSummary(const SkinnedMotionStats& stats) {
    char buf[256]{};
    std::snprintf(
        buf, sizeof(buf),
        "EDPE: SkinnedMotion draws=%llu active=%llu hits=%llu misses=%llu vs_ok=%u vs_rej=%u",
        static_cast<unsigned long long>(stats.drawsChecked),
        static_cast<unsigned long long>(stats.drawsClonedActive),
        static_cast<unsigned long long>(stats.ringHits),
        static_cast<unsigned long long>(stats.ringMisses),
        stats.vsSupported,
        stats.vsUnsupported);

    std::string out(buf);
    auto appendU32 = [&](const char* label, uint32_t value) {
        if (value == 0u) return;
        char part[96]{};
        std::snprintf(part, sizeof(part), " %s=%u", label, value);
        out += part;
    };
    auto appendU64 = [&](const char* label, uint64_t value) {
        if (value == 0u) return;
        char part[96]{};
        std::snprintf(part, sizeof(part), " %s=%llu", label, static_cast<unsigned long long>(value));
        out += part;
    };

    appendU32("noBytecode", stats.rejectNoBytecode);
    appendU32("noSig", stats.rejectNoSignature);
    appendU32("cloneFail", stats.rejectCloneFailed);
    for (size_t i = 1u; i < std::size(stats.rejectByCloneStatus); ++i) {
        if (stats.rejectByCloneStatus[i] > 0u) {
            appendU32(cloneStatusName(static_cast<CloneStatus>(i)), stats.rejectByCloneStatus[i]);
        }
    }
    appendU32("CreateVsFailed", stats.rejectCreateVsFailed);
    appendU64("strideMismatch", stats.rejectStrideMismatch);
    appendU64("prevSrvMissing", stats.rejectPrevSrvMissing);
    appendU64("evict", stats.ringEvictions);
    appendU64("allocs", stats.gpuBufferAllocs);
    appendU64("sharedCopies", stats.sharedPoolCopies);
    appendU32("maxBuf", stats.maxPaletteBytes);

    if (stats.faultCount > 0u || stats.faultTripped) {
        char part[64]{};
        std::snprintf(part, sizeof(part), " faults=%u%s",
                      stats.faultCount, stats.faultTripped ? " [TRIPPED]" : "");
        out += part;
    }

    return out;
}

} // namespace edpe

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

void logAsciiLine(const std::string& text) {
    if (text.empty()) return;
    std::wstring wmsg;
    wmsg.reserve(text.size());
    for (unsigned char ch : text) {
        wmsg.push_back(static_cast<wchar_t>(ch));
    }
    EdpeLog(wmsg.c_str());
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
    const bool enabled = Config::instance().skinnedMotionCloneEnabled;
    std::string enabledLog;
    std::string summaryLog;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        ringCache_.beginFrame(frameIndex);
        sharedPoolCache_.beginFrame(frameIndex);

        if (enabled && !wasEnabled_) {
            wasEnabled_ = true;
            hasSummaryFrame_ = true;
            lastSummaryFrame_ = frameIndex;
            char buf[128]{};
            std::snprintf(buf, sizeof(buf),
                          "EDPE: SkinnedMotion enabled (curSlot=t%u prevSlot=t%u)",
                          kCurPaletteSlot, kPrevPaletteSlot);
            enabledLog = buf;
        } else if (!enabled) {
            wasEnabled_ = false;
        }

        if (enabled) {
            if (!hasSummaryFrame_ || frameIndex < lastSummaryFrame_) {
                hasSummaryFrame_ = true;
                lastSummaryFrame_ = frameIndex;
            }
            if (stats_.drawsChecked > lastLoggedDrawsChecked_ &&
                (frameIndex - lastSummaryFrame_) >= kSummaryIntervalFrames) {
                SkinnedMotionStats snap = stats_;
                snap.faultCount = g_skinCloneFaultBudget.faultCount();
                snap.faultTripped = g_skinCloneFaultBudget.isTripped();
                lastLoggedDrawsChecked_ = stats_.drawsChecked;
                lastSummaryFrame_ = frameIndex;
                summaryLog = formatSkinnedMotionSummary(snap);
            }
        }
    }

    if (!enabledLog.empty()) {
        logAsciiLine(enabledLog);
    }
    if (!summaryLog.empty()) {
        logAsciiLine(summaryLog);
    }
}

namespace {
thread_local bool t_inInternalCreateVs = false;

struct InternalCreateVsGuard {
    bool prev;
    InternalCreateVsGuard() noexcept : prev(t_inInternalCreateVs) { t_inInternalCreateVs = true; }
    ~InternalCreateVsGuard() noexcept { t_inInternalCreateVs = prev; }
};
} // namespace

void SkinnedMotionTracker::notifyVertexShaderCreated() {
    // Ignore re-entrant callbacks triggered by our own CreateVertexShader() inside lookupOrCloneVs()
    // while mutex_ is already held on this thread.
    if (t_inInternalCreateVs) {
        return;
    }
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
    sharedPoolCache_.reset();
    auto resetGpuSlots = [](std::vector<GpuPaletteSlot>& slots) {
        for (auto& s : slots) {
            for (int b = 0; b < 2; ++b) {
                s.srv[b].Reset();
                s.buf[b].Reset();
                s.capacityBytes[b] = 0u;
                s.byteWidth[b] = 0u;
                s.strideBytes[b] = 0u;
            }
        }
    };
    resetGpuSlots(gpuSlots_);
    totalGpuPoolBytes_ = 0u;
    resetGpuSlots(sharedGpuSlots_);
    totalSharedGpuPoolBytes_ = 0u;
    // Reset transient periodic logger cadence without dropping vsCache_.
    hasSummaryFrame_ = false;
    lastSummaryFrame_ = 0u;
    lastLoggedDrawsChecked_ = stats_.drawsChecked;
}

void SkinnedMotionTracker::shutdown() {
    std::lock_guard<std::mutex> lock(mutex_);
    ringCache_.reset();
    sharedPoolCache_.reset();
    vsCache_.clear();
    auto resetGpuSlots = [](std::vector<GpuPaletteSlot>& slots) {
        for (auto& s : slots) {
            for (int b = 0; b < 2; ++b) {
                s.srv[b].Reset();
                s.buf[b].Reset();
                s.capacityBytes[b] = 0u;
                s.byteWidth[b] = 0u;
                s.strideBytes[b] = 0u;
            }
        }
    };
    resetGpuSlots(gpuSlots_);
    totalGpuPoolBytes_ = 0u;
    resetGpuSlots(sharedGpuSlots_);
    totalSharedGpuPoolBytes_ = 0u;
    stats_ = SkinnedMotionStats{};
    wasEnabled_ = false;
    loggedFirstClone_ = false;
    hasSummaryFrame_ = false;
    lastSummaryFrame_ = 0u;
    lastLoggedDrawsChecked_ = 0u;
    loggedRejectHashes_.clear();
}

SkinnedMotionStats SkinnedMotionTracker::getStats() const {
    SkinnedMotionStats snap{};
    {
        std::lock_guard<std::mutex> lock(mutex_);
        snap = stats_;
    }
    snap.faultCount = g_skinCloneFaultBudget.faultCount();
    snap.faultTripped = g_skinCloneFaultBudget.isTripped();
    return snap;
}

const SkinnedMotionTracker::ClonedShaderEntry* SkinnedMotionTracker::lookupOrCloneVs(
    ID3D11Device* device, ID3D11VertexShader* vs, std::string* outLogLine) {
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

    auto maybeLogReject = [&](const char* statusName, const char* diag) {
        if (!outLogLine || loggedRejectHashes_.size() >= kMaxLoggedRejectVs) return;
        if (std::find(loggedRejectHashes_.begin(), loggedRejectHashes_.end(), entry.vsHash) !=
            loggedRejectHashes_.end()) {
            return;
        }
        loggedRejectHashes_.push_back(entry.vsHash);
        char buf[384]{};
        std::snprintf(buf, sizeof(buf),
                      "EDPE: SkinnedMotion VS rejected (vsHash=0x%016llx, status=%s, diag=%s)",
                      static_cast<unsigned long long>(entry.vsHash),
                      statusName ? statusName : "Unknown",
                      (diag && diag[0]) ? diag : "none");
        *outLogLine = buf;
    };

    UINT bcSize = 0u;
    if (FAILED(vs->GetPrivateData(kEdpeVertexBytecodeGuid, &bcSize, nullptr)) ||
        bcSize < 32u || bcSize > 256u * 1024u) {
        ++stats_.vsUnsupported;
        ++stats_.rejectNoBytecode;
    } else {
        std::vector<uint8_t> bytecode(bcSize);
        if (FAILED(vs->GetPrivateData(kEdpeVertexBytecodeGuid, &bcSize, bytecode.data()))) {
            ++stats_.vsUnsupported;
            ++stats_.rejectNoBytecode;
        } else {
            uint32_t stride = 0u;
            if (!hasSkinningPaletteSignature(bytecode, kCurPaletteSlot, &stride)) {
                ++stats_.vsUnsupported;
                ++stats_.rejectNoSignature;
            } else {
                SkinCloneConfig cfg{};
                cfg.curPaletteSlot = kCurPaletteSlot;
                cfg.prevPaletteSlot = kPrevPaletteSlot;
                SkinCloneResult cloned{};
                const CloneStatus status = cloneSkinningVertexShader(bytecode, cfg, cloned);
                if (status != CloneStatus::Ok) {
                    ++stats_.vsUnsupported;
                    ++stats_.rejectCloneFailed;
                    const size_t idx = static_cast<size_t>(status);
                    if (idx < std::size(stats_.rejectByCloneStatus)) {
                        ++stats_.rejectByCloneStatus[idx];
                    }
                    maybeLogReject(cloneStatusName(status), cloned.diagnostic.c_str());
                } else {
                    Microsoft::WRL::ComPtr<ID3D11VertexShader> clonedVs;
                    HRESULT hr = E_FAIL;
                    {
                        InternalCreateVsGuard createVsGuard;
                        hr = device->CreateVertexShader(
                            cloned.clonedDxbc.data(), cloned.clonedDxbc.size(), nullptr, &clonedVs);
                    }
                    if (FAILED(hr) || !clonedVs) {
                        ++stats_.vsUnsupported;
                        ++stats_.rejectCreateVsFailed;
                        char hrDiag[32]{};
                        std::snprintf(hrDiag, sizeof(hrDiag), "hr=0x%08lx",
                                      static_cast<unsigned long>(hr));
                        maybeLogReject("CreateVsFailed", hrDiag);
                    } else {
                        entry.state = ShaderCacheState::Supported;
                        entry.clonedVs = std::move(clonedVs);
                        entry.paletteStrideBytes = cloned.paletteStrideBytes;
                        entry.outputRegister = cloned.outputRegister;
                        ++stats_.vsSupported;
                        if (!loggedFirstClone_ && outLogLine) {
                            loggedFirstClone_ = true;
                            char buf[256]{};
                            std::snprintf(
                                buf, sizeof(buf),
                                "EDPE: SkinnedMotion first VS cloned (vsHash=0x%016llx, stride=%u, outReg=o%u, instr=%u)",
                                static_cast<unsigned long long>(entry.vsHash),
                                entry.paletteStrideBytes,
                                entry.outputRegister,
                                cloned.clonedInstructionCount);
                            *outLogLine = buf;
                        }
                    }
                }
            }
        }
    }

    auto [insertedIt, _] = vsCache_.emplace(vs, std::move(entry));
    return &insertedIt->second;
}

bool SkinnedMotionTracker::ensureGpuSlotBuffer(ID3D11Device* device,
                                               std::vector<GpuPaletteSlot>& slots,
                                               size_t& poolBytes,
                                               size_t maxPoolBytes,
                                               uint32_t slotIndex,
                                               uint32_t bufIdx,
                                               uint32_t byteWidth,
                                               uint32_t strideBytes) {
    if (!device || slotIndex >= slots.size() || bufIdx >= 2u ||
        byteWidth == 0u || strideBytes == 0u || (byteWidth % strideBytes) != 0u) {
        return false;
    }
    auto& slot = slots[slotIndex];
    // Grow-only reuse: avoid destroying/recreating GPU buffers when a smaller palette reuses a slot.
    if (slot.buf[bufIdx] && slot.srv[bufIdx] &&
        slot.capacityBytes[bufIdx] >= byteWidth &&
        slot.strideBytes[bufIdx] == strideBytes) {
        slot.byteWidth[bufIdx] = byteWidth;
        return true;
    }

    const size_t oldCap = slot.capacityBytes[bufIdx];
    const size_t nextPoolBytes =
        (poolBytes >= oldCap ? (poolBytes - oldCap) : 0u) + byteWidth;
    if (nextPoolBytes > maxPoolBytes) {
        return false;
    }

    slot.srv[bufIdx].Reset();
    slot.buf[bufIdx].Reset();
    if (poolBytes >= oldCap) {
        poolBytes -= oldCap;
    } else {
        poolBytes = 0u;
    }
    slot.capacityBytes[bufIdx] = 0u;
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
    slot.capacityBytes[bufIdx] = byteWidth;
    slot.byteWidth[bufIdx] = byteWidth;
    slot.strideBytes[bufIdx] = strideBytes;
    poolBytes += byteWidth;
    ++stats_.gpuBufferAllocs;
    return true;
}

bool SkinnedMotionTracker::tryBeginSkinnedDrawImpl(ID3D11DeviceContext* context,
                                                   uint32_t indexCount,
                                                   uint32_t instanceCount,
                                                   uint32_t startIndex,
                                                   int32_t baseVertex,
                                                   ActiveOverride& outOverride) {
    // Fast early-out: check t38 first so non-skinned G-buffer draws skip VSGetShader/GetDevice.
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> curPaletteSrv;
    context->VSGetShaderResources(kCurPaletteSlot, 1u, &curPaletteSrv);
    if (!curPaletteSrv) return false;

    Microsoft::WRL::ComPtr<ID3D11VertexShader> boundVs;
    context->VSGetShader(&boundVs, nullptr, nullptr);
    if (!boundVs) return false;

    Microsoft::WRL::ComPtr<ID3D11Device> device;
    context->GetDevice(&device);
    if (!device) return false;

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

    std::string pendingLog;
    struct PendingLogFlusher {
        std::string* msg;
        ~PendingLogFlusher() {
            if (msg && !msg->empty()) {
                logAsciiLine(*msg);
            }
        }
    } logFlusher{&pendingLog};

    std::lock_guard<std::mutex> lock(mutex_);
    ++stats_.drawsChecked;

    const ClonedShaderEntry* entry = lookupOrCloneVs(device.Get(), boundVs.Get(), &pendingLog);
    if (!entry || entry->state != ShaderCacheState::Supported || !entry->clonedVs) {
        return false;
    }
    if (entry->paletteStrideBytes != pDesc.StructureByteStride) {
        ++stats_.rejectStrideMismatch;
        return false;
    }

    if (pDesc.ByteWidth > stats_.maxPaletteBytes) {
        stats_.maxPaletteBytes = pDesc.ByteWidth;
    }

    ID3D11ShaderResourceView* bindPrev = nullptr;
    if (pDesc.ByteWidth >= SharedPalettePoolCache::kMinSharedByteWidth) {
        // Large shared bone-palette pool (e.g. Cobra's 8 MiB t38 StructuredBuffer):
        // snapshot once per frame per pool and reuse the frame N-1 snapshot across all draws.
        SharedPoolKey spKey{};
        spKey.bufferId = reinterpret_cast<uintptr_t>(paletteBuf.Get());
        spKey.byteWidth = pDesc.ByteWidth;
        spKey.strideBytes = pDesc.StructureByteStride;

        const auto match = sharedPoolCache_.recordAndMatch(spKey);
        if (match.hit) {
            ++stats_.ringHits;
        } else {
            ++stats_.ringMisses;
        }
        if (match.evicted) {
            ++stats_.ringEvictions;
        }
        if (!match.valid || match.slotIndex >= sharedGpuSlots_.size()) {
            return false;
        }

        if (match.needsCopy) {
            if (!ensureGpuSlotBuffer(device.Get(), sharedGpuSlots_, totalSharedGpuPoolBytes_,
                                     SharedPalettePoolCache::kDefaultMaxPoolBytes,
                                     match.slotIndex, match.curBufIdx,
                                     pDesc.ByteWidth, pDesc.StructureByteStride)) {
                sharedPoolCache_.invalidateSlot(match.slotIndex);
                return false;
            }
            D3D11_BOX srcBox{};
            srcBox.left = 0u;
            srcBox.top = 0u;
            srcBox.front = 0u;
            srcBox.right = pDesc.ByteWidth;
            srcBox.bottom = 1u;
            srcBox.back = 1u;
            context->CopySubresourceRegion(
                sharedGpuSlots_[match.slotIndex].buf[match.curBufIdx].Get(), 0u,
                0u, 0u, 0u,
                paletteBuf.Get(), 0u, &srcBox);
            ++stats_.sharedPoolCopies;
        }

        if (!match.hit) {
            return false;
        }
        auto& prevSrv = sharedGpuSlots_[match.slotIndex].srv[match.prevBufIdx];
        if (!prevSrv || sharedGpuSlots_[match.slotIndex].byteWidth[match.prevBufIdx] != pDesc.ByteWidth) {
            ++stats_.rejectPrevSrvMissing;
            return false;
        }
        bindPrev = prevSrv.Get();
    } else {
        // Small per-character bone-palette buffer: key by draw identity in PaletteRingCache.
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
        if (match.hit) {
            ++stats_.ringHits;
        } else {
            ++stats_.ringMisses;
        }
        if (match.evicted) {
            ++stats_.ringEvictions;
        }
        if (match.slotIndex >= gpuSlots_.size()) {
            return false;
        }

        // Snapshot current-frame bone palette for next frame (N+1).
        if (!ensureGpuSlotBuffer(device.Get(), gpuSlots_, totalGpuPoolBytes_,
                                 PaletteRingCache::kDefaultMaxPoolBytes,
                                 match.slotIndex, match.curBufIdx,
                                 pDesc.ByteWidth, pDesc.StructureByteStride)) {
            return false;
        }
        D3D11_BOX srcBox{};
        srcBox.left = 0u;
        srcBox.top = 0u;
        srcBox.front = 0u;
        srcBox.right = pDesc.ByteWidth;
        srcBox.bottom = 1u;
        srcBox.back = 1u;
        context->CopySubresourceRegion(
            gpuSlots_[match.slotIndex].buf[match.curBufIdx].Get(), 0u,
            0u, 0u, 0u,
            paletteBuf.Get(), 0u, &srcBox);

        // First frame or mismatch -> fail-open (original VS + residual_flow_pass handles frame 0).
        if (!match.hit) {
            return false;
        }

        auto& prevSrv = gpuSlots_[match.slotIndex].srv[match.prevBufIdx];
        if (!prevSrv || gpuSlots_[match.slotIndex].byteWidth[match.prevBufIdx] != pDesc.ByteWidth) {
            ++stats_.rejectPrevSrvMissing;
            return false;
        }
        bindPrev = prevSrv.Get();
    }

    outOverride.context = context;
    outOverride.originalVs = boundVs;
    context->VSGetShaderResources(kPrevPaletteSlot, 1u, &outOverride.originalPrevSrv);

    context->VSSetShaderResources(kPrevPaletteSlot, 1u, &bindPrev);
    context->VSSetShader(entry->clonedVs.Get(), nullptr, 0u);
    outOverride.active = true;
    ++stats_.drawsClonedActive;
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
        t_inInternalCreateVs = false;
        outOverride.restore();
        return false;
    }
    return ctx.activated;
}

} // namespace edpe

#endif // _WIN32
