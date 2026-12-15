#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace edpe {

// Known Elite Dangerous light-flare / glare vertex shader FNV-1a hashes (<= 4.4 and 4.5+).
inline constexpr bool isKnownFlareVsHash(uint64_t vsHash) noexcept {
    switch (vsHash) {
    case 0xEA9C5A11E64E94F0ull: // 9-tap world light-flare / bloom sprite
    case 0x94D5C556DFD6D705ull: // 25-tap instanced glare / light-flare train (<= 4.4)
    case 0x65A104DD004F56B8ull: // 25-tap instanced glare / light-flare train (4.5+)
    case 0x3D05E7CF11AC9BEEull: // Alternate instanced glare / light-flare sprite (<= 4.4)
    case 0x7C7D221D48456CFEull: // Alternate instanced glare / light-flare sprite (4.5+)
    case 0xB75A6FF2CA9FA5D6ull: // Interior / station additive flare billboard (<= 4.4)
    case 0xDBF16A9F9B1E37C7ull: // Interior / station additive flare billboard (4.5+)
        return true;
    default:
        return false;
    }
}

// Known Elite Dangerous light-flare / glare pixel shader FNV-1a hashes (<= 4.4 and 4.5+).
inline constexpr bool isKnownFlarePsHash(uint64_t psHash) noexcept {
    switch (psHash) {
    case 0x912477AEF6958379ull: // 16x8 flare atlas PS (shared across builds)
    case 0xC514FE6EFBDDBB57ull: // 9-tap world light-flare PS
    case 0xD56F859BE4781431ull: // Interior / station additive flare PS (<= 4.4)
    case 0xCFABD28247E7DA9Eull: // Interior / station additive flare PS (4.5+)
        return true;
    default:
        return false;
    }
}

// Returns true when a Texture2D matches the 2048x1024 BC7 flare/glare art sheets.
inline constexpr bool isFlareArtSheetDesc(uint32_t width, uint32_t height, uint32_t dxgiFormat) noexcept {
    return width == 2048u && height == 1024u &&
           (dxgiFormat == 97u || dxgiFormat == 98u || dxgiFormat == 99u);
}

// Returns true when draw topology matches an instanced or single-instance flare quad draw.
inline constexpr bool isFlareDrawShape(uint32_t vertexCount, uint32_t instanceCount) noexcept {
    return (vertexCount == 6u && instanceCount >= 1u) ||
           (vertexCount == 4u && instanceCount > 1u);
}

// Fixed-capacity cache of unjittered 192/208-byte CB0 camera blocks captured at Unmap
// so CB0-projected flare draws can bind clean projection matrices during depth occlusion testing.
struct CleanCb0Entry {
    uintptr_t key = 0;
    uint64_t frame = ~0ull;
    uint64_t stamp = 0;
    uint32_t byteWidth = 0;
    bool hasFullBytes = false;
    alignas(16) float cleanBytes[52]{};
};

class CleanCb0Cache {
public:
    static constexpr size_t kMaxEntries = 8u;

    void record(uintptr_t key, uint64_t frame, uint32_t byteWidth, const void* fullCleanBytes) noexcept {
        if (!key) return;
        size_t target = kMaxEntries;
        size_t empty = kMaxEntries;
        size_t oldest = 0u;
        uint64_t oldestStamp = m_entries[0].stamp;
        for (size_t i = 0; i < kMaxEntries; ++i) {
            if (m_entries[i].key == key) {
                target = i;
                break;
            }
            if (m_entries[i].key == 0 && empty == kMaxEntries) {
                empty = i;
            }
            if (m_entries[i].stamp < oldestStamp) {
                oldestStamp = m_entries[i].stamp;
                oldest = i;
            }
        }
        if (target == kMaxEntries) {
            target = (empty < kMaxEntries) ? empty : oldest;
        }
        CleanCb0Entry& entry = m_entries[target];
        entry.key = key;
        entry.frame = frame;
        entry.stamp = ++m_stamp;
        entry.byteWidth = byteWidth;
        if (fullCleanBytes != nullptr && (byteWidth == 192u || byteWidth == 208u)) {
            std::memcpy(entry.cleanBytes, fullCleanBytes, byteWidth);
            entry.hasFullBytes = true;
        } else {
            entry.hasFullBytes = false;
        }
    }

