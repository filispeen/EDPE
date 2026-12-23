#pragma once

#include <cstdint>

#ifdef _WIN32
#include <d3d11.h>
#include <wrl/client.h>
#endif

namespace edpe {

inline constexpr uint32_t kSmaaTileWidth = 32u;
inline constexpr uint32_t kSmaaTileHeight = 8u;

struct SmaaTileGrid {
    uint32_t tilesX = 0u;
    uint32_t tilesY = 0u;
    uint32_t totalTiles = 0u;
};

inline constexpr SmaaTileGrid computeSmaaTileGrid(uint32_t width, uint32_t height) noexcept {
    if (width == 0u || height == 0u) {
        return {};
    }
    const uint32_t tx = (width + kSmaaTileWidth - 1u) / kSmaaTileWidth;
    const uint32_t ty = (height + kSmaaTileHeight - 1u) / kSmaaTileHeight;
    return {tx, ty, tx * ty};
}

enum class UiSmaaState : uint8_t {
    Uninitialized = 0,
    Ready = 1,
    StoodDown = 2,
};

// Pure lifecycle state machine for per-size SMAA resource management.
// Guarantees fail-open stand-down on allocation failure without per-frame retry storms,
// and resets cleanly whenever the target resolution changes or shutdown() is called.
class UiSmaaLifecycle {
public:
    UiSmaaState state() const noexcept { return state_; }
    uint32_t width() const noexcept { return width_; }
    uint32_t height() const noexcept { return height_; }

    bool shouldAttemptAllocate(uint32_t width, uint32_t height) const noexcept {
        if (width == 0u || height == 0u) {
            return false;
        }
        if (width != width_ || height != height_) {
            return true;
        }
        return state_ == UiSmaaState::Uninitialized;
    }

    bool isReadyFor(uint32_t width, uint32_t height) const noexcept {
        return state_ == UiSmaaState::Ready && width != 0u && height != 0u &&
               width_ == width && height_ == height;
    }

    void onResize(uint32_t width, uint32_t height) noexcept {
        if (width == width_ && height == height_) {
            return;
        }
        width_ = width;
        height_ = height;
        state_ = UiSmaaState::Uninitialized;
    }

    void markReady(uint32_t width, uint32_t height) noexcept {
        width_ = width;
        height_ = height;
        state_ = (width != 0u && height != 0u) ? UiSmaaState::Ready : UiSmaaState::Uninitialized;
    }

    void markStoodDown(uint32_t width, uint32_t height) noexcept {
        width_ = width;
        height_ = height;
        state_ = UiSmaaState::StoodDown;
    }

