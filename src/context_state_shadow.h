#pragma once

#include "weapon_motion.h"

#include <bit>
#include <cstdint>

struct ID3D11BlendState;
struct ID3D11Buffer;
struct ID3D11DepthStencilState;
struct ID3D11PixelShader;
struct ID3D11RasterizerState;
struct ID3D11SamplerState;
struct ID3D11ShaderResourceView;
struct ID3D11VertexShader;

namespace edpe {

enum class ShaderStage : uint8_t {
    kVS = 0,
    kPS = 1,
    kCS = 2,
};

enum class SrvBindAction : uint8_t {
    kForward = 0,
    kTrimmed = 1,
    kSkip = 2,
};

struct SrvBindPlan {
    SrvBindAction action = SrvBindAction::kForward;
    uint32_t startSlot = 0u;
    uint32_t numViews = 0u;
    uint32_t slotsSaved = 0u;
};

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
    StateBindCounter vsSamplers{};
    StateBindCounter csSamplers{};
    StateBindCounter vsCbs{};
    StateBindCounter psCbs{};
    StateBindCounter csCbs{};
    StateBindCounter vsSrvs{};
    StateBindCounter psSrvs{};
    StateBindCounter csSrvs{};
    uint64_t srvNullTrimCalls = 0u;
    uint64_t srvNullTrimSlotsSaved = 0u;

    void reset() noexcept {
        ps = {};
        rs = {};
        bs = {};
        psSamplers = {};
        vsSamplers = {};
        csSamplers = {};
        vsCbs = {};
        psCbs = {};
        csCbs = {};
        vsSrvs = {};
        psSrvs = {};
        csSrvs = {};
        srvNullTrimCalls = 0u;
        srvNullTrimSlotsSaved = 0u;
    }
};

// POD + non-owning shadow state tracked on the primary immediate D3D11 context.
// Never store or dereference raw ID3D11DepthStencilState* pointers (avoids ABA/dangling pointers).
// Non-owning PS/RS/BS/Sampler/CB/SRV pointers are strictly guarded by atomic creation epochs (ABA-safe).
// PS/RS/BS are telemetry-only (0.0% redundant in live Cobra concourse captures); VS/PS/CS Samplers,
// Constant Buffers, SRVs, and null-SRV clear-storm trimming support active filtering via [Optimizations] StateFilter=1.
struct ContextShadowState {
    static constexpr uint32_t kStageCount = 3u;
    static constexpr uint32_t kMaxConstantBuffers = 14u;
    static constexpr uint32_t kMaxSamplers = 16u;
    static constexpr uint32_t kMaxPsSamplers = kMaxSamplers;
    static constexpr uint32_t kMaxSrvs = 128u;

    struct SrvStageShadow {
        uint64_t validMask[2] = {0u, 0u};
        uint64_t nonNullMask[2] = {0u, 0u}; // invariant: (nonNullMask[w] & ~validMask[w]) == 0
        ID3D11ShaderResourceView* views[kMaxSrvs]{};

        void invalidateAll() noexcept {
            validMask[0] = 0u;
            validMask[1] = 0u;
            nonNullMask[0] = 0u;
            nonNullMask[1] = 0u;
        }

        void onOutputHazard() noexcept {
            // D3D11 RTV/DSV/UAV binds can only auto-unbind currently non-null SRVs.
            // Slots already known-null (valid=1, nonNull=0) remain guaranteed null.
            validMask[0] &= ~nonNullMask[0];
            validMask[1] &= ~nonNullMask[1];
            nonNullMask[0] = 0u;
            nonNullMask[1] = 0u;
        }
    };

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
    uint16_t vsSamplerValidMask = 0u;
    ID3D11SamplerState* vsSamplers[kMaxSamplers]{};
    uint16_t csSamplerValidMask = 0u;
    ID3D11SamplerState* csSamplers[kMaxSamplers]{};

    uint16_t cbValidMask[kStageCount]{};
    ID3D11Buffer* cbs[kStageCount][kMaxConstantBuffers]{};