    void invalidate(uintptr_t key) noexcept {
        if (!key) return;
        for (size_t i = 0; i < kMaxEntries; ++i) {
            if (m_entries[i].key == key) {
                m_entries[i].key = 0;
                m_entries[i].frame = ~0ull;
                m_entries[i].byteWidth = 0;
                m_entries[i].hasFullBytes = false;
            }
        }
    }

    void reset() noexcept {
        for (size_t i = 0; i < kMaxEntries; ++i) {
            m_entries[i] = CleanCb0Entry{};
        }
        m_stamp = 0;
    }

    const CleanCb0Entry* find(uintptr_t key, uint64_t frame) const noexcept {
        if (!key) return nullptr;
        for (size_t i = 0; i < kMaxEntries; ++i) {
            if (m_entries[i].key == key && m_entries[i].frame == frame) {
                return &m_entries[i];
            }
        }
        return nullptr;
    }

private:
    CleanCb0Entry m_entries[kMaxEntries]{};
    uint64_t m_stamp = 0;
};

// Temporally stabilizes linear view-Z depth for vertex-shader occlusion tests with
// edge-aware 3x3 neighborhood history acceptance so silhouette edges remain stable.
inline constexpr char kFlareStabilizeDepthCsHlsl[] = R"hlsl(
Texture2D<float>   tCurrDepth : register(t0);
Texture2D<float>   tPrevDepth : register(t1);
RWTexture2D<float> uOutDepth  : register(u0);
SamplerState       sLinear    : register(s0);

cbuffer FlareDepthParams : register(b0) {
    uint2  texSize;
    float2 jitterPx;
    uint   hasHistory;
    float  historyWeight;
    uint   useReproj;
    float  camMoveDist;
    float4 rel0;
    float4 rel1;
    float4 rel2;
    float4 scales; // invNowX, invNowY, prevX, prevY
};

float loadDepth(Texture2D<float> tex, int2 p) {
    p = clamp(p, int2(0, 0), int2(texSize) - 1);
    return tex.Load(int3(p, 0));
}

