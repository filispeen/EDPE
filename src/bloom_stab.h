#pragma once

namespace edpe {

// Skip temporal bloom accumulation when projection jitter is inactive or on
// loading-screen spinning hologram frames where the camera is static.
inline constexpr bool shouldStabilizeBloomForTonemap(bool jitterActive,
                                                     bool isLoadingHologramFrame) noexcept {
    return jitterActive && !isLoadingHologramFrame;
}

inline constexpr char kBloomStabilizeCsHlsl[] = R"hlsl(
Texture2DArray<float3> tBloomRing : register(t0);
RWTexture2D<float4> uOutBloom : register(u0);

cbuffer BloomStabParams : register(b0) {
    uint2 texSize;
    uint writeSlice;
    uint sampleCount;
};

[numthreads(16, 16, 1)]
void cs_main(uint3 tid : SV_DispatchThreadID) {
    if (tid.x >= texSize.x || tid.y >= texSize.y) return;
    int2 p = int2(tid.xy);
    int2 maxP = max(int2(texSize) - 1, int2(0, 0));
    uint count = max(sampleCount, 1u);
    float3 curr = max(tBloomRing.Load(int4(p, int(writeSlice), 0)), 0.0.xxx);
    if (count <= 1u) {
        uOutBloom[p] = float4(curr, 1.0);
        return;
    }

    float3 bMin = curr;
    float3 bMax = curr;
    [unroll]
    for (int dy = -1; dy <= 1; ++dy) {
        [unroll]
        for (int dx = -1; dx <= 1; ++dx) {
            if (dx == 0 && dy == 0) continue;
            int2 np = clamp(p + int2(dx, dy), int2(0, 0), maxP);
            float3 nc = max(tBloomRing.Load(int4(np, int(writeSlice), 0)), 0.0.xxx);
            bMin = min(bMin, nc);
            bMax = max(bMax, nc);
        }
    }
    if (max(bMax.r, max(bMax.g, bMax.b)) <= 1e-6) {
        uOutBloom[p] = float4(curr, 1.0);
        return;
    }

    float3 margin = 0.15 * (bMax - bMin) + 0.03 * bMax;
    float3 boxLo = max(bMin - margin, 0.0.xxx);
    float3 boxHi = bMax + margin;
    float  lumaEnv = max(dot(bMax, float3(0.299, 0.587, 0.114)), 1e-4);

    float3 accum = curr;
    float  wSum = 1.0;
    [loop]
    for (uint i = 1u; i < count; ++i) {
        uint slice = (writeSlice + 32u - i) & 31u;
        float3 h = max(tBloomRing.Load(int4(p, int(slice), 0)), 0.0.xxx);
        float3 hClamped = clamp(h, boxLo, boxHi);
        float3 diff = max(boxLo - h, 0.0.xxx) + max(h - boxHi, 0.0.xxx);
        float  diffLuma = dot(diff, float3(0.299, 0.587, 0.114));
        float  outRel = diffLuma / lumaEnv;
        float  w = 1.0 / (1.0 + 6.0 * outRel + 24.0 * outRel * outRel);
        accum += hClamped * w;
        wSum += w;
    }
    uOutBloom[p] = float4(accum / wSum, 1.0);
}
)hlsl";

} // namespace edpe