    SrvStageShadow srvs[kStageCount]{};

    bool vsCb1Valid = false;
    ID3D11Buffer* vsCb1 = nullptr;
    uint64_t vsCb1BindGen = 0u;

    // Monotonic split epochs (CPU-03): initialized to 1u and never reset to 0u (ABA-safe).
    uint64_t omDepthEpoch = 1u;
    uint64_t omOutputEpoch = 1u;
    uint64_t auxStageEpoch = 1u;
    uint64_t cb1Epoch = 1u;

    StateBindStats bindStats{};

    static constexpr uint64_t rangeMask64(uint32_t begin, uint32_t end) noexcept {
        if (begin >= 64u || end <= begin) {
            return 0u;
        }
        const uint32_t clampedEnd = (end > 64u) ? 64u : end;
        const uint32_t count = clampedEnd - begin;
        if (count >= 64u) {
            return ~0ull;
        }
        return ((1ull << count) - 1ull) << begin;
    }

    static constexpr uint32_t stageIndex(ShaderStage stage) noexcept {
        return static_cast<uint32_t>(stage);
    }

    StateBindCounter& cbCounterForStage(ShaderStage stage) noexcept {
        switch (stage) {
        case ShaderStage::kVS: return bindStats.vsCbs;
        case ShaderStage::kPS: return bindStats.psCbs;
        case ShaderStage::kCS: return bindStats.csCbs;
        default:               return bindStats.vsCbs;
        }
    }

    StateBindCounter& samplerCounterForStage(ShaderStage stage) noexcept {
        switch (stage) {
        case ShaderStage::kVS: return bindStats.vsSamplers;
        case ShaderStage::kPS: return bindStats.psSamplers;
        case ShaderStage::kCS: return bindStats.csSamplers;
        default:               return bindStats.psSamplers;
        }
    }

    StateBindCounter& srvCounterForStage(ShaderStage stage) noexcept {
        switch (stage) {
        case ShaderStage::kVS: return bindStats.vsSrvs;
        case ShaderStage::kPS: return bindStats.psSrvs;
        case ShaderStage::kCS: return bindStats.csSrvs;
        default:               return bindStats.psSrvs;
        }
    }

    void onVSSetShader(ID3D11VertexShader* shader) noexcept {
        if (!vsValid || vs != shader) {
            ++auxStageEpoch;
        }
        vs = shader;
        vsValid = true;
    }