[numthreads(16, 16, 1)]
void cs_main(uint3 id : SV_DispatchThreadID) {
    if (id.x >= texSize.x || id.y >= texSize.y) return;
    int2 p = int2(id.xy);
    float2 q = clamp(float2(p) + jitterPx, float2(0.0, 0.0), float2(texSize) - 1.0);
    int2 i00 = int2(floor(q));
    int2 i11 = min(i00 + 1, int2(texSize) - 1);
    float2 f = frac(q);

    float d00 = loadDepth(tCurrDepth, int2(i00.x, i00.y));
    float d10 = loadDepth(tCurrDepth, int2(i11.x, i00.y));
    float d01 = loadDepth(tCurrDepth, int2(i00.x, i11.y));
    float d11 = loadDepth(tCurrDepth, int2(i11.x, i11.y));

    float dMin4 = min(min(d00, d10), min(d01, d11));
    float dMax4 = max(max(d00, d10), max(d01, d11));
    int2 pNear = clamp(int2(round(q)), int2(0, 0), int2(texSize) - 1);
    float dCurr = (dMax4 - dMin4 <= 0.15 * max(dMin4, 1e-4))
        ? lerp(lerp(d00, d10, f.x), lerp(d01, d11, f.x), f.y)
        : loadDepth(tCurrDepth, pNear);

    if (hasHistory == 0 || historyWeight <= 0.001) {
        uOutDepth[p] = dCurr;
        return;
    }

    if (useReproj == 0) {
        float dPrev = loadDepth(tPrevDepth, p);
        float dMin3x3 = dCurr;
        float dMax3x3 = dCurr;
        [unroll]
        for (int dy = -1; dy <= 1; ++dy) {
            [unroll]
            for (int dx = -1; dx <= 1; ++dx) {
                if (dx == 0 && dy == 0) continue;
                float nd = loadDepth(tCurrDepth, pNear + int2(dx, dy));
                dMin3x3 = min(dMin3x3, nd);
                dMax3x3 = max(dMax3x3, nd);
            }
        }
        bool edgeAccept = (dPrev >= dMin3x3 * 0.95 && dPrev <= dMax3x3 * 1.05);
        if (abs(dPrev - dCurr) > 0.12 * max(dCurr, 0.1) && !edgeAccept) {
            uOutDepth[p] = dCurr;
            return;
        }
        uOutDepth[p] = lerp(dCurr, dPrev, historyWeight);
        return;
    }

    if (camMoveDist >= 0.04 && dCurr > 0.0 && dCurr < 3.5) {
        uOutDepth[p] = dCurr;
        return;
    }

    float2 uv = (float2(p) + 0.5) / float2(texSize);
    float2 ndc = float2(2.0 * uv.x - 1.0, 1.0 - 2.0 * uv.y);
    bool finiteZ = (dCurr > 0.0 && dCurr <= 20000.0);
    float zScale = finiteZ ? dCurr : 1.0;
    float4 v4 = float4(ndc.x * zScale * scales.x, ndc.y * zScale * scales.y, zScale, finiteZ ? 1.0 : 0.0);
    float3 priorPos = float3(dot(rel0, v4), dot(rel1, v4), dot(rel2, v4));
    if (priorPos.z <= 0.001) {
        uOutDepth[p] = dCurr;
        return;
    }
    float2 priorNdc = float2(priorPos.x * scales.z, priorPos.y * scales.w) / priorPos.z;
    float2 priorUv = float2(0.5 * priorNdc.x + 0.5, 0.5 - 0.5 * priorNdc.y);
    if (any(priorUv < 0.0) || any(priorUv > 1.0)) {
        uOutDepth[p] = dCurr;
        return;
    }

    float dPrev = tPrevDepth.SampleLevel(sLinear, priorUv, 0);
    float expectedZ = finiteZ ? priorPos.z : dCurr;
    int2 pPrior = clamp(int2(round(priorUv * float2(texSize) - 0.5)), int2(0, 0), int2(texSize) - 1);
    float pMin3x3 = dPrev;
    float pMax3x3 = dPrev;
    [unroll]
    for (int dy = -1; dy <= 1; ++dy) {
        [unroll]
        for (int dx = -1; dx <= 1; ++dx) {
            float pd = loadDepth(tPrevDepth, pPrior + int2(dx, dy));
            pMin3x3 = min(pMin3x3, pd);
            pMax3x3 = max(pMax3x3, pd);
        }
    }
    bool edgeAccept = (expectedZ >= pMin3x3 * 0.95 && expectedZ <= pMax3x3 * 1.05);
    if (abs(dPrev - expectedZ) > 0.12 * max(expectedZ, 0.1) && !edgeAccept) {
        uOutDepth[p] = dCurr;
        return;
    }
    float dPrevCurrSpace = finiteZ ? max(dPrev + (dCurr - expectedZ), 0.0) : dCurr;
    uOutDepth[p] = lerp(dCurr, dPrevCurrSpace, historyWeight);
}
)hlsl";

// Temporally stabilizes additive flare color output. Stationary frames use depth-gated
// EMA without spatial 3x3 clamping so uniform per-quad occlusion pulses damp smoothly.
inline constexpr char kFlareColorStabCsHlsl[] = R"hlsl(
Texture2D<float4>   tCurrFlare : register(t0);
Texture2D<float4>   tPrevFlare : register(t1);
Texture2D<float>    tCurrDepth : register(t2);
Texture2D<float>    tPrevDepth : register(t3);
RWTexture2D<float4> uOutFlare  : register(u0);
SamplerState        sLinear    : register(s0);

cbuffer FlareColorStabParams : register(b0) {
    uint2  texSize;
    uint   hasHistory;
    float  blendAlpha;
    uint   useReproj;
    float  camMoveDist;
    float2 _pad;
    float4 rel0;
    float4 rel1;
    float4 rel2;
    float4 scales; // invNowX, invNowY, prevX, prevY
};