    void reset() noexcept {
        state_ = UiSmaaState::Uninitialized;
        width_ = 0u;
        height_ = 0u;
    }

private:
    UiSmaaState state_ = UiSmaaState::Uninitialized;
    uint32_t width_ = 0u;
    uint32_t height_ = 0u;
};

// Embedded HLSL compute shaders for HUD SMAA 1x with 32x8 tile culling.
// Written cleanly for both fxc (Windows) and vkd3d-shader (Linux/Proton).
inline constexpr char kUiSmaaEdgesCsHlsl[] = R"hlsl(
Texture2D<float4>        tColor        : register(t0);
RWTexture2D<float2>      uEdges        : register(u0);
RWTexture2D<float4>      uOut          : register(u1);
RWStructuredBuffer<uint> uActiveTiles  : register(u2);
RWBuffer<uint>           uIndirectArgs : register(u3);

cbuffer SmaaParams : register(b0) {
    uint2  texSize;
    float2 rcpTexSize;
    float  edgeThreshold;
    uint   maxSearchSteps;
    uint   tilesX;
    uint   pad0;
};

groupshared uint gsTileHasEdge;

float colorMaxDelta(float3 a, float3 b) {
    float3 d = abs(a - b);
    return max(d.r, max(d.g, d.b));
}

[numthreads(32, 8, 1)]
void cs_smaa_edges(uint3 id : SV_DispatchThreadID, uint3 gtid : SV_GroupThreadID, uint3 gid : SV_GroupID, uint gi : SV_GroupIndex) {
    if (gi == 0u) {
        gsTileHasEdge = 0u;
    }
    GroupMemoryBarrierWithGroupSync();

    if (id.x < texSize.x && id.y < texSize.y) {
        int2 p = int2(id.xy);
        int2 hi = int2(texSize) - int2(1, 1);

        float4 center = tColor.Load(int3(p, 0));
        uOut[id.xy] = center;

        float3 cC = center.rgb;
        float3 cL = tColor.Load(int3(max(p.x - 1, 0), p.y, 0)).rgb;
        float3 cT = tColor.Load(int3(p.x, max(p.y - 1, 0), 0)).rgb;

        float deltaL = colorMaxDelta(cC, cL);
        float deltaT = colorMaxDelta(cC, cT);

        float2 edges = step(edgeThreshold, float2(deltaL, deltaT));
        if (edges.x > 0.0 || edges.y > 0.0) {
            float3 cR  = tColor.Load(int3(min(p.x + 1, hi.x), p.y, 0)).rgb;
            float3 cB  = tColor.Load(int3(p.x, min(p.y + 1, hi.y), 0)).rgb;
            float3 cLL = tColor.Load(int3(max(p.x - 2, 0), p.y, 0)).rgb;
            float3 cTT = tColor.Load(int3(p.x, max(p.y - 2, 0), 0)).rgb;

            float deltaR  = colorMaxDelta(cC, cR);
            float deltaB  = colorMaxDelta(cC, cB);
            float deltaLL = colorMaxDelta(cL, cLL);
            float deltaTT = colorMaxDelta(cT, cTT);

            float maxDelta = max(max(deltaL, deltaT), max(max(deltaR, deltaB), max(deltaLL, deltaTT)));
            edges *= step(maxDelta, 2.0 * float2(deltaL, deltaT));
        }

        uEdges[id.xy] = edges;

        bool tileActive = (edges.x > 0.0 || edges.y > 0.0);
        // Include 1-pixel right/bottom tile border when the adjacent neighbor in the next tile
        // has a contrasting edge so neighborhood blending never misses tile boundaries.
        if (!tileActive && gtid.x == 31u && (id.x + 1u) < texSize.x) {
            float3 cR = tColor.Load(int3(p.x + 1, p.y, 0)).rgb;
            if (colorMaxDelta(cC, cR) >= edgeThreshold) {
                tileActive = true;
            }
        }
        if (!tileActive && gtid.y == 7u && (id.y + 1u) < texSize.y) {
            float3 cB = tColor.Load(int3(p.x, p.y + 1, 0)).rgb;
            if (colorMaxDelta(cC, cB) >= edgeThreshold) {
                tileActive = true;
            }
        }
        if (tileActive) {
            InterlockedOr(gsTileHasEdge, 1u);
        }
    }

    GroupMemoryBarrierWithGroupSync();

    if (gi == 0u && gsTileHasEdge != 0u) {
        uint slot = 0u;
        InterlockedAdd(uIndirectArgs[0], 1u, slot);
        uActiveTiles[slot] = ((gid.y & 0xFFFFu) << 16u) | (gid.x & 0xFFFFu);
    }
}
)hlsl";

inline constexpr char kUiSmaaWeightsCsHlsl[] = R"hlsl(
Texture2D<float2>      tEdges       : register(t0);
StructuredBuffer<uint> tActiveTiles : register(t1);
RWTexture2D<float4>    uWeights     : register(u0);

cbuffer SmaaParams : register(b0) {
    uint2  texSize;
    float2 rcpTexSize;
    float  edgeThreshold;
    uint   maxSearchSteps;
    uint   tilesX;
    uint   pad0;
};

float loadEdgeR(int2 p, int2 hi) {
    if (p.x < 0 || p.y < 0 || p.x > hi.x || p.y > hi.y) return 0.0;
    return tEdges.Load(int3(p, 0)).r;
}

