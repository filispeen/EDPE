#pragma once

namespace edpe {

// Current-to-previous motion in render pixels, +Y downward, unjittered.
// Camera rows match CameraProjection; depth is reversed Z: depthB / viewZ.
// Compute shader [numthreads(8,8,1)] writes:
//   u0 OutMotion (R16G16_FLOAT): prev - cur in render pixels, +Y down, no jitter (fp16-safe)
//   u1 OutDepth  (R32_FLOAT):    canonical reversed-Z depth in world near-plane scale
//   u2 OutClass  (R8_UINT):      optional pixel class (when modeFlags bit 2 is set)
//   u3 OutReactive (R8_UNORM):   optional disocclusion/reactive mask (when modeFlags bit 9 is set)
inline constexpr char kMotionShader[] = R"(
// vkd3d-shader (Wine/Proton) lacks SM4 isfinite; NaN/Inf fail this compare. Works for scalars and vectors.
#define isfinite(x) (abs(x) <= 3.402823e38)
#ifndef EDPE_MOTION_HAS_WEAPON
#define EDPE_MOTION_HAS_WEAPON 1
#endif
#ifndef EDPE_MOTION_HAS_CELESTIAL
#define EDPE_MOTION_HAS_CELESTIAL 1
#endif
#ifndef EDPE_MOTION_GPU_CAMERAS
#define EDPE_MOTION_GPU_CAMERAS 0
#endif

static const uint kClassSky           = 0u;
static const uint kClassWorld         = 1u;
static const uint kClassCockpitStatic = 2u;
static const uint kClassDisoccluded   = 3u;
static const uint kClassWeapon        = 4u;
static const uint kClassCelestial     = 5u;
static const uint kClassOffscreenFG   = 6u;
static const uint kClassReset         = 7u;

static const uint kWeaponStencilBit   = 0x10u;
static const uint kCockpitStencilBit  = 0x80u;
static const float kFp16Max           = 65504.0;

#if EDPE_MOTION_HAS_CELESTIAL
struct CelestialRecord {
    float4 relRow0; // view-space [R_rel_0 | t_rel_x] cur -> prev
    float4 relRow1; // view-space [R_rel_1 | t_rel_y]
    float4 relRow2; // view-space [R_rel_2 | t_rel_z]
    float4 box;     // screen AABB [minX, minY, maxX, maxY] (render px)
    float4 span;    // x=depthMin, y=depthMax, z=rMinPx, w=rMaxPx
    float4 center;  // xy=screen center (px), z=valid (>0.5), w=isStation (>0.5 for StationMotion, 0 for Supercruise)
};
#endif

cbuffer Camera : register(b0) {
    float4 now0, now1, now2;
    float4 prev0, prev1, prev2; // prev0.x=translationStep, prev0.y=celestialDepthThresh, prev0.z=celestialCount, prev0.w=emissiveReactiveScale
    float4 scales;      // current X/Y, previous X/Y
    float4 info;        // depthB, width, height, flags (bit0=hasPrevDepth, bit2=writeClass, bit3=reset, bit4=hasWeapon, bit5=hasCelestial, bit6=clampCockpit, bit8=hasCockpitTiles, bit9=writeReactive, bit10=inSrv, bit11=hasEmissive, bit12=hasHoloMask, bit13=conservativeReactive)
    float4 jitterInfo;  // jitterX, jitterY, prevJitterX, prevJitterY (render pixels)
    float4 extraParams; // x = viewmodelNearScale (default 1.0), y = prevDepthB (<= 0 falls back to info.x), zw = (1/w, 1/h) or 0
};
#ifdef EDPE_FG_DILATE_PASS
Texture2D<float> fgDilateDepth : register(t0);
Texture2D<float2> fgDilateMotion : register(t1);
RWTexture2D<float2> OutFgMotion : register(u0);

#ifndef EDPE_NO_LDS
groupshared float gsFgDilateDepth[100];
#endif

[numthreads(8, 8, 1)]
void cs_fg_dilate_mvec(uint3 tid : SV_DispatchThreadID, uint3 gtid : SV_GroupThreadID, uint3 gid : SV_GroupID, uint gi : SV_GroupIndex) {
    int2 maxCoord = int2(max(int(info.y) - 1, 0), max(int(info.z) - 1, 0));
#ifndef EDPE_NO_LDS
    int2 tileOrigin = int2(gid.x * 8u, gid.y * 8u) - int2(1, 1);
    // Explicit 2-step LDS load avoids [unroll] on runtime SV_GroupIndex bounds (Issue #33).
    int2 lp0 = clamp(tileOrigin + int2(int(gi % 10u), int(gi / 10u)), int2(0, 0), maxCoord);
    gsFgDilateDepth[gi] = fgDilateDepth.Load(int3(lp0, 0));
    uint li1 = gi + 64u;
    if (li1 < 100u) {
        int2 lp1 = clamp(tileOrigin + int2(int(li1 % 10u), int(li1 / 10u)), int2(0, 0), maxCoord);
        gsFgDilateDepth[li1] = fgDilateDepth.Load(int3(lp1, 0));
    }
    GroupMemoryBarrierWithGroupSync();
#endif
    if (tid.x >= uint(info.y) || tid.y >= uint(info.z)) return;
    int2 pixCoord = int2(tid.xy);
#ifndef EDPE_NO_LDS
    int lx = int(gtid.x) + 1;
    int ly = int(gtid.y) + 1;
    float centerD = gsFgDilateDepth[ly * 10 + lx];
#else
    float centerD = fgDilateDepth.Load(int3(pixCoord, 0));
#endif
    float bestD = (isfinite(centerD) && centerD > 0.0 && centerD <= 1.0) ? centerD : 0.0;
    int2 bestCoord = pixCoord;
    [unroll]
    for (int dy = -1; dy <= 1; ++dy) {
        [unroll]
        for (int dx = -1; dx <= 1; ++dx) {
            if (dx == 0 && dy == 0) continue;
            int2 sc = clamp(pixCoord + int2(dx, dy), int2(0, 0), maxCoord);
#ifndef EDPE_NO_LDS
            float d = gsFgDilateDepth[(ly + dy) * 10 + (lx + dx)];
#else
            float d = fgDilateDepth.Load(int3(sc, 0));
#endif
            if (isfinite(d) && d > bestD && d <= 1.0) {
                bestD = d;
                bestCoord = sc;
            }
        }
    }
    float2 mv = fgDilateMotion.Load(int3(bestCoord, 0));
    mv = all(isfinite(mv)) ? clamp(mv, -kFp16Max, kFp16Max) : float2(0.0, 0.0);
    OutFgMotion[pixCoord] = mv;
}
#elif defined(EDPE_MOTION_DIAG_PASS)
Texture2D<float> diagSceneDepth : register(t0);
Texture2D<float> diagPrevDepth : register(t1);
Texture2D<float2> diagMotion : register(t2);
Texture2D<uint> diagClass : register(t3);
RWStructuredBuffer<float4> OutDiag : register(u0);

[numthreads(1, 1, 1)]
void cs_diag(uint3 tid : SV_DispatchThreadID) {
    int W = int(info.y);
    int H = int(info.z);
    int2 maxCoord = int2(max(W - 1, 0), max(H - 1, 0));
    int2 c = clamp(int2(W / 2, H / 2), int2(0, 0), maxCoord);
    int2 q = clamp(int2(W / 4, H / 4), int2(0, 0), maxCoord);

    float sd_c = diagSceneDepth.Load(int3(c, 0));
    float pd_c = diagPrevDepth.Load(int3(c, 0));
    float2 mv_c = diagMotion.Load(int3(c, 0));
    uint cl_c = diagClass.Load(int3(c, 0));

    float sd_q = diagSceneDepth.Load(int3(q, 0));
    float pd_q = diagPrevDepth.Load(int3(q, 0));
    float2 mv_q = diagMotion.Load(int3(q, 0));
    uint cl_q = diagClass.Load(int3(q, 0));

    OutDiag[0] = float4(sd_c, pd_c, mv_c.x, mv_c.y);
    OutDiag[1] = float4(float(cl_c), 0.0, 0.0, 0.0);
    OutDiag[2] = float4(sd_q, pd_q, mv_q.x, mv_q.y);
    OutDiag[3] = float4(float(cl_q), 0.0, 0.0, 0.0);
}
#else
Texture2D<float> sceneDepth : register(t0);
Texture2D<float> prevSceneDepth : register(t1);
Texture2D<float4> weaponMotion : register(t2);
Texture2D<uint2> sceneStencil : register(t3);
#if EDPE_MOTION_HAS_CELESTIAL
StructuredBuffer<CelestialRecord> celestialRecords : register(t4);
#endif

float cockpitSkinnedMaxZ() {
    return (((uint)info.w & 1024u) != 0u) ? 2.5 : 5.0;
}

// On-foot first-person weapon reach in worldNear-scaled depth units (depthB / rawDepth).
// Hip-fire uses weaponNear = 0.0675 m (extraParams.x = worldNear / weaponNear ~= 0.3704),
// mapping 1.62 m physical reach to zView = 0.60 m.
// ADS switches weaponNear == worldNear (extraParams.x = 1.0), so the same 1.62 m reach maps
// to zView = 1.62 m; clamping at 0.60 m truncated ADS rifle barrels/scopes/foregrips.
float onFootWeaponMaxZ() {
    float vmScale = clamp(extraParams.x, 0.05, 1.0);
    return clamp(1.62 * vmScale, 0.60, 1.65);
}

#ifdef EDPE_COCKPIT_TILE_PASS
RWTexture2D<float4> OutCockpitTiles : register(u0);
#ifdef EDPE_NO_LDS
[numthreads(1, 1, 1)]
void cs_cockpit_tiles(uint3 gid : SV_GroupID) {
    float maxCockpitMvPx = max(64.0, 0.06 * max(info.y, info.z));
    float maxCockpitMvSq = maxCockpitMvPx * maxCockpitMvPx;
    float outlierThresh = max(16.0, 0.015 * max(info.y, info.z));
    float near = info.x;
    float maxCockpitZ = cockpitSkinnedMaxZ();
    float minCockpitDepth = (near > 0.0) ? (near / maxCockpitZ) : 1e30;
    float3 accum1 = float3(0.0, 0.0, 0.0);
    uint2 baseCoord = gid.xy * 16u;
    uint w = uint(info.y);
    uint h = uint(info.z);
    // Store the 256-bit valid pixel mask in 8 scalar uint registers (2 rows of 16 px each).
    // Avoid uint validMask[8] with dynamic indexing, which FXC SM 5.0 spills to dcl_indexableTemp.
    uint m0 = 0u, m1 = 0u, m2 = 0u, m3 = 0u, m4 = 0u, m5 = 0u, m6 = 0u, m7 = 0u;
    [loop]
    for (uint pair = 0u; pair < 8u; ++pair) {
        uint dyBase = pair * 2u;
        if (baseCoord.y + dyBase >= h) break;
        uint pairMask = 0u;
        [loop]
        for (uint r = 0u; r < 2u; ++r) {
            uint py = baseCoord.y + dyBase + r;
            if (py >= h) break;
            uint rowShift = r * 16u;
            [loop]
            for (uint dx = 0u; dx < 16u; ++dx) {
                uint px = baseCoord.x + dx;
                if (px >= w) break;
                uint st = sceneStencil.Load(int3(px, py, 0)).g;
                if ((st & kCockpitStencilBit) != 0u) {
                    float4 nwm = weaponMotion.Load(int3(px, py, 0));
                    bool nValid = (nwm.w > 0.5 && all(isfinite(nwm.xy)) && dot(nwm.xy, nwm.xy) <= maxCockpitMvSq);
                    if (nValid) {
                        float nd = sceneDepth.Load(int3(px, py, 0));
                        nValid = (nd > minCockpitDepth && nd <= 1.0 && isfinite(nd));
                    }
                    if (nValid) {
                        accum1 += float3(nwm.xy, 1.0);
                        pairMask |= (1u << (rowShift + dx));
                    }
                }
            }
        }
        if (pair == 0u) m0 = pairMask;
        else if (pair == 1u) m1 = pairMask;
        else if (pair == 2u) m2 = pairMask;
        else if (pair == 3u) m3 = pairMask;
        else if (pair == 4u) m4 = pairMask;
        else if (pair == 5u) m5 = pairMask;
        else if (pair == 6u) m6 = pairMask;
        else m7 = pairMask;
    }
    float cnt1 = accum1.z;
    if (cnt1 < 0.5) {
        OutCockpitTiles[gid.xy] = float4(0.0, 0.0, 0.0, 0.0);
        return;
    }
    float2 tileAvg = accum1.xy / cnt1;
    float3 accum2 = float3(0.0, 0.0, 0.0);
    [loop]
    for (uint pair2 = 0u; pair2 < 8u; ++pair2) {
        uint mask = (pair2 == 0u) ? m0 :
                    (pair2 == 1u) ? m1 :
                    (pair2 == 2u) ? m2 :
                    (pair2 == 3u) ? m3 :
                    (pair2 == 4u) ? m4 :
                    (pair2 == 5u) ? m5 :
                    (pair2 == 6u) ? m6 : m7;
        uint dyBase = pair2 * 2u;
        [loop]
        while (mask != 0u) {
            uint bit = firstbitlow(mask);
            mask &= (mask - 1u);
            uint px = baseCoord.x + (bit & 15u);
            uint py = baseCoord.y + dyBase + (bit >> 4u);
            float4 nwm = weaponMotion.Load(int3(px, py, 0));
            if (length(nwm.xy - tileAvg) <= outlierThresh) {
                accum2 += float3(nwm.xy, 1.0);
            }
        }
    }
    float cnt2 = accum2.z;
    if (cnt2 > 0.5) {
        OutCockpitTiles[gid.xy] = float4(accum2.xy / cnt2, cnt2, 1.0);
    } else {
        OutCockpitTiles[gid.xy] = float4(0.0, 0.0, 0.0, 0.0);
    }
}
#else
groupshared float3 gsCockpitAccum[256];

[numthreads(16, 16, 1)]
void cs_cockpit_tiles(uint3 tid : SV_DispatchThreadID, uint3 gid : SV_GroupID, uint gi : SV_GroupIndex) {
    float maxCockpitMvPx = max(64.0, 0.06 * max(info.y, info.z));
    float maxCockpitMvSq = maxCockpitMvPx * maxCockpitMvPx;
    float outlierThresh = max(16.0, 0.015 * max(info.y, info.z));
    float near = info.x;
    float maxCockpitZ = cockpitSkinnedMaxZ();
    float minCockpitDepth = (near > 0.0) ? (near / maxCockpitZ) : 1e30;
    float3 val1 = float3(0.0, 0.0, 0.0);
    if (tid.x < uint(info.y) && tid.y < uint(info.z)) {
        uint st = sceneStencil.Load(int3(tid.xy, 0)).g;
        if ((st & kCockpitStencilBit) != 0u) {
            float4 nwm = weaponMotion.Load(int3(tid.xy, 0));
            bool nValid = (nwm.w > 0.5 && all(isfinite(nwm.xy)) && dot(nwm.xy, nwm.xy) <= maxCockpitMvSq);
            if (nValid) {
                float nd = sceneDepth.Load(int3(tid.xy, 0));
                nValid = (nd > minCockpitDepth && nd <= 1.0 && isfinite(nd));
            }
            if (nValid) {
                val1 = float3(nwm.xy, 1.0);
            }
        }
    }
    gsCockpitAccum[gi] = val1;
    GroupMemoryBarrierWithGroupSync();
    if (gi < 128u) gsCockpitAccum[gi] += gsCockpitAccum[gi + 128u];
    GroupMemoryBarrierWithGroupSync();
    if (gi < 64u) gsCockpitAccum[gi] += gsCockpitAccum[gi + 64u];
    GroupMemoryBarrierWithGroupSync();
    if (gi < 32u) gsCockpitAccum[gi] += gsCockpitAccum[gi + 32u];
    GroupMemoryBarrierWithGroupSync();
    if (gi < 16u) gsCockpitAccum[gi] += gsCockpitAccum[gi + 16u];
    GroupMemoryBarrierWithGroupSync();
    if (gi < 8u) gsCockpitAccum[gi] += gsCockpitAccum[gi + 8u];
    GroupMemoryBarrierWithGroupSync();
    if (gi < 4u) gsCockpitAccum[gi] += gsCockpitAccum[gi + 4u];
    GroupMemoryBarrierWithGroupSync();
    if (gi < 2u) gsCockpitAccum[gi] += gsCockpitAccum[gi + 2u];
    GroupMemoryBarrierWithGroupSync();
    if (gi < 1u) gsCockpitAccum[gi] += gsCockpitAccum[gi + 1u];
    GroupMemoryBarrierWithGroupSync();
    float3 pass1 = gsCockpitAccum[0];
    if (pass1.z < 0.5) {
        if (gi == 0u) {
            OutCockpitTiles[gid.xy] = float4(0.0, 0.0, 0.0, 0.0);
        }
        return;
    }
    float2 tileAvg = pass1.xy / pass1.z;
    GroupMemoryBarrierWithGroupSync();
    float3 val2 = (val1.z > 0.5 && length(val1.xy - tileAvg) <= outlierThresh)
        ? val1 : float3(0.0, 0.0, 0.0);
    gsCockpitAccum[gi] = val2;
    GroupMemoryBarrierWithGroupSync();
    if (gi < 128u) gsCockpitAccum[gi] += gsCockpitAccum[gi + 128u];
    GroupMemoryBarrierWithGroupSync();
    if (gi < 64u) gsCockpitAccum[gi] += gsCockpitAccum[gi + 64u];
    GroupMemoryBarrierWithGroupSync();
    if (gi < 32u) gsCockpitAccum[gi] += gsCockpitAccum[gi + 32u];
    GroupMemoryBarrierWithGroupSync();
    if (gi < 16u) gsCockpitAccum[gi] += gsCockpitAccum[gi + 16u];
    GroupMemoryBarrierWithGroupSync();
    if (gi < 8u) gsCockpitAccum[gi] += gsCockpitAccum[gi + 8u];
    GroupMemoryBarrierWithGroupSync();
    if (gi < 4u) gsCockpitAccum[gi] += gsCockpitAccum[gi + 4u];
    GroupMemoryBarrierWithGroupSync();
    if (gi < 2u) gsCockpitAccum[gi] += gsCockpitAccum[gi + 2u];
    GroupMemoryBarrierWithGroupSync();
    if (gi < 1u) gsCockpitAccum[gi] += gsCockpitAccum[gi + 1u];
    GroupMemoryBarrierWithGroupSync();
    if (gi == 0u) {
        float cnt2 = gsCockpitAccum[0].z;
        if (cnt2 > 0.5) {
            OutCockpitTiles[gid.xy] = float4(gsCockpitAccum[0].xy / cnt2, cnt2, 1.0);
        } else {
            OutCockpitTiles[gid.xy] = float4(0.0, 0.0, 0.0, 0.0);
        }
    }
}
#endif
)" R"(
#else
Texture2D<float4> cockpitTileTex : register(t5);
Texture2D<float3> emissiveTex : register(t6);
Texture2D<float4> holoMaskTex : register(t7);
SamplerState pointSampler : register(s0);

RWTexture2D<float2> OutMotion : register(u0);
RWTexture2D<float> OutDepth : register(u1);
RWTexture2D<uint> OutClass : register(u2);
RWTexture2D<unorm float> OutReactive : register(u3);
#if EDPE_MOTION_GPU_CAMERAS
cbuffer EliteNow : register(b1) { float4 currentWords[336]; };
cbuffer ElitePrevious : register(b2) { float4 previousWords[336]; };
#endif

struct MotionResult {
    float2 mv;
    float canonicalDepth;
    uint pixelClass;
    float reactive;
};

float2 sanitizeMotion(float2 mv) {
    return all(isfinite(mv)) ? clamp(mv, -kFp16Max, kFp16Max) : float2(0.0, 0.0);
}

bool tryPrevDepthTriangle(
    bool vAnchor, bool v1, bool v2, bool vOut,
    float dAnchor, float d1, float d2, float eOut,
    float u, float v, float expectedDepth, float tol, float maxGrad,
    inout float bestErr) {
    if (!vAnchor || !v1 || !v2) return false;
    if (u + v > 1.0) return false;
    if (vOut && eOut <= 4.0 * tol) return false;
    if (abs(d1 - dAnchor) > maxGrad || abs(d2 - dAnchor) > maxGrad) return false;
    float plane = dAnchor + (d1 - dAnchor) * u + (d2 - dAnchor) * v;
    float err = abs(plane - expectedDepth);
    if (err <= tol) {
        bestErr = min(bestErr, err);
        return true;
    }
    return false;
}

// Three-level history depth validation:
//   1. 2x2 GatherRed best-of-4 around (prevRasterPx - 0.5) with 1% relative tolerance.
//   2. 4-of-4 planar bilinear footprint when all 4 texels are in-bounds, finite, and in (0, 1]:
//      verifies planarity |d00 + d11 - d10 - d01| <= tol and |bilinear - expected| <= tol.
//   3. 3-of-4 silhouette-edge triangle plane when one corner is invalid or an obvious outlier
//      (|d_outlier - expected| > 4 * tol) and (f.x, f.y) lies inside the valid triangle.
bool prevDepthMatchesEx(float2 prevRasterPx, float expectedDepth, int2 maxCoord, out float outBestErr, out float outMaxPrevD) {
    outBestErr = 1e30;
    outMaxPrevD = 0.0;
    if (!(expectedDepth > 0.0) || !isfinite(expectedDepth)) return false;
    float2 raster = prevRasterPx - 0.5;
    int2 base = int2(floor(raster));
    float tol = max(1e-7, 0.01 * expectedDepth);

#ifdef EDPE_NO_GATHER
    int2 c00 = clamp(base, int2(0, 0), maxCoord);
    int2 c10 = clamp(base + int2(1, 0), int2(0, 0), maxCoord);
    int2 c01 = clamp(base + int2(0, 1), int2(0, 0), maxCoord);
    int2 c11 = clamp(base + int2(1, 1), int2(0, 0), maxCoord);
    float d00 = prevSceneDepth.Load(int3(c00, 0));
    float d10 = prevSceneDepth.Load(int3(c10, 0));
    float d01 = prevSceneDepth.Load(int3(c01, 0));
    float d11 = prevSceneDepth.Load(int3(c11, 0));
#else
    int2 clampedBase = clamp(base, int2(-1, -1), maxCoord);
    float2 invDim = (extraParams.z > 0.0) ? extraParams.zw : rcp(info.yz);
    float2 gatherUv = (float2(clampedBase) + 1.0) * invDim;
    float4 g = prevSceneDepth.GatherRed(pointSampler, gatherUv);
    float d00 = g.w;
    float d10 = g.z;
    float d01 = g.x;
    float d11 = g.y;
#endif
    bool v00 = (d00 > 0.0 && d00 <= 1.0 && isfinite(d00));
    bool v10 = (d10 > 0.0 && d10 <= 1.0 && isfinite(d10));
    bool v01 = (d01 > 0.0 && d01 <= 1.0 && isfinite(d01));
    bool v11 = (d11 > 0.0 && d11 <= 1.0 && isfinite(d11));

    float s00 = v00 ? d00 : 0.0;
    float s10 = v10 ? d10 : 0.0;
    float s01 = v01 ? d01 : 0.0;
    float s11 = v11 ? d11 : 0.0;
    outMaxPrevD = max(max(s00, s10), max(s01, s11));

    float e00 = v00 ? abs(d00 - expectedDepth) : 1e30;
    float e10 = v10 ? abs(d10 - expectedDepth) : 1e30;
    float e01 = v01 ? abs(d01 - expectedDepth) : 1e30;
    float e11 = v11 ? abs(d11 - expectedDepth) : 1e30;
    float best = min(min(e00, e10), min(e01, e11));
    outBestErr = best;
    if (best <= tol) return true;

    if (any(base < 0) || any(base >= maxCoord)) return false;
    float2 f = raster - float2(base);
    if (v00 && v10 && v01 && v11) {
        float bilinear = lerp(lerp(d00, d10, f.x), lerp(d01, d11, f.x), f.y);
        float biErr = abs(bilinear - expectedDepth);
        if (biErr <= tol && abs(d00 + d11 - d10 - d01) <= tol) {
            outBestErr = min(outBestErr, biErr);
            return true;
        }
    }

    float maxGrad = 25.0 * tol;
    if (tryPrevDepthTriangle(v00, v10, v01, v11, s00, s10, s01, e11, f.x, f.y, expectedDepth, tol, maxGrad, outBestErr)) return true;
    if (tryPrevDepthTriangle(v10, v00, v11, v01, s10, s00, s11, e01, 1.0 - f.x, f.y, expectedDepth, tol, maxGrad, outBestErr)) return true;
    if (tryPrevDepthTriangle(v01, v11, v00, v10, s01, s11, s00, e10, f.x, 1.0 - f.y, expectedDepth, tol, maxGrad, outBestErr)) return true;
    if (tryPrevDepthTriangle(v11, v01, v10, v00, s11, s01, s10, e00, 1.0 - f.x, 1.0 - f.y, expectedDepth, tol, maxGrad, outBestErr)) return true;
    return false;
}

bool prevDepthMatches(float2 prevRasterPx, float expectedDepth, int2 maxCoord, out float outBestErr) {
    float unusedMaxPrevD = 0.0;
    return prevDepthMatchesEx(prevRasterPx, expectedDepth, maxCoord, outBestErr, unusedMaxPrevD);
}

)" R"(
#if EDPE_MOTION_HAS_WEAPON
bool sampleCockpitNeighborMotion(int2 pixCoord, int2 maxCoord, out float2 outMv) {
    outMv = float2(0.0, 0.0);
    [branch]
    if ((int(info.w + 0.1) & 256) != 0) {
        int2 tileMax = int2(maxCoord.x >> 4, maxCoord.y >> 4);
        int2 tileCoord = clamp(pixCoord >> 4, int2(0, 0), tileMax);
        float4 centerTile = cockpitTileTex.Load(int3(tileCoord, 0));
        if (centerTile.w > 0.5) {
            outMv = centerTile.xy;
            return true;
        }
        static const int kTileRadii[5] = {1, 2, 4, 8, 16};
        static const int2 kDirs[8] = {
            int2(1, 0), int2(-1, 0), int2(0, 1), int2(0, -1),
            int2(1, 1), int2(-1, 1), int2(1, -1), int2(-1, -1)
        };
        [loop]
        for (int ri = 0; ri < 5; ++ri) {
            int r = kTileRadii[ri];
            float2 sum = float2(0.0, 0.0);
            float weightSum = 0.0;
            [unroll]
            for (int di = 0; di < 8; ++di) {
                int2 tc = clamp(tileCoord + kDirs[di] * r, int2(0, 0), tileMax);
                float4 t = cockpitTileTex.Load(int3(tc, 0));
                if (t.w > 0.5) {
                    sum += t.xy * t.z;
                    weightSum += t.z;
                }
            }
            if (weightSum > 0.5) {
                outMv = sum / weightSum;
                return true;
            }
        }
        return false;
    }

    float maxCockpitMvPx = max(64.0, 0.06 * max(info.y, info.z));
    float maxCockpitMvSq = maxCockpitMvPx * maxCockpitMvPx;
    float near = info.x;
    float maxCockpitZ = cockpitSkinnedMaxZ();
    float minCockpitDepth = (near > 0.0) ? (near / maxCockpitZ) : 1e30;
    static const int kRadii[5] = {8, 24, 64, 140, 260};
    static const int2 kDirs[8] = {
        int2(1, 0), int2(-1, 0), int2(0, 1), int2(0, -1),
        int2(1, 1), int2(-1, 1), int2(1, -1), int2(-1, -1)
    };
    [loop]
    for (int ri = 0; ri < 5; ++ri) {
        int r = kRadii[ri];
        float2 sum = float2(0.0, 0.0);
        int count = 0;
        [unroll]
        for (int di = 0; di < 8; ++di) {
            int2 sc = clamp(pixCoord + kDirs[di] * r, int2(0, 0), maxCoord);
            uint st = sceneStencil.Load(int3(sc, 0)).g;
            if ((st & kCockpitStencilBit) == 0u) continue;
            float4 nwm = weaponMotion.Load(int3(sc, 0));
            bool nValid = (nwm.w > 0.5 && all(isfinite(nwm.xy)) && dot(nwm.xy, nwm.xy) <= maxCockpitMvSq);
            if (nValid) {
                float nd = sceneDepth.Load(int3(sc, 0));
                nValid = (nd > minCockpitDepth && nd <= 1.0 && isfinite(nd));
            }
            if (nValid) {
                sum += nwm.xy;
                ++count;
            }
        }
        if (count > 0) {
            outMv = sum / float(count);
            return true;
        }
    }
    return false;
}

bool sampleWeaponNeighborMotion(int2 pixCoord, int2 maxCoord, float depthB, int numRings, out float2 outMv) {
    outMv = float2(0.0, 0.0);
    if (!(depthB > 0.0)) return false;
    float minWeaponDepth = depthB / onFootWeaponMaxZ();
    static const int kRadii[3] = {2, 6, 16};
    static const int2 kDirs[8] = {
        int2(1, 0), int2(-1, 0), int2(0, 1), int2(0, -1),
        int2(1, 1), int2(-1, 1), int2(1, -1), int2(-1, -1)
    };
    int maxRings = clamp(numRings, 1, 3);
    [loop]
    for (int ri = 0; ri < maxRings; ++ri) {
        int r = kRadii[ri];
        float2 sum = float2(0.0, 0.0);
        int count = 0;
        [unroll]
        for (int di = 0; di < 8; ++di) {
            int2 sc = clamp(pixCoord + kDirs[di] * r, int2(0, 0), maxCoord);
            uint st = sceneStencil.Load(int3(sc, 0)).g;
            if ((st & kCockpitStencilBit) != 0u) continue;
            float nd = sceneDepth.Load(int3(sc, 0));
            if (!(nd > minWeaponDepth && nd <= 1.0 && isfinite(nd))) continue;
            float4 wm = weaponMotion.Load(int3(sc, 0));
            if (wm.w > 0.5 && all(isfinite(wm.xy)) && dot(wm.xy, wm.xy) <= 90000.0) {
                sum += wm.xy;
                ++count;
            }
        }
        if (count > 0) {
            outMv = sum / float(count);
            return true;
        }
    }
    return false;
}

bool tryWeaponOverride(int2 pixCoord, float depth, float depthB, bool isReset, bool clampCockpit, uint stencil, out MotionResult outRes) {
    outRes.mv = float2(0.0, 0.0);
    outRes.canonicalDepth = 0.0;
    outRes.pixelClass = kClassWeapon;
    outRes.reactive = 0.0;
    uint masked = stencil & (kWeaponStencilBit | kCockpitStencilBit);
    if (clampCockpit ? (masked == 0u) : (masked != kWeaponStencilBit)) return false;
    float minWeaponDepth = (depthB > 0.0) ? (depthB / onFootWeaponMaxZ()) : 1e30;
    if (!clampCockpit) {
        if (!(depth > minWeaponDepth && depth <= 1.0 && isfinite(depth))) return false;
    }
    float4 wm = weaponMotion.Load(int3(pixCoord, 0));
    if (wm.w <= 0.5 || !all(isfinite(wm.xyz))) return false;
    float maxCockpitZ = cockpitSkinnedMaxZ();
    float minCockpitDepth = (depthB > 0.0) ? (depthB / maxCockpitZ) : 1e30;
    if (clampCockpit) {
        if (!(depth > minCockpitDepth && depth <= 1.0 && isfinite(depth))) {
            return false;
        }
    }
    float mv2 = dot(wm.xy, wm.xy);
    // Reject impossible single-frame jumps (>300 px) from swapped or mismatched draws.
    if (mv2 > 90000.0) return false;
    if (clampCockpit && (stencil & kCockpitStencilBit) != 0u) {
        float maxCockpitMvPx = max(64.0, 0.06 * max(info.y, info.z));
        float maxCockpitMvSq = maxCockpitMvPx * maxCockpitMvPx;
        if (mv2 > maxCockpitMvSq) return false;
        // For cockpit MVs > 6 px, verify consistency against nearby hull pixels.
        // Fast path: if any +-24px cockpit neighbor agrees within outlierThresh, accept immediately.
        // Slow path (isolated specks/slivers): compare against nearest cockpit hull.
        if (mv2 > 36.0) {
            float outlierThresh = max(16.0, 0.015 * max(info.y, info.z));
            float outlierThreshSq = outlierThresh * outlierThresh;
            int2 maxCoord = int2(info.y - 1.0, info.z - 1.0);
            static const int2 kProbe[4] = {int2(24, 0), int2(-24, 0), int2(0, 24), int2(0, -24)};
            bool localAgreed = false;
            [unroll]
            for (int i = 0; i < 4; ++i) {
                int2 sc = clamp(pixCoord + kProbe[i], int2(0, 0), maxCoord);
                if ((sceneStencil.Load(int3(sc, 0)).g & kCockpitStencilBit) == 0u) continue;
                float4 nwm = weaponMotion.Load(int3(sc, 0));
                bool nValid = (nwm.w > 0.5 && all(isfinite(nwm.xy)) && dot(nwm.xy, nwm.xy) <= maxCockpitMvSq);
                if (nValid) {
                    float nd = sceneDepth.Load(int3(sc, 0));
                    nValid = (nd > minCockpitDepth && nd <= 1.0 && isfinite(nd));
                }
                if (nValid) {
                    float2 diff = wm.xy - nwm.xy;
                    if (dot(diff, diff) <= outlierThreshSq) {
                        localAgreed = true;
                        break;
                    }
                }
            }
            if (!localAgreed) {
                float2 nAvg = float2(0.0, 0.0);
                if (sampleCockpitNeighborMotion(pixCoord, maxCoord, nAvg)) {
                    float2 diff = wm.xy - nAvg;
                    if (dot(diff, diff) > outlierThreshSq) {
                        return false;
                    }
                }
            }
        }
    } else if (!clampCockpit) {
        // On foot: heal isolated 1-2 px silhouette/depth-tie contour seams where an
        // overlapping mesh leaked a bogus MV against mutually consistent surrounding weapon MVs.
        int2 dims = int2(info.y, info.z);
        static const int2 kWeaponProbe[4] = {int2(6, 0), int2(-6, 0), int2(0, 6), int2(0, -6)};
        float2 nSamples[4];
        float2 nSum = float2(0.0, 0.0);
        int nCount = 0;
        [unroll]
        for (int i = 0; i < 4; ++i) {
            int2 sc = pixCoord + kWeaponProbe[i];
            if (sc.x < 0 || sc.x >= dims.x || sc.y < 0 || sc.y >= dims.y) continue;
            if ((sceneStencil.Load(int3(sc, 0)).g & (kWeaponStencilBit | kCockpitStencilBit)) != kWeaponStencilBit) continue;
            float nd = sceneDepth.Load(int3(sc, 0));
            if (!(nd > minWeaponDepth && nd <= 1.0 && isfinite(nd))) continue;
            float4 nwm = weaponMotion.Load(int3(sc, 0));
            if (nwm.w > 0.5 && all(isfinite(nwm.xyz)) && dot(nwm.xy, nwm.xy) <= 90000.0) {
                nSamples[nCount] = nwm.xy;
                nSum += nwm.xy;
                nCount++;
            }
        }
        if (nCount >= 3) {
            float2 nAvg = nSum / float(nCount);
            float maxDevSq = 0.0;
            [unroll]
            for (int j = 0; j < 4; ++j) {
                if (j < nCount) {
                    float2 d = nSamples[j] - nAvg;
                    maxDevSq = max(maxDevSq, dot(d, d));
                }
            }
            float2 dm = wm.xy - nAvg;
            if (maxDevSq <= 64.0 && dot(dm, dm) > 144.0) {
                wm.xy = nAvg;
            }
        }
    }
    outRes.mv = wm.xy;
    outRes.canonicalDepth = (wm.w < 1.5)
        ? wm.z
        : (clampCockpit ? depth : saturate(depth * extraParams.x));
    bool isStaticCockpit = clampCockpit && (dot(outRes.mv, outRes.mv) < 0.0025);
    outRes.pixelClass = isReset ? kClassReset : (isStaticCockpit ? kClassCockpitStatic : kClassWeapon);
    return true;
}
#endif

#if EDPE_MOTION_HAS_CELESTIAL
bool tryCelestialOverride(int2 pixCoord, float2 rawPixel, float depth, float3 view,
    float4 rel0, float4 rel1, float4 rel2, float4 prevProjHalf, float prevDepthB,
    uint celestialCount, bool hasPrevDepth, bool hasWeapon, bool isCockpitStencil, bool isReset, out MotionResult outRes) {
    outRes.mv = float2(0.0, 0.0);
    outRes.canonicalDepth = depth;
    outRes.pixelClass = kClassCelestial;
    outRes.reactive = 0.0;
    int2 maxCoord = int2(info.y - 1.0, info.z - 1.0);
    uint count = min(celestialCount, 16u);
    [loop]
    for (uint i = 0u; i < count; ++i) {
        CelestialRecord rec = celestialRecords[i];
        if (rec.center.z <= 0.5) continue;
        if (rawPixel.x < rec.box.x || rawPixel.x > rec.box.z ||
            rawPixel.y < rec.box.y || rawPixel.y > rec.box.w) continue;
        if (depth < rec.span.x || depth > rec.span.y) continue;
        float r = length(rawPixel - rec.center.xy);
        if (r < rec.span.z || r > rec.span.w) continue;

        float3 prior = float3(dot(rec.relRow0.xyz, view) + rec.relRow0.w,
                              dot(rec.relRow1.xyz, view) + rec.relRow1.w,
                              dot(rec.relRow2.xyz, view) + rec.relRow2.w);
        if (prior.z <= 0.0) continue;
        float2 priorPixel = prior.xy * rcp(prior.z) * prevProjHalf.xy + prevProjHalf.zw;
        float2 stationMv = priorPixel - rawPixel;

        // StationMotion records (rec.center.w > 0.5) never override cockpit stencil pixels,
        // validate against prevSceneDepth, and yield to independently moving NPC/ship motion
        // or static camera world reprojection unless StationMotion is strictly confirmed.
        // Rigid station-attached t33+t38 draws (e.g. rotating interior habitation windows) whose
        // per-vertex MV agrees with stationMv stay kClassCelestial.
        // Supercruise CelestialRecords (rec.center.w <= 0.5) keep exact legacy behavior.
        if (rec.center.w > 0.5) {
            if (isCockpitStencil) {
                continue;
            }
#if EDPE_MOTION_HAS_WEAPON
            if (hasWeapon) {
                float4 npcWm = weaponMotion.Load(int3(pixCoord, 0));
                if (npcWm.w > 1.5 && all(isfinite(npcWm.xy))) {
                    float2 npcStationDiff = npcWm.xy - stationMv;
                    if (npcWm.w > 2.5 || dot(npcStationDiff, npcStationDiff) > 2.25) {
                        continue;
                    }
                }
            }
#endif
            if (hasPrevDepth) {
                bool stationOffscreen = (priorPixel.x < 0.0 || priorPixel.x >= info.y ||
                                         priorPixel.y < 0.0 || priorPixel.y >= info.z);
                float stationExpectedPriorDepth = prevDepthB / prior.z;
                float stationErr = 1e30;
                float stationMaxPrevD = 0.0;
                bool stationMatches = false;
                if (!stationOffscreen) {
                    stationMatches = prevDepthMatchesEx(
                        priorPixel + jitterInfo.zw, stationExpectedPriorDepth, maxCoord,
                        stationErr, stationMaxPrevD);
                }

                float3 worldPrior = float3(dot(rel0.xyz, view) + rel0.w,
                                           dot(rel1.xyz, view) + rel1.w,
                                           dot(rel2.xyz, view) + rel2.w);
                bool worldMatches = false;
                float worldErr = 1e30;
                if (worldPrior.z > 0.0) {
                    float2 worldPriorPixel = worldPrior.xy * rcp(worldPrior.z) * prevProjHalf.xy + prevProjHalf.zw;
                    bool worldOffscreen = (worldPriorPixel.x < 0.0 || worldPriorPixel.x >= info.y ||
                                           worldPriorPixel.y < 0.0 || worldPriorPixel.y >= info.z);
                    if (!worldOffscreen) {
                        float worldExpectedPriorDepth = prevDepthB / worldPrior.z;
                        float worldMaxPrevD = 0.0;
                        worldMatches = prevDepthMatchesEx(
                            worldPriorPixel + jitterInfo.zw, worldExpectedPriorDepth, maxCoord,
                            worldErr, worldMaxPrevD);
                    }
                }

                // Require positive prevSceneDepth confirmation so disoccluded edges behind cockpit
                // struts (!stationMatches) never inherit StationMotion MVs. On flat rotating station
                // faces where depth varies slowly along the rotation tangent (stationErr ~= worldErr),
                // prefer the CPU-confirmed rigid station solver; yield to static world reprojection
                // only when worldMatches fits strictly tighter.
                float stationTieFloor = max(1e-7, stationExpectedPriorDepth * 0.002);
                if (!stationMatches ||
                    (worldMatches && stationErr > stationTieFloor && worldErr < stationErr * 0.5)) {
                    continue;
                }
            }
        }

        outRes.mv = stationMv;
        outRes.canonicalDepth = depth;
        outRes.pixelClass = isReset ? kClassReset : kClassCelestial;
        return true;
    }
    return false;
}
#endif

)" R"(
MotionResult classifyAndFinishWorld(int2 pixCoord, float2 pixelCenter, float2 rawPixel,
    float2 priorPixel, float depth, float expectedPriorDepth, float z,
    bool hasPrevDepth, bool isReset, bool clampCockpit, bool hasWeapon, bool inSrv,
    bool hasCockpitStencil, float curDepthInPrevScale) {
    MotionResult res;
    res.canonicalDepth = depth;
    res.reactive = 0.0;
    float2 worldMv = priorPixel - rawPixel;
    int2 maxCoord = int2(info.y - 1.0, info.z - 1.0);
    bool priorOffscreen = (priorPixel.x < 0.0 || priorPixel.x >= info.y ||
                           priorPixel.y < 0.0 || priorPixel.y >= info.z);

    uint cfModeFlags = (uint)info.w;
    bool needClassOrReactive = ((cfModeFlags & 516u) != 0u); // bit2=writeClass, bit9=writeReactive
    bool conservativeReactive = ((cfModeFlags & 8192u) != 0u); // bit13=closer-occluder-only reactive (DLSS)
    bool canClampDistance = inSrv ? (z < 3.5) : ((z < 10.0) || (z < 150.0 && !priorOffscreen));
    bool needWorldMatch = needClassOrReactive || (clampCockpit && canClampDistance);

    bool worldMatches = false;
    bool prevFootprintHasOccluder = false;
    float worldErr = 1e30;
    float worldMaxPrevD = 0.0;
    if (hasPrevDepth && !priorOffscreen && needWorldMatch) {
        float2 prevSamplePx = priorPixel + jitterInfo.zw;
        worldMatches = prevDepthMatchesEx(prevSamplePx, expectedPriorDepth, maxCoord, worldErr, worldMaxPrevD);
        if (needClassOrReactive && worldMatches && expectedPriorDepth > 0.0 && dot(worldMv, worldMv) >= 1.5625) {
            prevFootprintHasOccluder = (worldMaxPrevD > max(expectedPriorDepth * 1.35, 1e-5));
        }
    }

#if EDPE_MOTION_HAS_WEAPON
    // Per-vertex skinned NPC / tracked ship motion override from Stream-Output capture:
    //   - coverageTag == 3.0 (npcWm.w > 2.5): verified skinned character/NPC shader. Always
    //     accepts per-vertex skinned motion (including slow subpixel breathing/gesturing <= 0.25 px/f)
    //     so characters stay covered in Motion Class and never blur under temporal upscaling,
    //     while still preserving disocclusion on newly revealed stationary edges (!worldMatches)
    //     and off-screen FG policy, and rejecting swapped/bogus large jumps (> 1 px).
    //   - coverageTag == 2.0 (1.5 < npcWm.w <= 2.5): auto-detected t33+t38 or tracked ship.
    //     Uses a 0.05 px/f floor (relObjSq > 0.0025) so slow-moving uncataloged NPCs and ships
    //     receive per-vertex MVs while stationary static corridor props and parked ships stay
    //     kClassWorld / kClassDisoccluded.
    bool wmLoaded = false;
    float4 loadedWm = float4(0.0, 0.0, 0.0, 0.0);
    if (hasWeapon && ((cfModeFlags & 16384u) != 0u)) {
        loadedWm = weaponMotion.Load(int3(pixCoord, 0));
        wmLoaded = true;
        float4 npcWm = loadedWm;
        if (npcWm.w > 1.5 && all(isfinite(npcWm.xy))) {
            bool isKnownCharacter = (npcWm.w > 2.5);
            float2 relObjMv = npcWm.xy - worldMv;
            float maxNpcRelPx = max(32.0, 0.033 * info.z);
            float relObjSq = dot(relObjMv, relObjMv);
            bool allowSlowCharacter = isKnownCharacter && !priorOffscreen;
            float maxCockpitMvPx = max(64.0, 0.06 * max(info.y, info.z));
            bool isCoMovingShipHull = clampCockpit && !inSrv && canClampDistance &&
                !isKnownCharacter && (dot(npcWm.xy, npcWm.xy) <= maxCockpitMvPx * maxCockpitMvPx);
            bool relWithinLimit = (relObjSq <= maxNpcRelPx * maxNpcRelPx);
            if ((relObjSq > 0.0025 || allowSlowCharacter) && (relWithinLimit || isCoMovingShipHull)) {
                bool npcAccept = true;
                bool npcWorldMatches = worldMatches;
                float npcWorldErr = worldErr;
                if (hasPrevDepth && !priorOffscreen && relObjSq > 1.0) {
                    if (!needWorldMatch) {
                        float tmpMaxPrevD = 0.0;
                        npcWorldMatches = prevDepthMatchesEx(priorPixel + jitterInfo.zw, expectedPriorDepth, maxCoord, npcWorldErr, tmpMaxPrevD);
                    }
                    if (npcWorldMatches) {
                        float2 npcPrevPx = rawPixel + npcWm.xy + jitterInfo.zw;
                        if (npcPrevPx.x < 0.0 || npcPrevPx.x >= info.y ||
                            npcPrevPx.y < 0.0 || npcPrevPx.y >= info.z) {
                            npcAccept = false;
                        } else {
                            float npcErr = 1e30;
                            float npcMaxPrevD = 0.0;
                            bool npcMatches = prevDepthMatchesEx(npcPrevPx, expectedPriorDepth, maxCoord, npcErr, npcMaxPrevD);
                            float errSlack = max(1e-7, expectedPriorDepth * 0.005);
                            bool acceptByExpected = (npcMatches && npcErr <= npcWorldErr * 2.0 + errSlack);
                            bool acceptByShip = false;
                            if (clampCockpit && !isKnownCharacter) {
                                float shipDepthErr = 1e30;
                                float shipMaxPrevD = 0.0;
                                bool shipDepthMatches = prevDepthMatchesEx(npcPrevPx, curDepthInPrevScale, maxCoord, shipDepthErr, shipMaxPrevD);
                                float shipErrSlack = max(1e-7, curDepthInPrevScale * 0.005);
                                acceptByShip = (shipDepthMatches && shipDepthErr <= npcWorldErr * 2.0 + shipErrSlack);
                            }
                            if (!acceptByExpected && !acceptByShip) {
                                npcAccept = false;
                            }
                        }
                    }
                }
                if (npcAccept && !relWithinLimit) {
                    if (!hasPrevDepth) {
                        npcAccept = false;
                    } else {
                        float2 npcPrevPx = rawPixel + npcWm.xy + jitterInfo.zw;
                        if (npcPrevPx.x < 0.0 || npcPrevPx.x >= info.y ||
                            npcPrevPx.y < 0.0 || npcPrevPx.y >= info.z) {
                            npcAccept = false;
                        } else if (!npcWorldMatches) {
                            float shipDepthErr = 1e30;
                            float shipMaxPrevD = 0.0;
                            bool shipDepthMatches = prevDepthMatchesEx(npcPrevPx, curDepthInPrevScale, maxCoord, shipDepthErr, shipMaxPrevD);
                            if (!shipDepthMatches && hasCockpitStencil) {
                                float shipTol = max(1e-5, 0.025 * curDepthInPrevScale);
                                int2 scNpc = clamp(int2(floor(npcPrevPx)), 0, maxCoord);
                                [unroll]
                                for (int ry = -1; ry <= 1; ++ry) {
                                    [unroll]
                                    for (int rx = -1; rx <= 1; ++rx) {
                                        float pd = prevSceneDepth.Load(int3(clamp(scNpc + int2(rx, ry), int2(0, 0), maxCoord), 0));
                                        if (pd > 0.0 && pd <= 1.0 && isfinite(pd)) {
                                            shipDepthErr = min(shipDepthErr, abs(pd - curDepthInPrevScale));
                                        }
                                    }
                                }
                                shipDepthMatches = (shipDepthErr <= shipTol);
                            }
                            npcAccept = shipDepthMatches;
                        }
                    }
                }
                if (npcAccept) {
                    res.mv = npcWm.xy;
                    res.canonicalDepth = depth;
                    bool isStaticShipHull = isCoMovingShipHull && hasCockpitStencil && (dot(npcWm.xy, npcWm.xy) < 0.0025);
                    res.pixelClass = isReset ? kClassReset : (isStaticShipHull ? kClassCockpitStatic : kClassWeapon);
                    bool revealedBehindOccluder = isKnownCharacter && hasPrevDepth && !priorOffscreen &&
                        relObjSq <= 0.0025 && needWorldMatch && !worldMatches &&
                        (worldMaxPrevD > max(expectedPriorDepth * 1.35, 1e-5));
                    res.reactive = revealedBehindOccluder ? 1.0 : 0.0;
                    return res;
                }
            }
        }
    }
#endif

    // Depth-validated cockpit & exterior ship hull (z < 150m) vs. world geometry disambiguation.
    // - Inside cockpit (z < 1.5m), static depth match always wins so vertical struts moving
    //   parallel to themselves do not accidentally pass worldMatches and inherit bogus world MVs.
    // - On exterior ship hull / nose (1.5m <= z < 150m), clamp when world reprojection fails
    //   or when static depth matches strictly tighter than world reprojection.
    if (clampCockpit && isReset && z < (inSrv ? 3.5 : 10.0)) {
        res.mv = float2(0.0, 0.0);
        res.pixelClass = kClassReset;
        return res;
    }

)" R"(
    if (clampCockpit && canClampDistance && hasPrevDepth) {
#if EDPE_MOTION_HAS_WEAPON
        // Un-stenciled inner cockpit / ship cowl (z < innerCockpitZ) and exterior ship
        // hull/wings/nacelles (z < 150m): validate against prevSceneDepth using direct or
        // neighbor cockpit WeaponMotion MV.
        float innerCockpitZ = inSrv ? 1.5 : 2.2;
        if (hasWeapon) {
            float4 wm = wmLoaded ? loadedWm : weaponMotion.Load(int3(pixCoord, 0));
            if (wm.w > 0.5 && wm.w < 1.5 && all(isfinite(wm.xy))) {
                float maxCockpitMvPx = max(64.0, 0.06 * max(info.y, info.z));
                float2 wmRel = wm.xy - worldMv;
                bool wmDiffersFromWorld = (dot(wmRel, wmRel) > 0.0625);
                if (dot(wm.xy, wm.xy) <= maxCockpitMvPx * maxCockpitMvPx &&
                    (!worldMatches || z < innerCockpitZ || wmDiffersFromWorld)) {
                    float2 directPrevPx = rawPixel + wm.xy + jitterInfo.zw;
                    if (directPrevPx.x >= 0.0 && directPrevPx.x < info.y &&
                        directPrevPx.y >= 0.0 && directPrevPx.y < info.z) {
                        float directErr = 1e30;
                        bool directMatches = prevDepthMatches(directPrevPx, curDepthInPrevScale, maxCoord, directErr);
                        if (worldMatches && z >= innerCockpitZ) {
                            float directSlack = max(1e-7, curDepthInPrevScale * 0.005);
                            directMatches = directMatches && (directErr <= worldErr * 2.0 + directSlack);
                        } else if (!directMatches && !worldMatches && hasCockpitStencil) {
                            float directTol = max(1e-5, 0.025 * curDepthInPrevScale);
                            int2 scDirect = clamp(int2(floor(directPrevPx)), 0, maxCoord);
                            [unroll]
                            for (int ry = -1; ry <= 1; ++ry) {
                                [unroll]
                                for (int rx = -1; rx <= 1; ++rx) {
                                    float pd = prevSceneDepth.Load(int3(clamp(scDirect + int2(rx, ry), int2(0, 0), maxCoord), 0));
                                    if (pd > 0.0 && pd <= 1.0 && isfinite(pd)) {
                                        directErr = min(directErr, abs(pd - curDepthInPrevScale));
                                    }
                                }
                            }
                            directMatches = (directErr <= directTol);
                            if (!directMatches && wmDiffersFromWorld) {
                                float2 tileMv = float2(0.0, 0.0);
                                float outlierThresh = max(16.0, 0.015 * max(info.y, info.z));
                                if (sampleCockpitNeighborMotion(pixCoord, maxCoord, tileMv) &&
                                    length(wm.xy - tileMv) <= outlierThresh) {
                                    directMatches = true;
                                }
                            }
                        }
                        if (directMatches) {
                            res.mv = wm.xy;
                            res.pixelClass = isReset ? kClassReset : ((dot(wm.xy, wm.xy) < 0.0025) ? kClassCockpitStatic : kClassWeapon);
                            return res;
                        }
                    }
                }
            }
        }
        if (hasWeapon && (!worldMatches || z < innerCockpitZ)) {
            float2 shipMv = float2(0.0, 0.0);
            if (sampleCockpitNeighborMotion(pixCoord, maxCoord, shipMv)) {
                float2 shipPrevPx = rawPixel + shipMv + jitterInfo.zw;
                if (shipPrevPx.x >= 0.0 && shipPrevPx.x < info.y &&
                    shipPrevPx.y >= 0.0 && shipPrevPx.y < info.z) {
                    float shipErr = 1e30;
                    bool shipMatches = prevDepthMatches(shipPrevPx, curDepthInPrevScale, maxCoord, shipErr);
                    if (!shipMatches) {
                        int2 scShip = clamp(int2(floor(shipPrevPx)), 0, maxCoord);
                        float shipTol = max(1e-5, (hasCockpitStencil ? 0.04 : 0.025) * curDepthInPrevScale);
                        // Ring 1: 3x3 (-1..1)
                        {
#ifdef EDPE_NO_GATHER
                            [unroll]
                            for (int ry = -1; ry <= 1; ++ry) {
                                [unroll]
                                for (int rx = -1; rx <= 1; ++rx) {
                                    float pd = prevSceneDepth.Load(int3(clamp(scShip + int2(rx, ry), int2(0, 0), maxCoord), 0));
                                    if (pd > 0.0 && pd <= 1.0 && isfinite(pd)) {
                                        shipErr = min(shipErr, abs(pd - curDepthInPrevScale));
                                    }
                                }
                            }
#else
                            float2 invDim = (extraParams.z > 0.0) ? extraParams.zw : rcp(info.yz);
                            float2 gBase = float2(scShip);
                            float4 g0 = prevSceneDepth.GatherRed(pointSampler, gBase * invDim);
                            float4 g1 = prevSceneDepth.GatherRed(pointSampler, (gBase + float2(1.0, 0.0)) * invDim);
                            float4 g2 = prevSceneDepth.GatherRed(pointSampler, (gBase + float2(0.0, 1.0)) * invDim);
                            float4 g3 = prevSceneDepth.GatherRed(pointSampler, (gBase + float2(1.0, 1.0)) * invDim);
                            float4 e0 = (g0 > 0.0) ? ((g0 <= 1.0) ? (isfinite(g0) ? abs(g0 - curDepthInPrevScale) : 1e30) : 1e30) : 1e30;
                            float4 e1 = (g1 > 0.0) ? ((g1 <= 1.0) ? (isfinite(g1) ? abs(g1 - curDepthInPrevScale) : 1e30) : 1e30) : 1e30;
                            float4 e2 = (g2 > 0.0) ? ((g2 <= 1.0) ? (isfinite(g2) ? abs(g2 - curDepthInPrevScale) : 1e30) : 1e30) : 1e30;
                            float4 e3 = (g3 > 0.0) ? ((g3 <= 1.0) ? (isfinite(g3) ? abs(g3 - curDepthInPrevScale) : 1e30) : 1e30) : 1e30;
                            float4 em = min(min(e0, e1), min(e2, e3));
                            shipErr = min(shipErr, min(min(em.x, em.y), min(em.z, em.w)));
#endif
                        }
                        // Ring 2: 8 perimeter taps at radius 2
                        if (shipErr > shipTol) {
                            static const int2 kRing2[8] = {
                                int2(-2,  0), int2(2,  0), int2(0, -2), int2(0,  2),
                                int2(-2, -2), int2(2, -2), int2(-2, 2), int2(2,  2)
                            };
                            [unroll]
                            for (int r2 = 0; r2 < 8; ++r2) {
                                float pd = prevSceneDepth.Load(int3(clamp(scShip + kRing2[r2], int2(0, 0), maxCoord), 0));
                                if (pd > 0.0 && pd <= 1.0 && isfinite(pd)) {
                                    shipErr = min(shipErr, abs(pd - curDepthInPrevScale));
                                }
                            }
                        }
                        // Ring 3: 4 cardinal taps at radius 3 (capped <= 3 px to prevent station wall oscillation)
                        if (shipErr > shipTol) {
                            static const int2 kOuter[4] = {
                                int2(3, 0), int2(-3, 0), int2(0, 3), int2(0, -3)
                            };
                            [unroll]
                            for (int oi = 0; oi < 4; ++oi) {
                                float pd = prevSceneDepth.Load(int3(clamp(scShip + kOuter[oi], int2(0, 0), maxCoord), 0));
                                if (pd > 0.0 && pd <= 1.0 && isfinite(pd)) {
                                    shipErr = min(shipErr, abs(pd - curDepthInPrevScale));
                                }
                            }
                        }
                        shipMatches = (shipErr <= shipTol);
                    }
                    bool preferShip = !worldMatches || (z < innerCockpitZ);
                    if (shipMatches && preferShip) {
                        res.mv = shipMv;
                        res.pixelClass = isReset ? kClassReset : ((dot(shipMv, shipMv) < 0.0025) ? kClassCockpitStatic : kClassWeapon);
                        return res;
                    }
                }
            }
        }
#endif
        if (dot(worldMv, worldMv) > 0.0625) {
            int2 sc = clamp(int2(floor(rawPixel + jitterInfo.zw)), 0, maxCoord);
            // If a closer foreground occluder occupied this screen pixel in the previous frame,
            // this pixel is newly disoccluded background and must NEVER be classified as CockpitStatic.
            bool wasOccludedByCloser = false;
            if (z >= 1.5) {
                float pdCenter = prevSceneDepth.Load(int3(sc, 0));
                wasOccludedByCloser = (pdCenter > max(curDepthInPrevScale * 1.05, 1e-5));
            }
            float staticErr = 1e30;
            bool staticMatches = !wasOccludedByCloser &&
                prevDepthMatches(rawPixel + jitterInfo.zw, curDepthInPrevScale, maxCoord, staticErr);
            // Expand staticMatches across a 3x3 neighborhood inside the close cockpit (z < 1.5m)
            // or on cockpit-stenciled (0x80) hull edges; un-stenciled world pixels at z >= 1.5m
            // keep exact matching so moving foreground silhouettes never turn background into mv=(0,0).
            if (!staticMatches && !wasOccludedByCloser && (z < 1.5 || hasCockpitStencil)) {
                float staticTol = max(1e-5, (z < 1.5 ? 0.0175 : 0.025) * curDepthInPrevScale);
                {
#ifdef EDPE_NO_GATHER
                    [unroll]
                    for (int sy = -1; sy <= 1; ++sy) {
                        [unroll]
                        for (int sx = -1; sx <= 1; ++sx) {
                            float pd = prevSceneDepth.Load(int3(clamp(sc + int2(sx, sy), int2(0, 0), maxCoord), 0));
                            if (pd > 0.0 && pd <= 1.0 && isfinite(pd)) {
                                staticErr = min(staticErr, abs(pd - curDepthInPrevScale));
                            }
                        }
                    }
#else
                    float2 invDim = (extraParams.z > 0.0) ? extraParams.zw : rcp(info.yz);
                    float2 gBase = float2(sc);
                    float4 g0 = prevSceneDepth.GatherRed(pointSampler, gBase * invDim);
                    float4 g1 = prevSceneDepth.GatherRed(pointSampler, (gBase + float2(1.0, 0.0)) * invDim);
                    float4 g2 = prevSceneDepth.GatherRed(pointSampler, (gBase + float2(0.0, 1.0)) * invDim);
                    float4 g3 = prevSceneDepth.GatherRed(pointSampler, (gBase + float2(1.0, 1.0)) * invDim);
                    float4 e0 = (g0 > 0.0) ? ((g0 <= 1.0) ? (isfinite(g0) ? abs(g0 - curDepthInPrevScale) : 1e30) : 1e30) : 1e30;
                    float4 e1 = (g1 > 0.0) ? ((g1 <= 1.0) ? (isfinite(g1) ? abs(g1 - curDepthInPrevScale) : 1e30) : 1e30) : 1e30;
                    float4 e2 = (g2 > 0.0) ? ((g2 <= 1.0) ? (isfinite(g2) ? abs(g2 - curDepthInPrevScale) : 1e30) : 1e30) : 1e30;
                    float4 e3 = (g3 > 0.0) ? ((g3 <= 1.0) ? (isfinite(g3) ? abs(g3 - curDepthInPrevScale) : 1e30) : 1e30) : 1e30;
                    float4 em = min(min(e0, e1), min(e2, e3));
                    staticErr = min(staticErr, min(min(em.x, em.y), min(em.z, em.w)));
#endif
                }
                // Inside close cockpit (z < 1.5m), also check +-2px cardinal neighbors to survive
                // 1-2px cockpit jolt / head-sway at elevator start/stop without leaking world MVs.
                if (z < 1.5 && staticErr > staticTol) {
                    float dL = prevSceneDepth.Load(int3(clamp(sc + int2(-2, 0), 0, maxCoord), 0));
                    float dR = prevSceneDepth.Load(int3(clamp(sc + int2(2, 0), 0, maxCoord), 0));
                    float dU = prevSceneDepth.Load(int3(clamp(sc + int2(0, -2), 0, maxCoord), 0));
                    float dD = prevSceneDepth.Load(int3(clamp(sc + int2(0, 2), 0, maxCoord), 0));
                    if (dL > 0.0 && dL <= 1.0 && isfinite(dL)) staticErr = min(staticErr, abs(dL - curDepthInPrevScale));
                    if (dR > 0.0 && dR <= 1.0 && isfinite(dR)) staticErr = min(staticErr, abs(dR - curDepthInPrevScale));
                    if (dU > 0.0 && dU <= 1.0 && isfinite(dU)) staticErr = min(staticErr, abs(dU - curDepthInPrevScale));
                    if (dD > 0.0 && dD <= 1.0 && isfinite(dD)) staticErr = min(staticErr, abs(dD - curDepthInPrevScale));
                }
                staticMatches = (staticErr <= staticTol);
            }
            // Use depth-relative tie-breaker so exterior ship nose/hull (depth ~ 0.002-0.01) is not
            // penalized by a fixed 1e-6 offset while flat world planes (worldErr == 0) stay World.
            bool preferStatic = !worldMatches || (z < 1.5);
            if (staticMatches && preferStatic) {
                res.mv = float2(0.0, 0.0);
                res.pixelClass = isReset ? kClassReset : kClassCockpitStatic;
                return res;
            }
        }
    }

)" R"(
    // Preserve real physical off-screen motion vectors for newly-revealed edges (FG policy).
    res.mv = worldMv;
    if (!needClassOrReactive) {
        res.pixelClass = isReset ? kClassReset : kClassWorld;
        return res;
    }
    bool movingPx = dot(worldMv, worldMv) > 0.25;
    if (isReset) {
        res.pixelClass = kClassReset;
    } else if (priorOffscreen) {
        res.pixelClass = kClassOffscreenFG;
        if (hasPrevDepth && movingPx) {
            res.reactive = conservativeReactive ? 1.0 : 0.85;
        }
    } else if (hasPrevDepth && !worldMatches) {
        res.pixelClass = kClassDisoccluded;
        if (conservativeReactive) {
            // DLSS mode: only flag closer-occluder -> farther-surface disocclusions so
            // sub-pixel foreground cables/antennas (prevDepth < expectedPriorDepth) keep AA active.
            float closerThresh = movingPx
                ? max(expectedPriorDepth * 1.35, 1e-5)
                : max(expectedPriorDepth * 1.50, 5e-4);
            res.reactive = (worldMaxPrevD > closerThresh) ? 1.0 : 0.0;
        } else {
            // Grazing-angle distant floors and thin 2-3px rails routinely exceed prevDepthMatches's
            // strict 1% tolerance (2-6% depth gradient per pixel). Only flag TAA reactive reset on
            // genuine large depth jumps (>15% relative error) so distant thin geometry keeps AA active.
            float taaDisocclTol = max(1e-6, 0.15 * expectedPriorDepth);
            res.reactive = (worldErr > taaDisocclTol) ? 1.0 : 0.0;
        }
    } else {
        res.pixelClass = kClassWorld;
        if (prevFootprintHasOccluder) {
            res.reactive = 1.0;
        }
    }
    return res;
}

#if EDPE_MOTION_GPU_CAMERAS
MotionResult reproject(float2 pixelCenter, int2 pixCoord,
    float4 current0, float4 current1, float4 current2,
    float4 prior0, float4 prior1, float4 prior2,
    float4 projection, float depthB, bool clampCockpit) {
    MotionResult res;
    res.mv = float2(0.0, 0.0);
    res.canonicalDepth = 0.0;
    res.pixelClass = kClassSky;
    res.reactive = 0.0;

    if (info.y <= 0 || info.z <= 0 || projection.x <= 0 || projection.y <= 0) return res;
    float depth = sceneDepth.Load(int3(pixCoord, 0));
    res.canonicalDepth = depth;
    int modeFlags = int(info.w + 0.1);
    bool hasPrevDepth = (modeFlags & 1) != 0;
    bool isReset = (modeFlags & 8) != 0;
    bool hasWeapon = (modeFlags & 16) != 0;

#if EDPE_MOTION_HAS_WEAPON
    if (hasWeapon) {
        uint st = sceneStencil.Load(int3(pixCoord, 0)).g;
        MotionResult wmRes;
        if (tryWeaponOverride(pixCoord, depth, depthB, isReset, clampCockpit, st, wmRes)) return wmRes;
    }
#endif

    float2 rawPixel = pixelCenter - jitterInfo.xy;

    // 1. Skybox, distant stars, nebula, celestial background, and star bloom:
    float celestialDepthThresh = (depthB > 0.0) ? (depthB / 50000.0) : 1e-6;
    if (depth <= 0.0 || depth > 1.0 || depth < celestialDepthThresh) {
        float2 ndc = float2(2.0 * rawPixel.x / info.y - 1.0, 1.0 - 2.0 * rawPixel.y / info.z);
        float3 viewRay = float3(ndc.x / projection.x, ndc.y / projection.y, 1.0);
        float3 worldRay = float3(dot(current0.xyz, viewRay),
                                 dot(current1.xyz, viewRay),
                                 dot(current2.xyz, viewRay));
        float3 priorRay = float3(prior0.x * worldRay.x + prior1.x * worldRay.y + prior2.x * worldRay.z,
                                 prior0.y * worldRay.x + prior1.y * worldRay.y + prior2.y * worldRay.z,
                                 prior0.z * worldRay.x + prior1.z * worldRay.y + prior2.z * worldRay.z);
        res.pixelClass = isReset ? kClassReset : kClassSky;
        if (priorRay.z <= 0.0) return res;
        float2 priorNdc = projection.zw * priorRay.xy / priorRay.z;
        float2 priorPixel = float2((priorNdc.x + 1.0) * info.y * 0.5,
                                   (1.0 - priorNdc.y) * info.z * 0.5);
        res.mv = priorPixel - rawPixel;
        return res;
    }

    float z = depthB / depth;

    // 2. Static/world geometry camera-depth reprojection from the unjittered pixel coordinate:
    float2 ndc = float2(2.0 * rawPixel.x / info.y - 1.0, 1.0 - 2.0 * rawPixel.y / info.z);
    float3 view = float3(ndc.x * z / projection.x, ndc.y * z / projection.y, z);
    float3 world = float3(dot(current0.xyz, view) + current0.w,
                          dot(current1.xyz, view) + current1.w,
                          dot(current2.xyz, view) + current2.w);
    world -= float3(prior0.w, prior1.w, prior2.w);
    float3 prior = float3(prior0.x * world.x + prior1.x * world.y + prior2.x * world.z,
                          prior0.y * world.x + prior1.y * world.y + prior2.y * world.z,
                          prior0.z * world.x + prior1.z * world.y + prior2.z * world.z);
    res.pixelClass = isReset ? kClassReset : kClassWorld;
    if (prior.z <= 0.0) {
        if (clampCockpit && z < 10.0 && hasPrevDepth) {
            float se = 1e30;
            int2 mc = int2(info.y - 1.0, info.z - 1.0);
            if (prevDepthMatches(rawPixel + jitterInfo.zw, depth, mc, se)) {
                res.pixelClass = isReset ? kClassReset : kClassCockpitStatic;
            }
        }
        return res;
    }
    float2 priorNdc = projection.zw * prior.xy / prior.z;
    float2 priorPixel = float2((priorNdc.x + 1.0) * info.y * 0.5,
                               (1.0 - priorNdc.y) * info.z * 0.5);
    float expectedPriorDepth = depthB / prior.z;
    return classifyAndFinishWorld(pixCoord, pixelCenter, rawPixel, priorPixel,
        depth, expectedPriorDepth, z, hasPrevDepth, isReset, clampCockpit, hasWeapon, false,
        false, depth);
}
#endif

)" R"(
MotionResult reprojectRel(int2 pixCoord,
    float4 rel0, float4 rel1, float4 rel2,
    float celestialDepthThresh, uint celestialCount,
    float4 invProj, float4 prevProjHalf, float depthB, bool clampCockpit) {
    MotionResult res;
    res.mv = float2(0.0, 0.0);
    res.canonicalDepth = 0.0;
    res.pixelClass = kClassSky;
    res.reactive = 0.0;

    if (info.y <= 0 || info.z <= 0 || scales.x <= 0 || scales.y <= 0) return res;
    float depth = sceneDepth.Load(int3(pixCoord, 0));
    res.canonicalDepth = depth;
    int modeFlags = int(info.w + 0.1);
    bool hasPrevDepth = (modeFlags & 1) != 0;
    bool isReset = (modeFlags & 8) != 0;
    bool hasWeapon = (modeFlags & 16) != 0;
    bool hasCelestial = (modeFlags & 32) != 0;
    bool hasSceneStencil = (modeFlags & 128) != 0;
    bool inSrv = (modeFlags & 1024) != 0;
    bool hasHoloMask = (modeFlags & 4096) != 0;

    bool isSkyDepth = (depth <= 0.0 || depth > 1.0 || depth < celestialDepthThresh);
    float weaponMaxZ = onFootWeaponMaxZ();
    float minWeaponDepth = (depthB > 0.0) ? (depthB / weaponMaxZ) : 1e30;

    // 0. First-person weapon / viewmodel override (stencil 0x10 + valid WeaponMotion):
    uint st = 0u;
    bool stLoaded = false;
#if EDPE_MOTION_HAS_WEAPON
    [branch]
    if (hasWeapon) {
        if (!isSkyDepth && (clampCockpit || depth > minWeaponDepth)) {
            st = sceneStencil.Load(int3(pixCoord, 0)).g;
            stLoaded = true;
            MotionResult wmRes;
            if (tryWeaponOverride(pixCoord, depth, depthB, isReset, clampCockpit, st, wmRes)) return wmRes;
        }
    }
#endif

    // 0b. Exact Cobra Engine stencil masks:
    //   - In ship/SRV (clampCockpit): bit 0x80 covers cockpit, canopy, dashboard, wings, hull.
    //     During normal flight/elevator, static depth matches at rawPixel -> mv = (0, 0).
    //     During Headlook (free look inside cockpit), the cockpit rotates across the screen
    //     with zero ship-relative translation -> pure-rotation reprojection (rotMv) matches
    //     prevSceneDepth cleanly even while the ship is flying at high speed.
    //     During external Camera Suite translation, falls back to worldMv if worldMatches.
    //   - On foot (!clampCockpit): bit 0x10/0x80 or zView < onFootWeaponMaxZ() fallback when WeaponMotion
    //     did not cover the pixel.
    [branch]
    if (hasSceneStencil) {
        if (!isSkyDepth && (clampCockpit || depth > minWeaponDepth)) {
        if (!stLoaded) {
            st = sceneStencil.Load(int3(pixCoord, 0)).g;
        }
        float z0b = (depthB > 0.0 && isfinite(depth)) ? (depthB / depth) : 1e30;
        if (clampCockpit && (st & kCockpitStencilBit) != 0u && z0b < cockpitSkinnedMaxZ()) {
            float2 fillMv = float2(0.0, 0.0);
#if EDPE_MOTION_HAS_WEAPON
            int2 maxCoord = int2(info.y - 1.0, info.z - 1.0);
            bool filled = hasWeapon && sampleCockpitNeighborMotion(pixCoord, maxCoord, fillMv);
#else
            bool filled = false;
#endif
            res.mv = fillMv;
            res.canonicalDepth = depth;
            res.pixelClass = isReset ? kClassReset : ((filled && dot(fillMv, fillMv) >= 0.0025) ? kClassWeapon : kClassCockpitStatic);
            return res;
        }
        if (!clampCockpit) {
            // Cover both stencil-tagged weapon/arms (0x10 with 0x80 clear) and near-camera
            // un-stenciled weapon parts (muzzle tip / scope rim / glass) within first-person
            // reach (zView < onFootWeaponMaxZ(): 0.60m hip-fire, up to 1.62-1.65m ADS).
            // World characters (Flight Suit corpses, NPCs, faces inside visors) also carry
            // stencil bit 0x10 at world distances (zView >= onFootWeaponMaxZ()) and must fall through to
            // world camera-depth reprojection instead of clamping to (0, 0).
            if ((st & kCockpitStencilBit) == 0u && depth > minWeaponDepth) {
                int2 maxCoord = int2(info.y - 1.0, info.z - 1.0);
                bool hasWeaponStencil = (st & kWeaponStencilBit) != 0u;
                float2 fillMv = float2(0.0, 0.0);
                bool foundNeighbor = false;
#if EDPE_MOTION_HAS_WEAPON
                if (hasWeapon) {
                    foundNeighbor = sampleWeaponNeighborMotion(pixCoord, maxCoord, depthB, hasWeaponStencil ? 3 : 2, fillMv);
                }
#endif
                res.mv = fillMv;
                res.canonicalDepth = (hasWeaponStencil || foundNeighbor) ? saturate(depth * extraParams.x) : depth;
                res.pixelClass = isReset ? kClassReset : kClassWeapon;
                return res;
            }
        }
        }
    }

    // 0c. Cockpit 3D schematic holograms (Target & Own-Ship billboards, Pass 35) when Cockpit HUD
    //     Preservation is OFF: these quads write no depth or stencil, so over open space/world they
    //     otherwise inherit sky/world camera motion and jitter during ship movement/rotation.
    [branch]
    if (clampCockpit && hasHoloMask) {
        float4 hm = holoMaskTex.Load(int3(pixCoord, 0));
        if (max(max(hm.r, hm.g), max(hm.b, hm.a)) > 0.01) {
            float2 fillMv = float2(0.0, 0.0);
#if EDPE_MOTION_HAS_WEAPON
            int2 maxCoord = int2(info.y - 1.0, info.z - 1.0);
            bool filled = hasWeapon && sampleCockpitNeighborMotion(pixCoord, maxCoord, fillMv);
#else
            bool filled = false;
#endif
            res.mv = fillMv;
            float holoDepth = (depthB > 0.0) ? min(1.0, depthB / 0.85) : 0.03;
            res.canonicalDepth = max(depth, holoDepth);
            res.pixelClass = isReset ? kClassReset : ((filled && dot(fillMv, fillMv) >= 0.0025) ? kClassWeapon : kClassCockpitStatic);
            return res;
        }
    }

    float2 pixelCenter = float2(pixCoord) + 0.5;
    float2 rawPixel = pixelCenter - jitterInfo.xy;
    float2 ndc = rawPixel * invProj.xy + float2(-1.0, 1.0);

    // 1. Skybox, distant stars, nebula, celestial background, and star bloom:
    if (isSkyDepth) {
        float3 viewRay = float3(ndc * invProj.zw, 1.0);
        float3 priorRay = float3(dot(rel0.xyz, viewRay),
                                 dot(rel1.xyz, viewRay),
                                 dot(rel2.xyz, viewRay));
        res.pixelClass = isReset ? kClassReset : kClassSky;
        if (priorRay.z <= 0.0) return res;
        float2 priorPixel = priorRay.xy * rcp(priorRay.z) * prevProjHalf.xy + prevProjHalf.zw;
        res.mv = priorPixel - rawPixel;
        [branch]
        if (!isReset && (modeFlags & 512) != 0 && hasPrevDepth) {
        if (priorPixel.x >= 0.0 && priorPixel.x < info.y &&
            priorPixel.y >= 0.0 && priorPixel.y < info.z) {
            int2 maxCoord = int2(info.y - 1.0, info.z - 1.0);
            float2 prevSamplePx = priorPixel + jitterInfo.zw;
            int2 base = clamp(int2(floor(prevSamplePx - 0.5)), int2(-1, -1), maxCoord);
#ifdef EDPE_NO_GATHER
            float r00 = prevSceneDepth.Load(int3(clamp(base, int2(0, 0), maxCoord), 0));
            float r10 = prevSceneDepth.Load(int3(clamp(base + int2(1, 0), int2(0, 0), maxCoord), 0));
            float r01 = prevSceneDepth.Load(int3(clamp(base + int2(0, 1), int2(0, 0), maxCoord), 0));
            float r11 = prevSceneDepth.Load(int3(clamp(base + int2(1, 1), int2(0, 0), maxCoord), 0));
            float d00 = (r00 > 0.0 && r00 <= 1.0 && isfinite(r00)) ? r00 : 0.0;
            float d10 = (r10 > 0.0 && r10 <= 1.0 && isfinite(r10)) ? r10 : 0.0;
            float d01 = (r01 > 0.0 && r01 <= 1.0 && isfinite(r01)) ? r01 : 0.0;
            float d11 = (r11 > 0.0 && r11 <= 1.0 && isfinite(r11)) ? r11 : 0.0;
#else
            float2 invDim = (extraParams.z > 0.0) ? extraParams.zw : rcp(info.yz);
            float2 gatherUv = (float2(base) + 1.0) * invDim;
            float4 g = prevSceneDepth.GatherRed(pointSampler, gatherUv);
            float d00 = (g.w > 0.0 && g.w <= 1.0 && isfinite(g.w)) ? g.w : 0.0;
            float d10 = (g.z > 0.0 && g.z <= 1.0 && isfinite(g.z)) ? g.z : 0.0;
            float d01 = (g.x > 0.0 && g.x <= 1.0 && isfinite(g.x)) ? g.x : 0.0;
            float d11 = (g.y > 0.0 && g.y <= 1.0 && isfinite(g.y)) ? g.y : 0.0;
#endif
            float maxPrevD = max(max(d00, d10), max(d01, d11));
            float mv2 = dot(res.mv, res.mv);
            float skyOcclThresh = max(celestialDepthThresh * 4.0, 2e-6);
            if ((mv2 >= 0.25 && maxPrevD > skyOcclThresh) || (maxPrevD > 5e-4)) {
                res.reactive = 1.0;
            }
        }
        }
        return res;
    }

    float z = depthB / depth;
    float3 view = float3(ndc * invProj.zw * z, z);
    float prevDepthB = (extraParams.y > 0.0) ? extraParams.y : depthB;

#if EDPE_MOTION_HAS_CELESTIAL
    // 2. Supercruise planetary body & rotating station motion override (CelestialRecords):
    [branch]
    if (hasCelestial && celestialCount > 0u) {
        MotionResult celRes;
        bool isCockpitStencil = clampCockpit && hasSceneStencil && ((st & kCockpitStencilBit) != 0u) && (z < cockpitSkinnedMaxZ());
        if (tryCelestialOverride(pixCoord, rawPixel, depth, view,
                rel0, rel1, rel2, prevProjHalf, prevDepthB,
                celestialCount, hasPrevDepth, hasWeapon, isCockpitStencil, isReset, celRes)) {
            return celRes;
        }
    }
#endif

    // 3. Static/world geometry camera-depth reprojection via CPU-composed relative transform:
    float3 prior = float3(dot(rel0.xyz, view) + rel0.w,
                          dot(rel1.xyz, view) + rel1.w,
                          dot(rel2.xyz, view) + rel2.w);
    res.pixelClass = isReset ? kClassReset : kClassWorld;
    if (prior.z <= 0.0) {
        if (clampCockpit && z < (inSrv ? 3.5 : 10.0) && hasPrevDepth) {
            float se = 1e30;
            int2 mc = int2(info.y - 1.0, info.z - 1.0);
            if (prevDepthMatches(rawPixel + jitterInfo.zw, depth, mc, se)) {
                res.pixelClass = isReset ? kClassReset : kClassCockpitStatic;
            }
        }
        return res;
    }
    float2 priorPixel = prior.xy * rcp(prior.z) * prevProjHalf.xy + prevProjHalf.zw;
    float expectedPriorDepth = prevDepthB / prior.z;
    bool hasCockpitStencil = clampCockpit && hasSceneStencil && ((st & kCockpitStencilBit) != 0u);
    float curDepthInPrevScale = (depthB > 0.0) ? (depth * (prevDepthB / depthB)) : depth;
    return classifyAndFinishWorld(pixCoord, pixelCenter, rawPixel, priorPixel,
        depth, expectedPriorDepth, z, hasPrevDepth, isReset, clampCockpit, hasWeapon, inSrv,
        hasCockpitStencil, curDepthInPrevScale);
}

void writeOutputs(int2 pixCoord, MotionResult res) {
    OutMotion[pixCoord] = sanitizeMotion(res.mv);
    int modeFlags = int(info.w + 0.1);
    [branch]
    if ((modeFlags & 32768) == 0) {
        OutDepth[pixCoord] = isfinite(res.canonicalDepth) ? res.canonicalDepth : 0.0;
    }
    [branch]
    if ((modeFlags & 4) != 0) {
        OutClass[pixCoord] = res.pixelClass;
    }
    [branch]
    if ((modeFlags & 512) != 0) {
        float reactive = (res.pixelClass == kClassOffscreenFG ||
                          res.pixelClass == kClassReset) ? 1.0 : res.reactive;
        [branch]
        if ((modeFlags & 2048) != 0) {
            if (reactive < 0.999 && res.pixelClass != kClassCockpitStatic) {
                float3 em = max(emissiveTex.Load(int3(pixCoord, 0)), 0.0);
                float ePeak = max(em.r, max(em.g, em.b));
                float eLuma = dot(em, float3(0.2126, 0.7152, 0.0722));
                float eSignal = max(ePeak, eLuma);
                float emScale = saturate(prev0.w);
                float emReactive = smoothstep(0.15, 1.50, eSignal) * emScale;
                reactive = max(reactive, emReactive);
            }
        }
        OutReactive[pixCoord] = saturate(reactive);
    }
}

[numthreads(8, 8, 1)]
void cs(uint3 tid : SV_DispatchThreadID) {
    if (tid.x >= uint(info.y) || tid.y >= uint(info.z)) return;
    int2 pixCoord = int2(tid.xy);
    uint celestialCount = uint(prev0.z + 0.1);
    bool clampCockpit = (int(info.w + 0.1) & 64) != 0;
    MotionResult res = reprojectRel(pixCoord,
        now0, now1, now2, prev0.y, celestialCount, prev1, prev2, info.x, clampCockpit);
    writeOutputs(pixCoord, res);
}

#if EDPE_MOTION_GPU_CAMERAS
[numthreads(8, 8, 1)]
void cs_gpu(uint3 tid : SV_DispatchThreadID) {
    if (tid.x >= uint(info.y) || tid.y >= uint(info.z)) return;
    int2 pixCoord = int2(tid.xy);
    float2 pixelCenter = float2(tid.xy) + 0.5;

    MotionResult res;
    res.mv = float2(0.0, 0.0);
    res.canonicalDepth = sceneDepth.Load(int3(pixCoord, 0));
    res.pixelClass = kClassSky;
    res.reactive = 0.0;

    float3 currentW = float3(currentWords[270].w, currentWords[271].w, currentWords[272].w);
    float3 previousW = float3(previousWords[270].w, previousWords[271].w, previousWords[272].w);
    float curWW = max(dot(currentW, currentW), 1e-12);
    float prevWW = max(dot(previousW, previousW), 1e-12);

    float3 rawCurrentX = float3(currentWords[270].x, currentWords[271].x, currentWords[272].x);
    float3 rawCurrentY = float3(currentWords[270].y, currentWords[271].y, currentWords[272].y);
    float3 rawPreviousX = float3(previousWords[270].x, previousWords[271].x, previousWords[272].x);
    float3 rawPreviousY = float3(previousWords[270].y, previousWords[271].y, previousWords[272].y);

    // Strip any subpixel NDC offset folded into the GPU projection columns along W.
    float3 currentX = rawCurrentX - currentW * (dot(rawCurrentX, currentW) / curWW);
    float3 currentY = rawCurrentY - currentW * (dot(rawCurrentY, currentW) / curWW);
    float3 previousX = rawPreviousX - previousW * (dot(rawPreviousX, previousW) / prevWW);
    float3 previousY = rawPreviousY - previousW * (dot(rawPreviousY, previousW) / prevWW);

    float4 projection = float4(length(currentX), length(currentY),
        length(previousX), length(previousY));
    float depthB = currentWords[273].z;
    if (any(projection <= 0) || depthB <= 0 || depthB > 1) {
        writeOutputs(pixCoord, res);
        return;
    }
    float3 curOrig = currentWords[275].xyz;
    float3 prevOrig = previousWords[275].xyz;
    bool useCurOrig = all(isfinite(curOrig)) && any(abs(curOrig) > 1e-6);
    bool usePrevOrig = all(isfinite(prevOrig)) && any(abs(prevOrig) > 1e-6);
    float3 curPos = useCurOrig ? curOrig : float3(currentWords[233].w, currentWords[234].w, currentWords[235].w);
    float3 prevPos = usePrevOrig ? prevOrig : float3(previousWords[233].w, previousWords[234].w, previousWords[235].w);
    float4 current0 = float4(currentX.x / projection.x,
        currentY.x / projection.y, currentW.x, curPos.x);
    float4 current1 = float4(currentX.y / projection.x,
        currentY.y / projection.y, currentW.y, curPos.y);
    float4 current2 = float4(currentX.z / projection.x,
        currentY.z / projection.y, currentW.z, curPos.z);
    float4 prior0 = float4(previousX.x / projection.z,
        previousY.x / projection.w, previousW.x, prevPos.x);
    float4 prior1 = float4(previousX.y / projection.z,
        previousY.y / projection.w, previousW.y, prevPos.y);
    float4 prior2 = float4(previousX.z / projection.z,
        previousY.z / projection.w, previousW.z, prevPos.z);
    res = reproject(pixelCenter, pixCoord, current0, current1, current2,
        prior0, prior1, prior2, projection, depthB, false);
    writeOutputs(pixCoord, res);
}
#endif
#endif
#endif
)";

} // namespace edpe
