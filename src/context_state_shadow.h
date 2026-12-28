#pragma once

#include "weapon_motion.h"

#include <cstdint>

struct ID3D11BlendState;
struct ID3D11Buffer;
struct ID3D11DepthStencilState;
struct ID3D11PixelShader;
struct ID3D11RasterizerState;
struct ID3D11SamplerState;
struct ID3D11VertexShader;

namespace edpe {

struct StateBindCounter {
    uint64_t total = 0u;
    uint64_t redundant = 0u;

    double redundantPercent() const noexcept {
        return total > 0u ? (static_cast<double>(redundant) * 100.0) / static_cast<double>(total) : 0.0;
    }
};

struct StateBindStats {
    StateBindCounter ps{};
    StateBindCounter rs{};
    StateBindCounter bs{};
    StateBindCounter psSamplers{};

    void reset() noexcept {
        ps = {};
        rs = {};
        bs = {};
        psSamplers = {};
    }
};

// POD + non-owning shadow state tracked on the primary immediate D3D11 context.
// Never store or dereference raw ID3D11DepthStencilState* pointers (avoids ABA/dangling pointers).
// Non-owning PS/RS/BS/Sampler pointers are strictly guarded by atomic creation epochs (ABA-safe).
// PS/RS/BS are telemetry-only (0.0% redundant in live Cobra concourse captures); PSSetSamplers
// (~94% redundant post-remap) supports opt-in active filtering via [Optimizations] StateFilter=1.
struct ContextShadowState {
    static constexpr uint32_t kMaxPsSamplers = 16u;

    bool vsValid = false;
    ID3D11VertexShader* vs = nullptr;
    bool dsValid = false;
    bool dsNonNull = false;
    bool depthWriteZero = false;
    uint32_t stencilRef = 0u;
    uint8_t dsFlags = 0u;

    bool psValid = false;
    ID3D11PixelShader* ps = nullptr;

    bool rsValid = false;
    ID3D11RasterizerState* rs = nullptr;

    bool bsValid = false;
    ID3D11BlendState* bs = nullptr;
    float bsBlendFactor[4] = {1.0f, 1.0f, 1.0f, 1.0f};
    uint32_t bsSampleMask = 0xFFFFFFFFu;
    bool bsOpaque = true;

    bool omValid = false;
    bool rtv0NonNull = false;
    const void* rtv0 = nullptr;
    const void* dsv = nullptr;

    uint16_t psSamplerValidMask = 0u;
    ID3D11SamplerState* psSamplers[kMaxPsSamplers]{};

    bool vsCb1Valid = false;
    ID3D11Buffer* vsCb1 = nullptr;
    uint64_t vsCb1BindGen = 0u;

    // Monotonic split epochs (CPU-03): initialized to 1u and never reset to 0u (ABA-safe).
    uint64_t omDepthEpoch = 1u;
    uint64_t omOutputEpoch = 1u;
    uint64_t auxStageEpoch = 1u;
    uint64_t cb1Epoch = 1u;

    StateBindStats bindStats{};

    void onVSSetShader(ID3D11VertexShader* shader) noexcept {
        if (!vsValid || vs != shader) {
            ++auxStageEpoch;
        }
        vs = shader;
        vsValid = true;
    }

    void onVSSetConstantBuffers(uint32_t startSlot, uint32_t numBuffers,
                                ID3D11Buffer* const* buffers) noexcept {
        if (numBuffers == 0u || startSlot > 1u || numBuffers <= (1u - startSlot)) {
            return;
        }
        ID3D11Buffer* incoming = buffers ? buffers[1u - startSlot] : nullptr;
        if (!vsCb1Valid || vsCb1 != incoming) {
            vsCb1 = incoming;
            ++vsCb1BindGen;
            ++cb1Epoch;
        }
        vsCb1Valid = true;
    }

    void onOMSetDepthStencilState(const ID3D11DepthStencilState* state, uint32_t ref,
                                  uint8_t flags = 0u, bool isDepthWriteZero = false) noexcept {
        const bool nextNonNull = (state != nullptr);
        const bool nextDepthWriteZero = nextNonNull && isDepthWriteZero;
        const uint8_t nextFlags = nextNonNull ? flags : 0u;
        if (!dsValid || dsNonNull != nextNonNull || depthWriteZero != nextDepthWriteZero ||
            stencilRef != ref || dsFlags != nextFlags) {
            ++auxStageEpoch;
        }
        dsNonNull = nextNonNull;
        depthWriteZero = nextDepthWriteZero;
        stencilRef = ref;
        dsFlags = nextFlags;
        dsValid = true;
    }

    bool isDepthWriteZero() const noexcept {
        return dsValid && depthWriteZero;
    }