float loadEdgeG(int2 p, int2 hi) {
    if (p.x < 0 || p.y < 0 || p.x > hi.x || p.y > hi.y) return 0.0;
    return tEdges.Load(int3(p, 0)).g;
}

// Analytic SMAA 1x trapezoidal coverage area for a single pixel along a detected edge segment.
// Returns float2(negSideWeight, posSideWeight) in [0, 0.5].
float2 computeSmaaArea(float distA, float distB, float endNegA, float endPosA, float endNegB, float endPosB) {
    float segLen = distA + distB + 1.0;
    float offA = (endNegA > 0.5 && endPosA <= 0.5) ? 0.5 : ((endPosA > 0.5 && endNegA <= 0.5) ? -0.5 : 0.0);
    float offB = (endNegB > 0.5 && endPosB <= 0.5) ? 0.5 : ((endPosB > 0.5 && endNegB <= 0.5) ? -0.5 : 0.0);

    float t0 = distA / segLen;
    float t1 = (distA + 1.0) / segLen;
    float y0 = lerp(offA, offB, t0);
    float y1 = lerp(offA, offB, t1);

    float areaNeg = 0.0;
    float areaPos = 0.0;
    if (y0 >= 0.0 && y1 >= 0.0) {
        areaNeg = 0.5 * (y0 + y1);
    } else if (y0 <= 0.0 && y1 <= 0.0) {
        areaPos = -0.5 * (y0 + y1);
    } else {
        float denom = max(abs(y0) + abs(y1), 1e-6);
        float s = abs(y0) / denom;
        if (y0 > 0.0) {
            areaNeg = 0.5 * y0 * s;
            areaPos = 0.5 * (-y1) * (1.0 - s);
        } else {
            areaPos = 0.5 * (-y0) * s;
            areaNeg = 0.5 * y1 * (1.0 - s);
        }
    }
    return saturate(float2(areaNeg, areaPos));
}