    // Returns true iff every slot in [startSlot, startSlot + numBuffers) was in-bounds and already matched.
    // Preserves CPU-03 contract: cb1Epoch bumps strictly when VS slot 1 changes, never for slot 0/2.
    bool onVSSetConstantBuffers(uint32_t startSlot, uint32_t numBuffers,
                                ID3D11Buffer* const* buffers, bool recordStats = false) noexcept {
        if (numBuffers == 0u || startSlot >= kMaxConstantBuffers) {
            return false;
        }
        if (numBuffers > (kMaxConstantBuffers - startSlot)) {
            for (uint32_t slot = startSlot; slot < kMaxConstantBuffers; ++slot) {
                const uint16_t bit = static_cast<uint16_t>(1u << slot);
                cbValidMask[0] = static_cast<uint16_t>(cbValidMask[0] & ~bit);
                cbs[0][slot] = nullptr;
                if (slot == 1u) {
                    vsCb1Valid = false;
                    vsCb1 = nullptr;
                    ++vsCb1BindGen;
                    ++cb1Epoch;
                }
            }
            ++auxStageEpoch;
            return false;
        }
        if (!buffers) {
            const uint32_t endSlot = startSlot + numBuffers;
            bool nonCb1Changed = false;
            for (uint32_t slot = startSlot; slot < endSlot; ++slot) {
                const uint16_t bit = static_cast<uint16_t>(1u << slot);
                cbValidMask[0] = static_cast<uint16_t>(cbValidMask[0] & ~bit);
                cbs[0][slot] = nullptr;
                if (slot == 1u) {
                    if (!vsCb1Valid || vsCb1 != nullptr) {
                        vsCb1 = nullptr;
                        ++vsCb1BindGen;
                        ++cb1Epoch;
                    }
                    vsCb1Valid = true;
                } else {
                    nonCb1Changed = true;
                }
            }
            if (nonCb1Changed) {
                ++auxStageEpoch;
            }
            return false;
        }
        const uint32_t endSlot = startSlot + numBuffers;
        if (recordStats) {
            ++bindStats.vsCbs.total;
        }
        bool allMatch = true;
        bool nonCb1Changed = false;
        for (uint32_t slot = startSlot; slot < endSlot; ++slot) {
            const uint16_t bit = static_cast<uint16_t>(1u << slot);
            ID3D11Buffer* incoming = buffers[slot - startSlot];
            if ((cbValidMask[0] & bit) == 0u || cbs[0][slot] != incoming) {
                allMatch = false;
                cbs[0][slot] = incoming;
                cbValidMask[0] = static_cast<uint16_t>(cbValidMask[0] | bit);
                if (slot != 1u) {
                    nonCb1Changed = true;
                }
            }
            if (slot == 1u) {
                if (!vsCb1Valid || vsCb1 != incoming) {
                    vsCb1 = incoming;
                    ++vsCb1BindGen;
                    ++cb1Epoch;
                }
                vsCb1Valid = true;
            }
        }
        if (nonCb1Changed) {
            ++auxStageEpoch;
        }
        if (allMatch) {
            if (recordStats) {
                ++bindStats.vsCbs.redundant;
            }
            return true;
        }
        return false;
    }