    void onOMSetRenderTargets(bool hasRtv0, const void* boundDsv,
                              const void* boundRtv0 = nullptr) noexcept {
        const bool dsvChanged = !omValid || (dsv != boundDsv);
        const bool outChanged = !omValid || (rtv0NonNull != hasRtv0) ||
                                (rtv0 != boundRtv0) || (hasRtv0 && boundRtv0 == nullptr);
        rtv0NonNull = hasRtv0;
        rtv0 = boundRtv0;
        dsv = boundDsv;
        omValid = true;
        if (dsvChanged) {
            ++omDepthEpoch;
        }
        if (outChanged) {
            ++omOutputEpoch;
        }
    }

    bool onPSSetShader(ID3D11PixelShader* shader, uint32_t numClassInstances, bool recordStats = true) noexcept {
        if (recordStats) {
            ++bindStats.ps.total;
        }
        if (numClassInstances > 0u) {
            invalidatePs();
            return false;
        }
        if (psValid && ps == shader) {
            if (recordStats) {
                ++bindStats.ps.redundant;
            }
            return true;
        }
        ps = shader;
        psValid = true;
        ++auxStageEpoch;
        return false;
    }

    bool onRSSetState(ID3D11RasterizerState* state, bool recordStats = true) noexcept {
        if (recordStats) {
            ++bindStats.rs.total;
        }
        if (rsValid && rs == state) {
            if (recordStats) {
                ++bindStats.rs.redundant;
            }
            return true;
        }
        rs = state;
        rsValid = true;
        ++auxStageEpoch;
        return false;
    }

    bool onOMSetBlendState(ID3D11BlendState* state, const float* blendFactor, uint32_t sampleMask,
                           bool recordStats = true, bool opaque = true) noexcept {
        if (recordStats) {
            ++bindStats.bs.total;
        }
        const float f0 = blendFactor ? blendFactor[0] : 1.0f;
        const float f1 = blendFactor ? blendFactor[1] : 1.0f;
        const float f2 = blendFactor ? blendFactor[2] : 1.0f;
        const float f3 = blendFactor ? blendFactor[3] : 1.0f;
        if (bsValid && bs == state && bsSampleMask == sampleMask &&
            bsBlendFactor[0] == f0 && bsBlendFactor[1] == f1 &&
            bsBlendFactor[2] == f2 && bsBlendFactor[3] == f3) {
            if (recordStats) {
                ++bindStats.bs.redundant;
            }
            return true;
        }
        bs = state;
        bsBlendFactor[0] = f0;
        bsBlendFactor[1] = f1;
        bsBlendFactor[2] = f2;
        bsBlendFactor[3] = f3;
        bsSampleMask = sampleMask;
        bsOpaque = opaque;
        bsValid = true;
        ++auxStageEpoch;
        return false;
    }

    bool onPSSetSamplers(uint32_t startSlot, uint32_t numSamplers,
                         ID3D11SamplerState* const* samplers, bool recordStats = true) noexcept {
        if (numSamplers == 0u || startSlot >= kMaxPsSamplers) {
            return false;
        }
        if (recordStats) {
            ++bindStats.psSamplers.total;
        }
        const uint32_t endSlot = (startSlot + numSamplers > kMaxPsSamplers)
            ? kMaxPsSamplers
            : (startSlot + numSamplers);
        bool allMatch = true;
        for (uint32_t slot = startSlot; slot < endSlot; ++slot) {
            const uint16_t bit = static_cast<uint16_t>(1u << slot);
            ID3D11SamplerState* incoming = samplers ? samplers[slot - startSlot] : nullptr;
            if ((psSamplerValidMask & bit) == 0u || psSamplers[slot] != incoming) {
                allMatch = false;
                psSamplers[slot] = incoming;
                psSamplerValidMask = static_cast<uint16_t>(psSamplerValidMask | bit);
            }
        }
        if (allMatch) {
            if (recordStats) {
                ++bindStats.psSamplers.redundant;
            }
            return true;
        }
        ++auxStageEpoch;
        return false;
    }

    void onClearState() noexcept {
        invalidate();
    }

    void onResizeBuffers() noexcept {
        invalidate();
    }

    void onDeferredContextBoundary() noexcept {
        invalidate();
    }

    void onExecuteCommandList(bool restoreContextState) noexcept {
        if (!restoreContextState) {
            invalidate();
        }
    }

    void invalidatePs() noexcept {
        psValid = false;
        ps = nullptr;
        ++auxStageEpoch;
    }

    void invalidateRs() noexcept {
        rsValid = false;
        rs = nullptr;
        ++auxStageEpoch;
    }