[numthreads(32, 8, 1)]
void cs_smaa_weights(uint3 gtid : SV_GroupThreadID, uint3 gid : SV_GroupID) {
    uint packedTile = tActiveTiles[gid.x];
    uint2 tileCoord = uint2(packedTile & 0xFFFFu, packedTile >> 16u);
    uint2 pix = tileCoord * uint2(32u, 8u) + gtid.xy;
    if (pix.x >= texSize.x || pix.y >= texSize.y) return;

    int2 p = int2(pix);
    int2 hi = int2(texSize) - int2(1, 1);
    float2 e = tEdges.Load(int3(p, 0));
    float4 weights = float4(0.0, 0.0, 0.0, 0.0);

    // Horizontal edge (top border of pixel p): search left and right.
    if (e.g > 0.5) {
        uint steps = max(maxSearchSteps, 1u);
        uint distL = 0u;
        [loop]
        for (uint i = 1u; i <= steps; ++i) {
            if (loadEdgeG(int2(p.x - int(i), p.y), hi) <= 0.5) break;
            distL = i;
        }
        uint distR = 0u;
        [loop]
        for (uint j = 1u; j <= steps; ++j) {
            if (loadEdgeG(int2(p.x + int(j), p.y), hi) <= 0.5) break;
            distR = j;
        }

        int leftX = p.x - int(distL);
        int rightX = p.x + int(distR) + 1;
        float eLeftTop    = loadEdgeR(int2(leftX, p.y - 1), hi);
        float eLeftBot    = loadEdgeR(int2(leftX, p.y), hi);
        float eRightTop   = loadEdgeR(int2(rightX, p.y - 1), hi);
        float eRightBot   = loadEdgeR(int2(rightX, p.y), hi);

        // Preserve sharp 90-degree HUD box corners and text stems: if the crossing
        // perpendicular edge continues past 1 pixel, suppress rounding on that end.
        if (eLeftTop  > 0.5 && loadEdgeR(int2(leftX,  p.y - 2), hi) > 0.5) eLeftTop  = 0.0;
        if (eLeftBot  > 0.5 && loadEdgeR(int2(leftX,  p.y + 1), hi) > 0.5) eLeftBot  = 0.0;
        if (eRightTop > 0.5 && loadEdgeR(int2(rightX, p.y - 2), hi) > 0.5) eRightTop = 0.0;
        if (eRightBot > 0.5 && loadEdgeR(int2(rightX, p.y + 1), hi) > 0.5) eRightBot = 0.0;

        weights.rg = computeSmaaArea(float(distL), float(distR), eLeftTop, eLeftBot, eRightTop, eRightBot);
    }

    // Vertical edge (left border of pixel p): search up and down.
    if (e.r > 0.5) {
        uint steps = max(maxSearchSteps, 1u);
        uint distU = 0u;
        [loop]
        for (uint i = 1u; i <= steps; ++i) {
            if (loadEdgeR(int2(p.x, p.y - int(i)), hi) <= 0.5) break;
            distU = i;
        }
        uint distD = 0u;
        [loop]
        for (uint j = 1u; j <= steps; ++j) {
            if (loadEdgeR(int2(p.x, p.y + int(j)), hi) <= 0.5) break;
            distD = j;
        }

        int topY = p.y - int(distU);
        int botY = p.y + int(distD) + 1;
        float eTopLeft  = loadEdgeG(int2(p.x - 1, topY), hi);
        float eTopRight = loadEdgeG(int2(p.x, topY), hi);
        float eBotLeft  = loadEdgeG(int2(p.x - 1, botY), hi);
        float eBotRight = loadEdgeG(int2(p.x, botY), hi);

        // Preserve sharp 90-degree HUD box corners and text stems.
        if (eTopLeft  > 0.5 && loadEdgeG(int2(p.x - 2, topY), hi) > 0.5) eTopLeft  = 0.0;
        if (eTopRight > 0.5 && loadEdgeG(int2(p.x + 1, topY), hi) > 0.5) eTopRight = 0.0;
        if (eBotLeft  > 0.5 && loadEdgeG(int2(p.x - 2, botY), hi) > 0.5) eBotLeft  = 0.0;
        if (eBotRight > 0.5 && loadEdgeG(int2(p.x + 1, botY), hi) > 0.5) eBotRight = 0.0;

        weights.ba = computeSmaaArea(float(distU), float(distD), eTopLeft, eTopRight, eBotLeft, eBotRight);
    }

    uWeights[pix] = weights;
}
)hlsl";

inline constexpr char kUiSmaaBlendCsHlsl[] = R"hlsl(
Texture2D<float4>      tColor       : register(t0);
Texture2D<float2>      tEdges       : register(t1);
Texture2D<float4>      tWeights     : register(t2);
StructuredBuffer<uint> tActiveTiles : register(t3);
RWTexture2D<float4>    uOut         : register(u0);

cbuffer SmaaParams : register(b0) {
    uint2  texSize;
    float2 rcpTexSize;
    float  edgeThreshold;
    uint   maxSearchSteps;
    uint   tilesX;
    uint   pad0;
};