[numthreads(16, 16, 1)]
void cs_main(uint3 tid : SV_DispatchThreadID) {
    if (tid.x >= texSize.x || tid.y >= texSize.y) return;
    int2 p = int2(tid.xy);
    int2 maxP = max(int2(texSize) - 1, int2(0, 0));
    float3 curr = max(tCurrFlare.Load(int3(p, 0)).rgb, 0.0.xxx);
    if (hasHistory == 0 || blendAlpha >= 0.999) {
        uOutFlare[p] = float4(curr, 1.0);
        return;
    }

    if (useReproj == 0) {
        float3 prev = max(tPrevFlare.Load(int3(p, 0)).rgb, 0.0.xxx);
        float  dCurr = tCurrDepth.Load(int3(p, 0));
        float  dPrev = tPrevDepth.Load(int3(p, 0));
        if (abs(dPrev - dCurr) > 0.12 * max(dCurr, 0.1)) {
            uOutFlare[p] = float4(curr, 1.0);
            return;
        }
        uOutFlare[p] = float4(lerp(prev, curr, blendAlpha), 1.0);
        return;
    }

    float3 cMin = curr;
    float3 cMax = curr;
    [unroll]
    for (int dy = -1; dy <= 1; ++dy) {
        [unroll]
        for (int dx = -1; dx <= 1; ++dx) {
            if (dx == 0 && dy == 0) continue;
            int2 np = clamp(p + int2(dx, dy), int2(0, 0), maxP);
            float3 nc = max(tCurrFlare.Load(int3(np, 0)).rgb, 0.0.xxx);
            cMin = min(cMin, nc);
            cMax = max(cMax, nc);
        }
    }
    float3 margin = 0.15 * (cMax - cMin);
    float3 clampLo = max(cMin - margin, 0.0.xxx);
    float3 clampHi = cMax + margin;

    float dCurr = tCurrDepth.Load(int3(p, 0));
    if (camMoveDist >= 0.04 && dCurr > 0.0 && dCurr < 3.5) {
        uOutFlare[p] = float4(curr, 1.0);
        return;
    }

    float2 uv = (float2(p) + 0.5) / float2(texSize);
    float2 ndc = float2(2.0 * uv.x - 1.0, 1.0 - 2.0 * uv.y);
    bool finiteZ = (dCurr > 0.0 && dCurr <= 20000.0);
    float zScale = finiteZ ? dCurr : 1.0;
    float4 v4 = float4(ndc.x * zScale * scales.x, ndc.y * zScale * scales.y, zScale, finiteZ ? 1.0 : 0.0);
    float3 priorPos = float3(dot(rel0, v4), dot(rel1, v4), dot(rel2, v4));
    if (priorPos.z <= 0.001) {
        uOutFlare[p] = float4(curr, 1.0);
        return;
    }
    float2 priorNdc = float2(priorPos.x * scales.z, priorPos.y * scales.w) / priorPos.z;
    float2 priorUv = float2(0.5 * priorNdc.x + 0.5, 0.5 - 0.5 * priorNdc.y);
    if (any(priorUv < 0.0) || any(priorUv > 1.0)) {
        uOutFlare[p] = float4(curr, 1.0);
        return;
    }

    float dPrev = tPrevDepth.SampleLevel(sLinear, priorUv, 0);
    float expectedZ = finiteZ ? priorPos.z : dCurr;
    if (abs(dPrev - expectedZ) > 0.15 * max(expectedZ, 0.1)) {
        uOutFlare[p] = float4(curr, 1.0);
        return;
    }

    float3 prev = max(tPrevFlare.SampleLevel(sLinear, priorUv, 0).rgb, 0.0.xxx);
    prev = clamp(prev, clampLo, clampHi);
    uOutFlare[p] = float4(lerp(prev, curr, blendAlpha), 1.0);
}
)hlsl";

inline constexpr char kFlareAddCompositePsHlsl[] = R"hlsl(
Texture2D<float4> tFlare : register(t0);
struct VSOut {
    float4 pos : SV_Position;
    float2 uv  : TEXCOORD0;
};
float4 ps_main(VSOut pin) : SV_Target {
    int2 p = int2(pin.pos.xy);
    return float4(max(tFlare.Load(int3(p, 0)).rgb, 0.0.xxx), 0.0);
}
)hlsl";

} // namespace edpe