    bool onStageSetConstantBuffers(ShaderStage stage, uint32_t startSlot, uint32_t numBuffers,
                                   ID3D11Buffer* const* buffers, bool recordStats = true) noexcept {
        if (stage == ShaderStage::kVS) {
            return onVSSetConstantBuffers(startSlot, numBuffers, buffers, recordStats);
        }
        const uint32_t idx = stageIndex(stage);
        if (idx >= kStageCount || numBuffers == 0u || startSlot >= kMaxConstantBuffers) {
            return false;
        }
        if (numBuffers > (kMaxConstantBuffers - startSlot) || !buffers) {
            const uint32_t endSlot = (numBuffers > (kMaxConstantBuffers - startSlot))
                ? kMaxConstantBuffers : (startSlot + numBuffers);
            for (uint32_t slot = startSlot; slot < endSlot; ++slot) {
                const uint16_t bit = static_cast<uint16_t>(1u << slot);
                cbValidMask[idx] = static_cast<uint16_t>(cbValidMask[idx] & ~bit);
                cbs[idx][slot] = nullptr;
            }
            ++auxStageEpoch;
            return false;
        }
        const uint32_t endSlot = startSlot + numBuffers;
        auto& counter = cbCounterForStage(stage);
        if (recordStats) {
            ++counter.total;
        }
        bool allMatch = true;
        bool changed = false;
        for (uint32_t slot = startSlot; slot < endSlot; ++slot) {
            const uint16_t bit = static_cast<uint16_t>(1u << slot);
            ID3D11Buffer* incoming = buffers[slot - startSlot];
            if ((cbValidMask[idx] & bit) == 0u || cbs[idx][slot] != incoming) {
                allMatch = false;
                changed = true;
                cbs[idx][slot] = incoming;
                cbValidMask[idx] = static_cast<uint16_t>(cbValidMask[idx] | bit);
            }
        }
        if (changed) {
            ++auxStageEpoch;
        }
        if (allMatch) {
            if (recordStats) {
                ++counter.redundant;
            }
            return true;
        }
        return false;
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
        if (numSamplers > (kMaxPsSamplers - startSlot)) {
            for (uint32_t slot = startSlot; slot < kMaxPsSamplers; ++slot) {
                const uint16_t bit = static_cast<uint16_t>(1u << slot);
                psSamplerValidMask = static_cast<uint16_t>(psSamplerValidMask & ~bit);
                psSamplers[slot] = nullptr;
            }
            ++auxStageEpoch;
            return false;
        }
        if (recordStats) {
            ++bindStats.psSamplers.total;
        }
        const uint32_t endSlot = startSlot + numSamplers;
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

    bool onStageSetSamplers(ShaderStage stage, uint32_t startSlot, uint32_t numSamplers,
                            ID3D11SamplerState* const* samplers, bool recordStats = true) noexcept {
        if (stage == ShaderStage::kPS) {
            return onPSSetSamplers(startSlot, numSamplers, samplers, recordStats);
        }
        if (numSamplers == 0u || startSlot >= kMaxSamplers) {
            return false;
        }
        uint16_t& validMask = (stage == ShaderStage::kVS) ? vsSamplerValidMask : csSamplerValidMask;
        ID3D11SamplerState** table = (stage == ShaderStage::kVS) ? vsSamplers : csSamplers;
        if (numSamplers > (kMaxSamplers - startSlot) || !samplers) {
            const uint32_t endSlot = (numSamplers > (kMaxSamplers - startSlot))
                ? kMaxSamplers : (startSlot + numSamplers);
            for (uint32_t slot = startSlot; slot < endSlot; ++slot) {
                const uint16_t bit = static_cast<uint16_t>(1u << slot);
                validMask = static_cast<uint16_t>(validMask & ~bit);
                table[slot] = nullptr;
            }
            ++auxStageEpoch;
            return false;
        }
        const uint32_t endSlot = startSlot + numSamplers;
        auto& counter = samplerCounterForStage(stage);
        if (recordStats) {
            ++counter.total;
        }
        bool allMatch = true;
        bool changed = false;
        for (uint32_t slot = startSlot; slot < endSlot; ++slot) {
            const uint16_t bit = static_cast<uint16_t>(1u << slot);
            ID3D11SamplerState* incoming = samplers[slot - startSlot];
            if ((validMask & bit) == 0u || table[slot] != incoming) {
                allMatch = false;
                changed = true;
                table[slot] = incoming;
                validMask = static_cast<uint16_t>(validMask | bit);
            }
        }
        if (changed) {
            ++auxStageEpoch;
        }
        if (allMatch) {
            if (recordStats) {
                ++counter.redundant;
            }
            return true;
        }
        return false;
    }

    SrvBindPlan onStageSetShaderResources(ShaderStage stage, uint32_t startSlot, uint32_t numViews,
                                          ID3D11ShaderResourceView* const* views,
                                          bool allowDedup, bool allowNullTrim,
                                          bool recordStats = true) noexcept {
        const uint32_t idx = stageIndex(stage);
        if (idx >= kStageCount || numViews == 0u || startSlot >= kMaxSrvs) {
            return {SrvBindAction::kForward, startSlot, numViews, 0u};
        }
        auto& s = srvs[idx];
        if (numViews > (kMaxSrvs - startSlot) || !views) {
            const uint32_t endSlot = (numViews > (kMaxSrvs - startSlot))
                ? kMaxSrvs : (startSlot + numViews);
            const uint64_t rangeLo = rangeMask64(startSlot, endSlot);
            const uint64_t rangeHi = (endSlot > 64u)
                ? rangeMask64(startSlot > 64u ? (startSlot - 64u) : 0u, endSlot - 64u)
                : 0ull;
            s.validMask[0] &= ~rangeLo;
            s.validMask[1] &= ~rangeHi;
            s.nonNullMask[0] &= ~rangeLo;
            s.nonNullMask[1] &= ~rangeHi;
            for (uint32_t slot = startSlot; slot < endSlot; ++slot) {
                s.views[slot] = nullptr;
            }
            ++auxStageEpoch;
            return {SrvBindAction::kForward, startSlot, numViews, 0u};
        }
        auto& counter = srvCounterForStage(stage);
        if (recordStats) {
            ++counter.total;
        }

        bool allNull = true;
        for (uint32_t i = 0u; i < numViews; ++i) {
            if (views[i] != nullptr) {
                allNull = false;
                break;
            }
        }

        const uint32_t endSlot = startSlot + numViews;
        if (allNull) {
            const uint64_t rangeLo = rangeMask64(startSlot, endSlot);
            const uint64_t rangeHi = (endSlot > 64u)
                ? rangeMask64(startSlot > 64u ? (startSlot - 64u) : 0u, endSlot - 64u)
                : 0ull;
            const uint64_t knownNullLo = s.validMask[0] & ~s.nonNullMask[0];
            const uint64_t knownNullHi = s.validMask[1] & ~s.nonNullMask[1];
            const uint64_t dirtyLo = rangeLo & ~knownNullLo;
            const uint64_t dirtyHi = rangeHi & ~knownNullHi;

            if (dirtyLo == 0ull && dirtyHi == 0ull) {
                if (recordStats) {
                    ++counter.redundant;
                }
                if (allowDedup || allowNullTrim) {
                    if (recordStats && allowNullTrim) {
                        ++bindStats.srvNullTrimCalls;
                        bindStats.srvNullTrimSlotsSaved += numViews;
                    }
                    return {SrvBindAction::kSkip, startSlot, 0u, numViews};
                }
                return {SrvBindAction::kForward, startSlot, numViews, 0u};
            }

            s.validMask[0] |= rangeLo;
            s.validMask[1] |= rangeHi;
            s.nonNullMask[0] &= ~rangeLo;
            s.nonNullMask[1] &= ~rangeHi;
            uint64_t m0 = dirtyLo;
            while (m0 != 0ull) {
                const uint32_t b = static_cast<uint32_t>(std::countr_zero(m0));
                s.views[b] = nullptr;
                m0 &= (m0 - 1ull);
            }
            uint64_t m1 = dirtyHi;
            while (m1 != 0ull) {
                const uint32_t b = static_cast<uint32_t>(std::countr_zero(m1));
                s.views[64u + b] = nullptr;
                m1 &= (m1 - 1ull);
            }

            const uint32_t firstDirty = (dirtyLo != 0ull)
                ? static_cast<uint32_t>(std::countr_zero(dirtyLo))
                : (64u + static_cast<uint32_t>(std::countr_zero(dirtyHi)));
            const uint32_t lastDirty = (dirtyHi != 0ull)
                ? (127u - static_cast<uint32_t>(std::countl_zero(dirtyHi)))
                : (63u - static_cast<uint32_t>(std::countl_zero(dirtyLo)));
            const uint32_t trimCount = lastDirty - firstDirty + 1u;
            ++auxStageEpoch;

            if (allowNullTrim && trimCount < numViews) {
                const uint32_t saved = numViews - trimCount;
                if (recordStats) {
                    ++bindStats.srvNullTrimCalls;
                    bindStats.srvNullTrimSlotsSaved += saved;
                }
                return {SrvBindAction::kTrimmed, firstDirty, trimCount, saved};
            }
            return {SrvBindAction::kForward, startSlot, numViews, 0u};
        }

        bool allMatch = true;
        for (uint32_t slot = startSlot; slot < endSlot; ++slot) {
            const uint32_t w = slot >> 6u;
            const uint64_t bit = 1ull << (slot & 63u);
            ID3D11ShaderResourceView* incoming = views[slot - startSlot];
            const bool slotValid = (s.validMask[w] & bit) != 0ull;
            const bool slotNonNull = (s.nonNullMask[w] & bit) != 0ull;
            const bool matched = slotValid && (slotNonNull ? (s.views[slot] == incoming) : (incoming == nullptr));
            if (!matched) {
                allMatch = false;
                s.validMask[w] |= bit;
                if (incoming != nullptr) {
                    s.nonNullMask[w] |= bit;
                } else {
                    s.nonNullMask[w] &= ~bit;
                }
                s.views[slot] = incoming;
            }
        }
        if (allMatch) {
            if (recordStats) {
                ++counter.redundant;
            }
            if (allowDedup) {
                return {SrvBindAction::kSkip, startSlot, 0u, 0u};
            }
            return {SrvBindAction::kForward, startSlot, numViews, 0u};
        }
        ++auxStageEpoch;
        return {SrvBindAction::kForward, startSlot, numViews, 0u};
    }

    // D3D11 automatically unbinds any currently non-null SRVs that alias a newly bound RTV/DSV/UAV.
    // Known-null SRV slots remain known-null. Does not bump omDepthEpoch / omOutputEpoch / cb1Epoch.
    void onOutputHazard() noexcept {
        for (uint32_t i = 0u; i < kStageCount; ++i) {
            srvs[i].onOutputHazard();
        }
        ++auxStageEpoch;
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

    void invalidateStageSamplers(ShaderStage stage) noexcept {
        if (stage == ShaderStage::kPS) {
            invalidatePsSamplers();
            return;
        }
        uint16_t& validMask = (stage == ShaderStage::kVS) ? vsSamplerValidMask : csSamplerValidMask;
        ID3D11SamplerState** table = (stage == ShaderStage::kVS) ? vsSamplers : csSamplers;
        validMask = 0u;
        for (uint32_t i = 0u; i < kMaxSamplers; ++i) {
            table[i] = nullptr;
        }
        ++auxStageEpoch;
    }

    void invalidateSamplers() noexcept {
        psSamplerValidMask = 0u;
        vsSamplerValidMask = 0u;
        csSamplerValidMask = 0u;
        for (uint32_t i = 0u; i < kMaxSamplers; ++i) {
            psSamplers[i] = nullptr;
            vsSamplers[i] = nullptr;
            csSamplers[i] = nullptr;
        }
        ++auxStageEpoch;
    }

    void invalidateVsCb1() noexcept {
        vsCb1Valid = false;
        vsCb1 = nullptr;
        ++cb1Epoch;
    }

    void invalidateStageCbs(ShaderStage stage) noexcept {
        const uint32_t idx = stageIndex(stage);
        if (idx >= kStageCount) {
            return;
        }
        cbValidMask[idx] = 0u;
        for (uint32_t i = 0u; i < kMaxConstantBuffers; ++i) {
            cbs[idx][i] = nullptr;
        }
        if (stage == ShaderStage::kVS) {
            vsCb1Valid = false;
            vsCb1 = nullptr;
            ++cb1Epoch;
        }
        ++auxStageEpoch;
    }

    void invalidateCbs() noexcept {
        for (uint32_t s = 0u; s < kStageCount; ++s) {
            cbValidMask[s] = 0u;
            for (uint32_t i = 0u; i < kMaxConstantBuffers; ++i) {
                cbs[s][i] = nullptr;
            }
        }
        vsCb1Valid = false;
        vsCb1 = nullptr;
        ++cb1Epoch;
        ++auxStageEpoch;
    }

    void invalidateStageSrvs(ShaderStage stage) noexcept {
        const uint32_t idx = stageIndex(stage);
        if (idx >= kStageCount) {
            return;
        }
        srvs[idx].invalidateAll();
        ++auxStageEpoch;
    }

    void invalidateSrvs() noexcept {
        for (uint32_t s = 0u; s < kStageCount; ++s) {
            srvs[s].invalidateAll();
        }
        ++auxStageEpoch;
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
        vsSamplerValidMask = 0u;
        csSamplerValidMask = 0u;
        for (uint32_t i = 0u; i < kMaxSamplers; ++i) {
            psSamplers[i] = nullptr;
            vsSamplers[i] = nullptr;
            csSamplers[i] = nullptr;
        }
        for (uint32_t s = 0u; s < kStageCount; ++s) {
            cbValidMask[s] = 0u;
            for (uint32_t i = 0u; i < kMaxConstantBuffers; ++i) {
                cbs[s][i] = nullptr;
            }
            srvs[s].invalidateAll();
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