[numthreads(32, 8, 1)]
void cs_smaa_blend(uint3 gtid : SV_GroupThreadID, uint3 gid : SV_GroupID) {
    uint packedTile = tActiveTiles[gid.x];
    uint2 tileCoord = uint2(packedTile & 0xFFFFu, packedTile >> 16u);
    uint2 pix = tileCoord * uint2(32u, 8u) + gtid.xy;
    if (pix.x >= texSize.x || pix.y >= texSize.y) return;

    int2 p = int2(pix);
    int2 hi = int2(texSize) - int2(1, 1);
    int2 pR = min(p + int2(1, 0), hi);
    int2 pB = min(p + int2(0, 1), hi);

    float4 wC = tWeights.Load(int3(p, 0));
    // weights.rg = (areaNeg [top pixel p-(0,1)], areaPos [bottom pixel p]) for horizontal edge at top of p.
    // weights.ba = (areaNeg [left pixel p-(1,0)], areaPos [right pixel p]) for vertical edge at left of p.
    float wRight  = ((pix.x + 1u) < texSize.x && tEdges.Load(int3(pR, 0)).r > 0.5) ? tWeights.Load(int3(pR, 0)).b : 0.0;
    float wBottom = ((pix.y + 1u) < texSize.y && tEdges.Load(int3(pB, 0)).g > 0.5) ? tWeights.Load(int3(pB, 0)).r : 0.0;

    // a = (right, bottom, left, top)
    float4 a = float4(wRight, wBottom, wC.a, wC.g);
    if (dot(a, float4(1.0, 1.0, 1.0, 1.0)) < 1e-5) {
        return;
    }

    bool horiz = max(a.x, a.z) > max(a.y, a.w);
    float4 cC = tColor.Load(int3(p, 0));
    float4 result = cC;

    if (horiz) {
        float wSum = max(a.x + a.z, 1e-5);
        float4 cR = tColor.Load(int3(pR, 0));
        float4 cL = tColor.Load(int3(max(p - int2(1, 0), int2(0, 0)), 0));
        result = (a.x * lerp(cC, cR, a.x) + a.z * lerp(cC, cL, a.z)) / wSum;
    } else {
        float wSum = max(a.y + a.w, 1e-5);
        float4 cB = tColor.Load(int3(pB, 0));
        float4 cT = tColor.Load(int3(max(p - int2(0, 1), int2(0, 0)), 0));
        result = (a.y * lerp(cC, cB, a.y) + a.w * lerp(cC, cT, a.w)) / wSum;
    }

    uOut[pix] = result;
}
)hlsl";

#ifdef _WIN32

class UiSmaaPass {
public:
    bool initialize(ID3D11Device* device);
    void resize(uint32_t width, uint32_t height);
    void shutdown();

    // Executes compute SMAA 1x on inputSrv (tonemapped HUD LDR layer).
    // Returns true if outputSrv() holds a valid anti-aliased frame; false on fail-open stand-down.
    bool execute(ID3D11DeviceContext* context,
                 ID3D11ShaderResourceView* inputSrv,
                 uint32_t width,
                 uint32_t height);

    ID3D11ShaderResourceView* outputSrv() const { return outputSrv_.Get(); }
    UiSmaaState state() const noexcept { return lifecycle_.state(); }

private:
    bool ensureResources(uint32_t width, uint32_t height);
    void releaseSizeResources();

    Microsoft::WRL::ComPtr<ID3D11Device> device_;
    Microsoft::WRL::ComPtr<ID3D11ComputeShader> edgesCs_;
    Microsoft::WRL::ComPtr<ID3D11ComputeShader> weightsCs_;
    Microsoft::WRL::ComPtr<ID3D11ComputeShader> blendCs_;
    Microsoft::WRL::ComPtr<ID3D11Buffer> paramsCb_;

    Microsoft::WRL::ComPtr<ID3D11Texture2D> edgesTex_;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> edgesSrv_;
    Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> edgesUav_;

    Microsoft::WRL::ComPtr<ID3D11Texture2D> weightsTex_;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> weightsSrv_;
    Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> weightsUav_;

    Microsoft::WRL::ComPtr<ID3D11Texture2D> outputTex_;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> outputSrv_;
    Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> outputUav_;

    Microsoft::WRL::ComPtr<ID3D11Buffer> activeTilesBuf_;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> activeTilesSrv_;
    Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> activeTilesUav_;

    Microsoft::WRL::ComPtr<ID3D11Buffer> indirectArgsBuf_;
    Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> indirectArgsUav_;

    UiSmaaLifecycle lifecycle_{};
    bool shadersCompiled_ = false;
    bool shaderInitFailed_ = false;
};

#endif // _WIN32

} // namespace edpe