    void invalidateBs() noexcept {
        bsValid = false;
        bs = nullptr;
        bsBlendFactor[0] = 1.0f;
        bsBlendFactor[1] = 1.0f;
        bsBlendFactor[2] = 1.0f;
        bsBlendFactor[3] = 1.0f;
        bsSampleMask = 0xFFFFFFFFu;
        bsOpaque = true;
        ++auxStageEpoch;
    }

    void invalidateDs() noexcept {
        dsValid = false;
        dsNonNull = false;
        depthWriteZero = false;
        stencilRef = 0u;
        dsFlags = 0u;
        ++auxStageEpoch;
    }

    void invalidateOm() noexcept {
        omValid = false;
        rtv0NonNull = false;
        rtv0 = nullptr;
        dsv = nullptr;
        ++omDepthEpoch;
        ++omOutputEpoch;
    }

    void invalidatePsSamplers() noexcept {
        psSamplerValidMask = 0u;
        for (uint32_t i = 0u; i < kMaxPsSamplers; ++i) {
            psSamplers[i] = nullptr;
        }
        ++auxStageEpoch;
    }

    void invalidateVsCb1() noexcept {
        vsCb1Valid = false;
        vsCb1 = nullptr;
        ++cb1Epoch;
    }

    void invalidate() noexcept {
        vsValid = false;
        vs = nullptr;
        dsValid = false;
        dsNonNull = false;
        depthWriteZero = false;
        stencilRef = 0u;
        dsFlags = 0u;
        omValid = false;
        rtv0NonNull = false;
        rtv0 = nullptr;
        dsv = nullptr;
        psValid = false;
        ps = nullptr;
        rsValid = false;
        rs = nullptr;
        bsValid = false;
        bs = nullptr;
        bsBlendFactor[0] = 1.0f;
        bsBlendFactor[1] = 1.0f;
        bsBlendFactor[2] = 1.0f;
        bsBlendFactor[3] = 1.0f;
        bsSampleMask = 0xFFFFFFFFu;
        bsOpaque = true;
        psSamplerValidMask = 0u;
        for (uint32_t i = 0u; i < kMaxPsSamplers; ++i) {
            psSamplers[i] = nullptr;
        }
        vsCb1Valid = false;
        vsCb1 = nullptr;
        // Strictly monotonic: increment every epoch once per full invalidation (never reset to 0).
        ++omDepthEpoch;
        ++omOutputEpoch;
        ++auxStageEpoch;
        ++cb1Epoch;
    }

    StateBindStats takeBindStats() noexcept {
        const StateBindStats out = bindStats;
        bindStats.reset();
        return out;
    }

    WeaponCaptureShadowHint snapshot() const noexcept {
        return {vsValid, vs, dsValid, dsNonNull, stencilRef, dsFlags,
                psValid, ps, bsValid, bs, bsSampleMask, bsOpaque,
                omValid, rtv0NonNull, dsv};
    }

    // Pure predicate matching WeaponMotionTracker::isOpaqueVisibleViewmodelDrawCached stencil gate.
    static bool canRejectNonSkinnedByShadow(const WeaponCaptureShadowHint& h, bool onFoot) noexcept {
        if (!h.hasDs) return false;
        if (!h.dsNonNull) return true;
        const uint32_t masked = h.stencilRef & kDynamicViewmodelStencilMask;
        return onFoot ? (masked != kWeaponStencilBit) : (masked == 0u);
    }

    // Pure predicate matching WeaponMotionTracker's opaque PS/SampleMask gate across all capture paths.
    static bool canRejectByPsOrSampleMask(const WeaponCaptureShadowHint& h) noexcept {
        if (h.hasPs && h.ps == nullptr) return true;
        if (h.hasBs && h.bsSampleMask == 0u) return true;
        return false;
    }
};

// ABA-safe memoization of resolved DSV backing resource / scene-depth classification,
// keyed strictly on ContextShadowState::omDepthEpoch and raw DSV identity.
struct DsvResolutionMemo {
    uint64_t epoch = 0u;
    const void* dsv = nullptr;
    const void* resource = nullptr;
    bool isSceneDepth = false;

    bool matches(uint64_t curEpoch, const void* curDsv) const noexcept {
        return epoch != 0u && epoch == curEpoch && dsv == curDsv;
    }

    void store(uint64_t curEpoch, const void* curDsv, const void* res, bool sceneDepth) noexcept {
        epoch = curEpoch;
        dsv = curDsv;
        resource = res;
        isSceneDepth = sceneDepth;
    }

    void invalidate() noexcept {
        epoch = 0u;
        dsv = nullptr;
        resource = nullptr;
        isSceneDepth = false;
    }
};

} // namespace edpe
