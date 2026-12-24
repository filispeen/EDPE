#pragma once

namespace edpe {

// ============================================================================
// EDPE TAAv2 - Pass 1: Prepass (Closest-Depth 3x3 Velocity Dilation,
// Camera-Relative Plane-Predicted Depth Disocclusion, Thin-Feature Candidate)
// Target: cs_5_0 (Direct3D 11, compiled with -O1 for Wine/Proton compatibility)
//
// EDPE Resource Conventions:
//   OutMotion (R16G16_FLOAT): prev - curr in render pixels (+Y down, unjittered)
//   OutDepth / PrevDepth (R32_FLOAT): infinite Reversed-Z (depth = depthB / viewZ; sky <= 1e-6)
//   OutClass (R8_UINT): 0=Sky, 1=World, 2=CockpitStatic, 3=Disoccluded, 4=Weapon, 5=Celestial, 6=OffscreenFG, 7=Reset
//   OutReactive (R8_UNORM): MotionPass disocclusion/reactive mask
// ============================================================================
inline constexpr char kTaaPrepassShader[] = R"(
static const uint kClassSky           = 0u;
static const uint kClassWorld         = 1u;
static const uint kClassCockpitStatic = 2u;
static const uint kClassDisoccluded   = 3u;
static const uint kClassWeapon        = 4u;
static const uint kClassCelestial     = 5u;
static const uint kClassOffscreenFG   = 6u;
static const uint kClassReset         = 7u;

cbuffer TaaPrepassCB : register(b0) {
    float4 renderRes;    // x: width, y: height, z: 1/width, w: 1/height
    float4 jitterParams; // x: currJitterPx.x, y: currJitterPx.y, z: prevJitterPx.x, w: prevJitterPx.y
    float4 depthParams;  // x: depthB, y: invScaleX, z: invScaleY, w: effectiveHdr (0/1)
    float4 camRelRow2;   // xyz: R_prev^T_row2 * R_now, w: dot(R_prev_col2, t_now - t_prev)
    uint4  flags;        // x: bit0=hasPrevDepth, bit1=hasClass, bit2=hasReactive, bit3=hasMotion, bit4=hasDepth, bit5=hasRelCamZ
};

Texture2D<float4> g_CurrColor     : register(t0);
Texture2D<float>  g_CurrDepth     : register(t1);
Texture2D<float>  g_PrevDepth     : register(t2);
Texture2D<float2> g_MotionVectors : register(t3);
Texture2D<uint>   g_MotionClass   : register(t4);
Texture2D<float>  g_ReactiveMask  : register(t5);

// R16G16_FLOAT: RG = dilated MV (UV, prev - curr)
RWTexture2D<float2> g_OutPrepassMv   : register(u0);
// R8G8B8A8_UNORM: R = disocclusion, G = thinFeature, B = reactive, A = (class + 0.5) / 16.0
RWTexture2D<float4> g_OutPrepassMeta : register(u1);

SamplerState g_PointClamp : register(s0);

// Universal Peak-Karis luma compression (applied identically to LDR and HDR inputs for
// consistent contrast scaling and zero LDR/HDR transition discontinuity).
// vkd3d-shader (Wine/Proton) lacks SM4/SM5 isnan/isinf; !all(abs(x) <= FLT_MAX)
// catches both NaN and Inf across scalars/vectors (Issue #33).
float TonemapLuma(float3 c, bool effectiveHdr) {
#ifdef EDPE_TAA_SDR
    float l = dot(c, float3(0.2126f, 0.7152f, 0.0722f));
    return l * rcp(1.0f + l);
#else
    c = !all(abs(c) <= 3.402823e38f) ? float3(0.0f, 0.0f, 0.0f) : max(c, 0.0f);
    float l = dot(c, float3(0.2126f, 0.7152f, 0.0722f));
    return l / (1.0f + l);
#endif
}

#ifndef EDPE_NO_LDS
groupshared float gsPreDepth[100];
groupshared uint  gsPreClass[100];
groupshared float gsPreLuma[100];
#endif

[numthreads(8, 8, 1)]
void cs_taa_prepass(uint3 dtid : SV_DispatchThreadID, uint3 gtid : SV_GroupThreadID, uint3 gid : SV_GroupID, uint gi : SV_GroupIndex) {
    int2 px = int2(dtid.xy);
    int2 maxPx = int2(renderRes.xy) - 1;

    uint modeFlags = flags.x;
    bool hasPrevDepth = (modeFlags & 1u) != 0u;
    bool hasClass     = (modeFlags & 2u) != 0u;
    bool hasReactive  = (modeFlags & 4u) != 0u;
    bool hasMotion    = (modeFlags & 8u) != 0u;
    bool hasDepth     = (modeFlags & 16u) != 0u;
    bool hasRelCamZ   = (modeFlags & 32u) != 0u;
    bool effectiveHdr = (depthParams.w > 0.5f);

#ifndef EDPE_NO_LDS
    int2 tileOrigin = int2(gid.xy * 8u) - int2(1, 1);
    // Explicit 2-step LDS load instead of [unroll] for (li = gi; ...) (Issue #33).
    {
        int2 lp0 = clamp(tileOrigin + int2(gi % 10u, gi / 10u), int2(0, 0), maxPx);
        gsPreLuma[gi] = TonemapLuma(g_CurrColor.Load(int3(lp0, 0)).rgb, effectiveHdr);
        [branch] if (hasDepth) gsPreDepth[gi] = g_CurrDepth.Load(int3(lp0, 0));
        [branch] if (hasClass) gsPreClass[gi] = g_MotionClass.Load(int3(lp0, 0));
        uint li1 = gi + 64u;
        if (li1 < 100u) {
            int2 lp1 = clamp(tileOrigin + int2(li1 % 10u, li1 / 10u), int2(0, 0), maxPx);
            gsPreLuma[li1] = TonemapLuma(g_CurrColor.Load(int3(lp1, 0)).rgb, effectiveHdr);
            [branch] if (hasDepth) gsPreDepth[li1] = g_CurrDepth.Load(int3(lp1, 0));
            [branch] if (hasClass) gsPreClass[li1] = g_MotionClass.Load(int3(lp1, 0));
        }
    }
    GroupMemoryBarrierWithGroupSync();
#endif

    if (px.x > maxPx.x || px.y > maxPx.y) {
        return;
    }

#ifndef EDPE_NO_LDS
    int ldsCx = int(gtid.x) + 1;
    int ldsCy = int(gtid.y) + 1;
    int ldsCIdx = ldsCy * 10 + ldsCx;
    uint centerClass = hasClass ? gsPreClass[ldsCIdx] : kClassWorld;
    float centerDepthRaw = hasDepth ? gsPreDepth[ldsCIdx] : 0.0f;
    float centerLuma = gsPreLuma[ldsCIdx];
#else
    uint centerClass = kClassWorld;
    [branch] if (hasClass) centerClass = g_MotionClass.Load(int3(px, 0));
    float centerDepthRaw = 0.0f;
    [branch] if (hasDepth) centerDepthRaw = g_CurrDepth.Load(int3(px, 0));
    float centerLuma = TonemapLuma(g_CurrColor.Load(int3(px, 0)).rgb, effectiveHdr);
#endif

    bool centerIsSky = (hasDepth && centerDepthRaw <= 1e-6f) || (hasClass && centerClass == kClassSky);
    bool isCockpitStatic = (hasClass && centerClass == kClassCockpitStatic);

    // 1. Relative-depth closest-depth 3x3 velocity dilation (Reversed-Z, cockpit protected).
    // Works at all distances (> 250 m) and across high-contrast silhouettes without color gating.
    int2 bestOffset = int2(0, 0);
    float bestDepthRaw = centerDepthRaw;
    float dL = centerDepthRaw;
    float dR = centerDepthRaw;
    float dU = centerDepthRaw;
    float dD = centerDepthRaw;

    [branch]
    if (hasDepth) {
        if (!isCockpitStatic) {
        [unroll]
        for (int dy = -1; dy <= 1; ++dy) {
            [unroll]
            for (int dx = -1; dx <= 1; ++dx) {
                if (dx == 0 && dy == 0) continue;
#ifndef EDPE_NO_LDS
                int lIdx = (ldsCy + dy) * 10 + (ldsCx + dx);
                float d = gsPreDepth[lIdx];
                uint nbrCls = hasClass ? gsPreClass[lIdx] : kClassWorld;
#else
                int2 p = clamp(px + int2(dx, dy), int2(0, 0), maxPx);
                float d = g_CurrDepth.Load(int3(p, 0));
                uint nbrCls = kClassWorld;
                [branch] if (hasClass) nbrCls = g_MotionClass.Load(int3(p, 0));
#endif
                if (dx == -1 && dy == 0) dL = d;
                else if (dx == 1 && dy == 0) dR = d;
                else if (dx == 0 && dy == -1) dU = d;
                else if (dx == 0 && dy == 1) dD = d;
                if (d > bestDepthRaw) {
                    if (!hasClass || nbrCls != kClassCockpitStatic) {
                        bestDepthRaw = d;
                        bestOffset = int2(dx, dy);
                    }
                }
            }
        }
        }
    }

    float2 centerMvPx = float2(0.0f, 0.0f);
    [branch]
    if (hasMotion) {
        if (!isCockpitStatic) {
            centerMvPx = g_MotionVectors.Load(int3(px, 0));
        }
    }
    bool isDepthSilhouette = hasDepth && (bestDepthRaw > max(centerDepthRaw * 1.05f, 1e-6f));
    bool dilateMv = false;
    float2 dilatedMvPx = centerMvPx;
    [branch]
    if (hasMotion) {
    if (isDepthSilhouette && !isCockpitStatic) {
        int2 bestCoord = clamp(px + bestOffset, int2(0, 0), maxPx);
        float2 bestMvPx = g_MotionVectors.Load(int3(bestCoord, 0));
        if (length(bestMvPx - centerMvPx) > 0.15f) {
            dilateMv = true;
            dilatedMvPx = bestMvPx;
        }
    }
    }
    float2 dilatedMvUV = dilatedMvPx * renderRes.zw;

)" R"(
    // 2. Plane-Predicted Depth Disocclusion (with camera Z-translation compensation)
    float2 currUV = (float2(px) + 0.5f) * renderRes.zw;
    float2 prevUV = currUV + dilatedMvUV;
    float2 prevDepthUV = prevUV + (jitterParams.zw - jitterParams.xy) * renderRes.zw;
    float reactive = 0.0f;
    [branch]
    if (hasReactive) {
        reactive = g_ReactiveMask.Load(int3(px, 0));
    }
    float mvMag = length(dilatedMvPx);

    float disocclusion = 0.0f;
    if (any(prevUV < 0.0f) || any(prevUV > 1.0f) ||
        (hasClass && (centerClass == kClassOffscreenFG || centerClass == kClassReset))) {
        disocclusion = 1.0f;
    } else if (isCockpitStatic) {
        disocclusion = 0.0f;
    } else {
        [branch]
        if (hasDepth && hasPrevDepth) {
        int2 maxPrevPx = maxPx;
        float2 prevRasterPx = clamp(prevDepthUV, 0.0f, 1.0f) * renderRes.xy;
        int2 basePrev = int2(floor(prevRasterPx - 0.5f));
        float2 prevGatherUV = (float2(basePrev) + 1.0f) * renderRes.zw;
        float4 pd = g_PrevDepth.GatherRed(g_PointClamp, prevGatherUV);
        float pd00 = pd.w;
        float pd10 = pd.z;
        float pd01 = pd.x;
        float pd11 = pd.y;

        bool anyPrevSky = (pd00 <= 1e-6f) || (pd10 <= 1e-6f) || (pd01 <= 1e-6f) || (pd11 <= 1e-6f);
        bool allPrevSky = (pd00 <= 1e-6f) && (pd10 <= 1e-6f) && (pd01 <= 1e-6f) && (pd11 <= 1e-6f);
        bool anyPrevGeo = (pd00 > 1e-6f) || (pd10 > 1e-6f) || (pd01 > 1e-6f) || (pd11 > 1e-6f);

        if (centerIsSky) {
            disocclusion = dilateMv ? (allPrevSky ? 0.0f : 1.0f) : (anyPrevSky ? 0.0f : 1.0f);
        } else if (!anyPrevGeo) {
            bool thinCurrDepth = ((centerDepthRaw > dL * 1.05f && centerDepthRaw > dR * 1.05f) ||
                                  (centerDepthRaw > dU * 1.05f && centerDepthRaw > dD * 1.05f));
            disocclusion = (mvMag < 0.35f && thinCurrDepth) ? 0.0f : 1.0f;
        } else {
            float depthB = (depthParams.x > 0.0f) ? depthParams.x : 0.025f;
            float centerZ = depthB * rcp(centerDepthRaw);
            float expectedPrevZ = centerZ;
            if (hasRelCamZ) {
                float2 rawPx = (float2(px) + 0.5f) - jitterParams.xy;
                float2 ndc = float2(2.0f * rawPx.x * renderRes.z - 1.0f, 1.0f - 2.0f * rawPx.y * renderRes.w);
                float3 viewPos = float3(ndc.x * centerZ * depthParams.y, ndc.y * centerZ * depthParams.z, centerZ);
                expectedPrevZ = dot(camRelRow2.xyz, viewPos) + camRelRow2.w;
            }

            if (expectedPrevZ <= 1e-4f) {
                disocclusion = 1.0f;
            } else {
                float zL = (dL > 1e-6f) ? (depthB * rcp(dL)) : 1e9f;
                float zR = (dR > 1e-6f) ? (depthB * rcp(dR)) : 1e9f;
                float zU = (dU > 1e-6f) ? (depthB * rcp(dU)) : 1e9f;
                float zD = (dD > 1e-6f) ? (depthB * rcp(dD)) : 1e9f;

                // min-gradient: ignores silhouette cliffs, preserves actual grazing-angle plane slope
                float dzdx = min(abs(zR - centerZ), abs(centerZ - zL));
                float dzdy = min(abs(zD - centerZ), abs(centerZ - zU));
                float slopeTol = dzdx + dzdy;

                float zThreshold = max(expectedPrevZ * 0.015f, slopeTol * 1.75f + 0.02f);

                // Discrete 2x2 Point-Load footprint around prevDepthUV (no bilinear fake depths)
                float minZDiff = 1e9f;
                if (pd00 > 1e-6f) minZDiff = min(minZDiff, abs(expectedPrevZ - depthB * rcp(pd00)));
                if (pd10 > 1e-6f) minZDiff = min(minZDiff, abs(expectedPrevZ - depthB * rcp(pd10)));
                if (pd01 > 1e-6f) minZDiff = min(minZDiff, abs(expectedPrevZ - depthB * rcp(pd01)));
                if (pd11 > 1e-6f) minZDiff = min(minZDiff, abs(expectedPrevZ - depthB * rcp(pd11)));

                float depthDisocc = saturate((minZDiff - zThreshold) * rcp(max(zThreshold * 1.5f, 1e-4f)));

                // Suppress false grazing-angle OutReactive resets only on steep slopes where plane explains minZDiff,
                // and suppress stationary sub-1.0 emissive OutReactive so static hangar lights still anti-alias.
                bool steepGrazing = (slopeTol > expectedPrevZ * 0.03f);
                float planeExplain = steepGrazing ? (1.0f - saturate((minZDiff - zThreshold) / max(zThreshold * 0.5f, 1e-4f))) : 0.0f;
                float effReactive = reactive * (1.0f - planeExplain);
                bool allowStaticReactive = (reactive >= 0.96f) ||
                                           (mvMag >= 0.25f) ||
                                           (depthDisocc > 0.05f) ||
                                           (hasClass && (centerClass == kClassDisoccluded ||
                                                         centerClass == kClassOffscreenFG ||
                                                         centerClass == kClassReset));
                if (!allowStaticReactive) {
                    effReactive = 0.0f;
                }
                disocclusion = max(depthDisocc, effReactive);

                // Prevent false disocclusion on stationary <1px depth-jittered thin features (antennas/wires)
                if (disocclusion > 0.05f && mvMag < 0.35f) {
                    int2 pCenter = clamp(int2(floor(prevRasterPx)), int2(0, 0), maxPrevPx);
                    float pdC = g_PrevDepth.Load(int3(pCenter, 0));
                    float pdL = g_PrevDepth.Load(int3(clamp(pCenter + int2(-1, 0), int2(0, 0), maxPrevPx), 0));
                    float pdR = g_PrevDepth.Load(int3(clamp(pCenter + int2( 1, 0), int2(0, 0), maxPrevPx), 0));
                    float pdU = g_PrevDepth.Load(int3(clamp(pCenter + int2( 0,-1), int2(0, 0), maxPrevPx), 0));
                    float pdD = g_PrevDepth.Load(int3(clamp(pCenter + int2( 0, 1), int2(0, 0), maxPrevPx), 0));
                    bool prevThinSpike = ((pdC > pdL * 1.05f && pdC > pdR * 1.05f) ||
                                          (pdC > pdU * 1.05f && pdC > pdD * 1.05f));
                    bool currThinSpike = ((centerDepthRaw > dL * 1.05f && centerDepthRaw > dR * 1.05f) ||
                                          (centerDepthRaw > dU * 1.05f && centerDepthRaw > dD * 1.05f));
                    if (prevThinSpike || currThinSpike) {
                        disocclusion = 0.0f;
                    }
                }
            }
        }
    } else {
        bool allowStaticReactive = (reactive >= 0.96f) ||
                                   (mvMag >= 0.25f) ||
                                   (hasClass && (centerClass == kClassDisoccluded ||
                                                 centerClass == kClassOffscreenFG ||
                                                 centerClass == kClassReset));
        disocclusion = allowStaticReactive ? reactive : 0.0f;
        }
    }

    // 3. Thin-Feature Detection (1px luma ridges across asymmetric horizon + 1px depth spikes,
    // plus morphological 1px isolated sky-star impulse detection strictly gated on dark sky).
    float thinFeature = 0.0f;
    if (!centerIsSky) {
        float lC = centerLuma;
#ifndef EDPE_NO_LDS
        float lL = gsPreLuma[ldsCy * 10 + (ldsCx - 1)];
        float lR = gsPreLuma[ldsCy * 10 + (ldsCx + 1)];
        float lU = gsPreLuma[(ldsCy - 1) * 10 + ldsCx];
        float lD = gsPreLuma[(ldsCy + 1) * 10 + ldsCx];
#else
        float lL = TonemapLuma(g_CurrColor.Load(int3(clamp(px + int2(-1, 0), int2(0, 0), maxPx), 0)).rgb, effectiveHdr);
        float lR = TonemapLuma(g_CurrColor.Load(int3(clamp(px + int2( 1, 0), int2(0, 0), maxPx), 0)).rgb, effectiveHdr);
        float lU = TonemapLuma(g_CurrColor.Load(int3(clamp(px + int2( 0,-1), int2(0, 0), maxPx), 0)).rgb, effectiveHdr);
        float lD = TonemapLuma(g_CurrColor.Load(int3(clamp(px + int2( 0, 1), int2(0, 0), maxPx), 0)).rgb, effectiveHdr);
#endif

        float hRidge = min(abs(lC - lL), abs(lC - lR));
        float vRidge = min(abs(lC - lU), abs(lC - lD));
        float hSameSign = ((lC - lL) * (lC - lR) > 0.0f) ? 1.0f : 0.0f;
        float vSameSign = ((lC - lU) * (lC - lD) > 0.0f) ? 1.0f : 0.0f;
        float hSym = saturate(3.5f - abs(lL - lR) * rcp(max(hRidge, 1e-4f)));
        float vSym = saturate(3.5f - abs(lU - lD) * rcp(max(vRidge, 1e-4f)));

        float ridgeStrength = max(hRidge * hSameSign * hSym, vRidge * vSameSign * vSym);
        float lumaThin = saturate((ridgeStrength - 0.048f) * 10.0f);
        float depthThin = (hasDepth && !isCockpitStatic &&
            ((centerDepthRaw > dL * 1.04f && centerDepthRaw > dR * 1.04f) ||
             (centerDepthRaw > dU * 1.04f && centerDepthRaw > dD * 1.04f))) ? 1.0f : 0.0f;
        thinFeature = max(lumaThin, depthThin) * (1.0f - disocclusion);
    } else if ((!hasClass || centerClass == kClassSky) && !isDepthSilhouette &&
               disocclusion < 0.10f && mvMag < 0.75f && reactive < 0.10f) {
        // Isolated 1px star impulse on dark sky: bright center surrounded by 8 dark sky neighbors.
        // Never fires on multi-pixel HDR emitters, geometry silhouettes, reactive VFX, or fast pans.
        float starLumaC = centerLuma;
        if (starLumaC > 0.12f) {
            float maxNbrLuma = 0.0f;
            bool allNeighborsSky = true;
            [unroll]
            for (int sdy = -1; sdy <= 1; ++sdy) {
                [unroll]
                for (int sdx = -1; sdx <= 1; ++sdx) {
                    if (sdx == 0 && sdy == 0) continue;
#ifndef EDPE_NO_LDS
                    int starLIdx = (ldsCy + sdy) * 10 + (ldsCx + sdx);
                    if (hasDepth && gsPreDepth[starLIdx] > 1e-6f) {
                        allNeighborsSky = false;
                    }
                    if (hasClass && gsPreClass[starLIdx] != kClassSky) {
                        allNeighborsSky = false;
                    }
                    float starLumaN = gsPreLuma[starLIdx];
#else
                    int2 starNp = clamp(px + int2(sdx, sdy), int2(0, 0), maxPx);
                    [branch] if (hasDepth) {
                        if (g_CurrDepth.Load(int3(starNp, 0)) > 1e-6f) allNeighborsSky = false;
                    }
                    [branch] if (hasClass) {
                        if (g_MotionClass.Load(int3(starNp, 0)) != kClassSky) allNeighborsSky = false;
                    }
                    float starLumaN = TonemapLuma(g_CurrColor.Load(int3(starNp, 0)).rgb, effectiveHdr);
#endif
                    maxNbrLuma = max(maxNbrLuma, starLumaN);
                }
            }
            if (allNeighborsSky && maxNbrLuma < 0.25f) {
                float starContrast = starLumaC - maxNbrLuma;
                float starPeak = saturate((starContrast - 0.10f) * 5.0f);
                float skyDarkGate = saturate((0.25f - maxNbrLuma) * 8.0f);
                float mvGate = saturate((0.75f - mvMag) * 4.0f);
                float reactGate = saturate((0.10f - reactive) * 15.0f);
                thinFeature = 0.85f * starPeak * skyDarkGate * mvGate * reactGate * (1.0f - disocclusion);
            }
        }
    }

    uint packedClass = hasClass ? min(centerClass, 15u) : 1u;
    g_OutPrepassMv[px]   = dilatedMvUV;
    g_OutPrepassMeta[px] = float4(saturate(disocclusion), saturate(thinFeature), saturate(reactive), (float(packedClass) + 0.5f) * (1.0f / 16.0f));
}
)";

// ============================================================================
// EDPE TAAv2 - Pass 1.5: Quarter-Res Unvectored-Motion Patch Divergence
// Detects moving objects/shadows/textures without MVs across non-overlapping 4x4
// patches while remaining transparent to 1px stationary/slow-panning thin features.
// ============================================================================
inline constexpr char kTaaPatchDivShader[] = R"(
cbuffer TaaPatchDivCB : register(b0) {
    float4 renderRes; // x: rW, y: rH, z: 1/rW, w: 1/rH
    float4 patchRes;  // x: pW, y: pH, z: currJitterX, w: currJitterY
    float4 flags;     // x: effectiveHdr (0/1), yzw: unused
};

Texture2D<float4> g_CurrColor    : register(t0);
Texture2D<float4> g_HistoryColor : register(t1);
Texture2D<float2> g_PrepassMv    : register(t2);
Texture2D<float4> g_PrepassMeta  : register(t3);

RWTexture2D<float> g_OutPatchDiv : register(u0);

SamplerState g_LinearClamp : register(s0);

// Universal Peak-Karis compression (identical for LDR and HDR; sanitizes NaN/Inf/negatives).
float3 TonemapForward(float3 rgb, bool effectiveHdr) {
#ifdef EDPE_TAA_SDR
    float peak = max(rgb.r, max(rgb.g, rgb.b));
    return rgb * rcp(1.0f + peak);
#else
    rgb = !all(abs(rgb) <= 3.402823e38f) ? float3(0.0f, 0.0f, 0.0f) : max(rgb, 0.0f);
    float peak = max(rgb.r, max(rgb.g, rgb.b));
    return rgb / (1.0f + peak);
#endif
}

float3 RGBToYCoCg(float3 rgb) {
    float Y  =  0.25f * rgb.r + 0.5f * rgb.g + 0.25f * rgb.b;
    float Co =  0.50f * rgb.r                - 0.50f * rgb.b;
    float Cg = -0.25f * rgb.r + 0.5f * rgb.g - 0.25f * rgb.b;
    return float3(Y, Co, Cg);
}

#ifndef EDPE_NO_LDS
groupshared float4 gsPdCurr[128]; // xyz = currYcc, w = valid (0/1)
groupshared float4 gsPdHist[128]; // xyz = histYcc, w = absDiff
groupshared float2 gsPdStat[128]; // x = changed (0/1), y = currY

[numthreads(8, 16, 1)]
void cs_taa_patch_div(uint3 gtid : SV_GroupThreadID, uint3 gid : SV_GroupID, uint gi : SV_GroupIndex) {
    bool effectiveHdr = (flags.x > 0.5f);
    int2 maxRenderPx = int2(renderRes.xy) - 1;
    int tx = int(gtid.x);
    int ty = int(gtid.y);
    int2 rp = clamp(int2(gid.xy * 16u) + int2(tx * 2 + (ty & 1), ty), int2(0, 0), maxRenderPx);

    float3 cYcc = 0.0f;
    float3 hYcc = 0.0f;
    float pxDiff = 0.0f;
    float valid = 0.0f;
    float changed = 0.0f;

    float disocc = g_PrepassMeta.Load(int3(rp, 0)).x;
    if (disocc < 0.25f) {
        float2 mvUV = g_PrepassMv.Load(int3(rp, 0));
        float2 unjitUV = (float2(rp) + 0.5f - patchRes.zw) * renderRes.zw;
        float2 prevUV = unjitUV + mvUV;
        if (!any(prevUV < 0.0f) && !any(prevUV > 1.0f)) {
            cYcc = RGBToYCoCg(TonemapForward(g_CurrColor.Load(int3(rp, 0)).rgb, effectiveHdr));
            hYcc = RGBToYCoCg(TonemapForward(g_HistoryColor.SampleLevel(g_LinearClamp, prevUV, 0.0f).rgb, effectiveHdr));
            pxDiff = abs(cYcc.x - hYcc.x) + 0.5f * length(cYcc.yz - hYcc.yz);
            changed = (pxDiff > 0.14f) ? 1.0f : 0.0f;
            valid = 1.0f;
        }
    }

    gsPdCurr[gi] = float4(cYcc, valid);
    gsPdHist[gi] = float4(hYcc, pxDiff);
    gsPdStat[gi] = float2(changed, cYcc.x);
    GroupMemoryBarrierWithGroupSync();

    if (gi < 16u) {
        uint obx = gi & 3u;
        uint oby = gi >> 2u;
        int2 hp = int2(gid.xy * 4u) + int2(obx, oby);
        if (hp.x >= int(patchRes.x) || hp.y >= int(patchRes.y)) {
            return;
        }
        float3 currSum = 0.0f;
        float3 histSum = 0.0f;
        float minCurrY =  1e9f;
        float maxCurrY = -1e9f;
        float absDiffSum = 0.0f;
        float changedCount = 0.0f;
        float validCount = 0.0f;
        uint baseY = oby * 4u;
        uint baseX = obx * 2u;
        [unroll]
        for (uint sy = 0u; sy < 4u; ++sy) {
            uint rowOff = (baseY + sy) * 8u + baseX;
            [unroll]
            for (uint sx = 0u; sx < 2u; ++sx) {
                uint idx = rowOff + sx;
                float4 cd = gsPdCurr[idx];
                if (cd.w > 0.5f) {
                    float4 hd = gsPdHist[idx];
                    float2 st = gsPdStat[idx];
                    currSum += cd.xyz;
                    histSum += hd.xyz;
                    absDiffSum += hd.w;
                    changedCount += st.x;
                    minCurrY = min(minCurrY, st.y);
                    maxCurrY = max(maxCurrY, st.y);
                    validCount += 1.0f;
                }
            }
        }
        if (validCount < 4.0f) {
            g_OutPatchDiv[hp] = 0.0f;
            return;
        }
        float invN = rcp(validCount);
        float3 currMean = currSum * invN;
        float3 histMean = histSum * invN;
        float diffY = currMean.x - histMean.x;
        float diffMag = abs(diffY) + 0.6f * length(currMean.yz - histMean.yz);
        float spatialRange = max(maxCurrY - minCurrY, 0.0f);
        float edgeAllowance = 0.16f * spatialRange;
        float coverage = changedCount * invN;
        float meanAbsDiff = absDiffSum * invN;
        float textureMoveScore = smoothstep(0.38f, 0.55f, coverage) * meanAbsDiff * 1.35f;
        g_OutPatchDiv[hp] = max(max(diffMag - edgeAllowance, 0.0f), textureMoveScore);
    }
}
#else
[numthreads(8, 8, 1)]
void cs_taa_patch_div(uint3 dtid : SV_DispatchThreadID) {
    int2 hp = int2(dtid.xy);
    if (hp.x >= int(patchRes.x) || hp.y >= int(patchRes.y)) {
        return;
    }

    bool effectiveHdr = (flags.x > 0.5f);
    int2 maxRenderPx = int2(renderRes.xy) - 1;
    int2 basePx = hp * 4;

    float3 currSum = 0.0f;
    float3 histSum = 0.0f;
    float minCurrY =  1e9f;
    float maxCurrY = -1e9f;
    float absDiffSum = 0.0f;
    int changedCount = 0;
    int validCount = 0;

    [unroll]
    for (int dy = 0; dy < 4; ++dy) {
        [unroll]
        for (int dx = 0; dx < 4; ++dx) {
            if (((dx + dy) & 1) != 0) continue; // Checkerboard 8/16 subsample (50% fewer fetches)
            int2 rp = clamp(basePx + int2(dx, dy), int2(0, 0), maxRenderPx);
            float disocc = g_PrepassMeta.Load(int3(rp, 0)).x;
            // Exclude disoccluded silhouette pixels so silhouette motion never poisons the 4x4 block.
            if (disocc >= 0.25f) {
                continue;
            }
            float2 mvUV = g_PrepassMv.Load(int3(rp, 0));
            float2 unjitUV = (float2(rp) + 0.5f - patchRes.zw) * renderRes.zw;
            float2 prevUV = unjitUV + mvUV;
            if (any(prevUV < 0.0f) || any(prevUV > 1.0f)) {
                continue;
            }
            float3 cYcc = RGBToYCoCg(TonemapForward(g_CurrColor.Load(int3(rp, 0)).rgb, effectiveHdr));
            float3 hYcc = RGBToYCoCg(TonemapForward(g_HistoryColor.SampleLevel(g_LinearClamp, prevUV, 0.0f).rgb, effectiveHdr));
            float pxDiff = abs(cYcc.x - hYcc.x) + 0.5f * length(cYcc.yz - hYcc.yz);
            absDiffSum += pxDiff;
            if (pxDiff > 0.14f) {
                ++changedCount;
            }
            currSum += cYcc;
            histSum += hYcc;
            minCurrY = min(minCurrY, cYcc.x);
            maxCurrY = max(maxCurrY, cYcc.x);
            ++validCount;
        }
    }

    if (validCount < 4) {
        g_OutPatchDiv[hp] = 0.0f;
        return;
    }

    float invN = 1.0f / float(validCount);
    float3 currMean = currSum * invN;
    float3 histMean = histSum * invN;
    float diffY = currMean.x - histMean.x;
    float diffMag = abs(diffY) + 0.6f * length(currMean.yz - histMean.yz);

    float spatialRange = max(maxCurrY - minCurrY, 0.0f);
    float edgeAllowance = 0.16f * spatialRange;

    float coverage = float(changedCount) * invN;
    float meanAbsDiff = absDiffSum * invN;
    float textureMoveScore = smoothstep(0.38f, 0.55f, coverage) * meanAbsDiff * 1.35f;

    g_OutPatchDiv[hp] = max(max(diffMag - edgeAllowance, 0.0f), textureMoveScore);
}
#endif
)";

// ============================================================================
// EDPE TAAv2 - Pass 2: Temporal Resolve
// Target: cs_5_0 (Direct3D 11, compiled with -O1 for Wine/Proton compatibility)
// ============================================================================
inline constexpr char kTaaResolveShader[] = R"(
static const uint kClassSky           = 0u;
static const uint kClassCockpitStatic = 2u;
static const uint kClassOffscreenFG   = 6u;
static const uint kClassReset         = 7u;

cbuffer TaaResolveCB : register(b0) {
    float4 outputRes;      // x: outW, y: outH, z: 1/outW, w: 1/outH
    float4 renderRes;      // x: renW, y: renH, z: 1/renW, w: 1/renH
    float4 jitterAndAlpha; // x: jitterPx.x, y: jitterPx.y, z: minAlpha, w: maxAlpha
    float4 gammaAndReset;  // x: baseGamma, y: lockMaxGamma, z: resetFlag, w: flags (bit0=hasClass, bit1=hasReactive)
    float4 extraParams;    // x: effectiveHdr (0/1), y: hasPrevPrepass (0/1), z: hasPatchDiv (0/1), w: unused
};

Texture2D<float4> g_CurrColor     : register(t0); // Render-res color (jittered)
Texture2D<float4> g_HistoryColor  : register(t1); // Output-res (R10G10B10A2_UNORM SDR / RGBA16F HDR)
Texture2D<float4> g_HistoryAux    : register(t2); // Output-res R8G8B8A8_UNORM (sampleCount/64, lockLife, oscillation, 0)
Texture2D<float2> g_PrepassMv     : register(t3); // Render-res R16G16_FLOAT dilatedMvUV
Texture2D<float4> g_PrepassMeta   : register(t4); // Render-res R8G8B8A8_UNORM (disocc, thin, reactive, packedClass)
Texture2D<float2> g_PrevPrepassMv : register(t5); // Previous-frame PrepassMv for 2D vector velShock
Texture2D<float>  g_PatchDiv      : register(t6); // Quarter-res R16_FLOAT unvectored-motion patch divergence

RWTexture2D<float4> g_OutColor    : register(u0); // Output-res history
RWTexture2D<float4> g_OutAux      : register(u1); // Output-res R8G8B8A8_UNORM

SamplerState g_LinearClamp : register(s0);
SamplerState g_PointClamp  : register(s1);

// Universal Peak-Karis forward/inverse tonemapping (applied identically to LDR and HDR
// so highlight dynamics remain smooth and NaN/Inf/negative inputs are sanitized upfront).
float3 TonemapForward(float3 rgb, bool effectiveHdr) {
#ifdef EDPE_TAA_SDR
    float peak = max(rgb.r, max(rgb.g, rgb.b));
    return rgb * rcp(1.0f + peak);
#else
    rgb = !all(abs(rgb) <= 3.402823e38f) ? float3(0.0f, 0.0f, 0.0f) : max(rgb, 0.0f);
    float peak = max(rgb.r, max(rgb.g, rgb.b));
    return rgb / (1.0f + peak);
#endif
}

float3 TonemapInverse(float3 tm, bool effectiveHdr) {
#ifdef EDPE_TAA_SDR
    float peak = max(tm.r, max(tm.g, tm.b));
    return saturate(tm * rcp(max(1.0f - peak, 1.0f / 65504.0f)));
#else
    tm = !all(abs(tm) <= 3.402823e38f) ? float3(0.0f, 0.0f, 0.0f) : max(tm, 0.0f);
    float peak = max(tm.r, max(tm.g, tm.b));
    float3 rgb = tm / max(1.0f - peak, 1.0f / 65504.0f);
    return min(rgb, float3(65024.0f, 65024.0f, 64512.0f));
#endif
}

float3 RGBToYCoCg(float3 rgb) {
    float Y  =  0.25f * rgb.r + 0.5f * rgb.g + 0.25f * rgb.b;
    float Co =  0.50f * rgb.r                - 0.50f * rgb.b;
    float Cg = -0.25f * rgb.r + 0.5f * rgb.g - 0.25f * rgb.b;
    return float3(Y, Co, Cg);
}

float3 YCoCgToRGB(float3 ycocg) {
    float tmp = ycocg.x - ycocg.z;
    float r   = tmp + ycocg.y;
    float g   = ycocg.x + ycocg.z;
    float b   = tmp - ycocg.y;
    return max(float3(r, g, b), 0.0f);
}

float3 ClipAABBToward(float3 aabbMin, float3 aabbMax, float3 target, float3 history, out float outMaUnit) {
    float3 pClip = 0.5f * (aabbMax + aabbMin);
    float3 eClip = 0.5f * (aabbMax - aabbMin) + 1e-5f;
    float3 vClip = history - pClip;
    float3 aUnit = abs(vClip * rcp(eClip));
    outMaUnit = max(aUnit.x, max(aUnit.y, aUnit.z));
    if (outMaUnit <= 1.0f) {
        return history;
    }

    float3 pTarget = clamp(target, aabbMin, aabbMax);
    float3 dir = history - pTarget;
    float3 bound = (dir > 0.0f) ? aabbMax : aabbMin;
    float3 invDir = (abs(dir) > 1e-6f) ? rcp(dir) : float3(0.0f, 0.0f, 0.0f);
    float3 tVec = (abs(dir) > 1e-6f) ? ((bound - pTarget) * invDir) : float3(1.0f, 1.0f, 1.0f);
    float t = saturate(min(tVec.x, min(tVec.y, tVec.z)));
    return pTarget + dir * t;
}

float3 SampleHistoryCatmullRom(float2 uv, bool effectiveHdr) {
    float2 samplePos = uv * outputRes.xy;
    float2 tc1 = floor(samplePos - 0.5f) + 0.5f;
    float2 f   = samplePos - tc1;
    float2 f2  = f * f;
    float2 f3  = f2 * f;

    float2 w0  = f2 - 0.5f * (f3 + f);
    float2 w1  = 1.5f * f3 - 2.5f * f2 + 1.0f;
    float2 w3  = 0.5f * (f3 - f2);
    float2 w2  = 1.0f - w0 - w1 - w3;

    float2 w12  = w1 + w2;
    float2 tc0  = (tc1 - 1.0f) * outputRes.zw;
    float2 tc3  = (tc1 + 2.0f) * outputRes.zw;
    float2 tc12 = (tc1 + w2 * rcp(max(w12, 1e-5f))) * outputRes.zw;

    float3 s0 = TonemapForward(g_HistoryColor.SampleLevel(g_LinearClamp, float2(tc12.x, tc0.y),  0.0f).rgb, effectiveHdr);
    float3 s1 = TonemapForward(g_HistoryColor.SampleLevel(g_LinearClamp, float2(tc0.x,  tc12.y), 0.0f).rgb, effectiveHdr);
    float3 s2 = TonemapForward(g_HistoryColor.SampleLevel(g_LinearClamp, float2(tc12.x, tc12.y), 0.0f).rgb, effectiveHdr);
    float3 s3 = TonemapForward(g_HistoryColor.SampleLevel(g_LinearClamp, float2(tc3.x,  tc12.y), 0.0f).rgb, effectiveHdr);
    float3 s4 = TonemapForward(g_HistoryColor.SampleLevel(g_LinearClamp, float2(tc12.x, tc3.y),  0.0f).rgb, effectiveHdr);

    float wt0 = w12.x * w0.y;
    float wt1 = w0.x  * w12.y;
    float wt2 = w12.x * w12.y;
    float wt3 = w3.x  * w12.y;
    float wt4 = w12.x * w3.y;

    float weightSum = wt0 + wt1 + wt2 + wt3 + wt4;
    float3 result = (s0 * wt0 + s1 * wt1 + s2 * wt2 + s3 * wt3 + s4 * wt4) * rcp(max(weightSum, 1e-5f));

    // Clamp to the 4 nearest point-sampled history texels (preserves Catmull-Rom negative
    // sharpening lobes on gradients without bilinear pre-blur, while preventing 1px impulse ringing).
    int2 maxOut = int2(outputRes.xy) - 1;
    int2 pBase = int2(floor(samplePos - 0.5f));
    float3 p00 = TonemapForward(g_HistoryColor.Load(int3(clamp(pBase + int2(0, 0), int2(0, 0), maxOut), 0)).rgb, effectiveHdr);
    float3 p10 = TonemapForward(g_HistoryColor.Load(int3(clamp(pBase + int2(1, 0), int2(0, 0), maxOut), 0)).rgb, effectiveHdr);
    float3 p01 = TonemapForward(g_HistoryColor.Load(int3(clamp(pBase + int2(0, 1), int2(0, 0), maxOut), 0)).rgb, effectiveHdr);
    float3 p11 = TonemapForward(g_HistoryColor.Load(int3(clamp(pBase + int2(1, 1), int2(0, 0), maxOut), 0)).rgb, effectiveHdr);
    float3 minP = min(min(p00, p10), min(p01, p11));
    float3 maxP = max(max(p00, p10), max(p01, p11));
    return clamp(result, minP, maxP);
}

float SampleHistY(float2 uv, bool effectiveHdr) {
    float3 rgb = g_HistoryColor.SampleLevel(g_LinearClamp, clamp(uv, 0.0f, 1.0f), 0.0f).rgb;
    return RGBToYCoCg(TonemapForward(rgb, effectiveHdr)).x;
}
)" R"(
#ifndef EDPE_NO_LDS
groupshared float3 gsResYcc[100];
groupshared float  gsResAlpha[100];
groupshared float  gsPatchDiv[25];
#endif

[numthreads(8, 8, 1)]
void cs_taa_resolve(uint3 dtid : SV_DispatchThreadID, uint3 gtid : SV_GroupThreadID, uint3 gid : SV_GroupID, uint gi : SV_GroupIndex) {
    int2 px = int2(dtid.xy);
    int2 maxOutPx = int2(outputRes.xy) - 1;

    bool effectiveHdr   = (extraParams.x > 0.5f);
    bool hasPrevPrepass = (extraParams.y > 0.5f);
    bool hasPatchDiv    = (extraParams.z > 0.5f);
    bool isSr           = (outputRes.x > renderRes.x + 0.5f) || (outputRes.y > renderRes.y + 0.5f);

    int2 maxRenderPx = int2(renderRes.xy) - 1;
    int2 quarterDims = (int2(renderRes.xy) + 3) / 4;
    int2 quarterMax = max(quarterDims - 1, int2(0, 0));
#ifndef EDPE_NO_LDS
    bool useLds = (renderRes.x <= outputRes.x + 0.5f) && (renderRes.y <= outputRes.y + 0.5f);
    float2 grpMinUV = (float2(gid.xy * 8u) + 0.5f) * outputRes.zw;
    int2 grpMinRenderPx = clamp(int2(floor(grpMinUV * renderRes.xy + jitterAndAlpha.xy)), int2(0, 0), maxRenderPx);
    int2 ldsTileOrigin = grpMinRenderPx - int2(1, 1);
    int2 pdTileOrigin = (grpMinRenderPx >> 2) - int2(1, 1);

    // Explicit 2-step LDS load avoids [unroll] on runtime SV_GroupIndex bounds (Issue #33).
    if (useLds) {
        int2 lp0 = clamp(ldsTileOrigin + int2(gi % 10u, gi / 10u), int2(0, 0), maxRenderPx);
        float4 rawS0 = g_CurrColor.Load(int3(lp0, 0));
        gsResYcc[gi] = RGBToYCoCg(TonemapForward(rawS0.rgb, effectiveHdr));
        gsResAlpha[gi] = rawS0.a;
        uint li1 = gi + 64u;
        if (li1 < 100u) {
            int2 lp1 = clamp(ldsTileOrigin + int2(li1 % 10u, li1 / 10u), int2(0, 0), maxRenderPx);
            float4 rawS1 = g_CurrColor.Load(int3(lp1, 0));
            gsResYcc[li1] = RGBToYCoCg(TonemapForward(rawS1.rgb, effectiveHdr));
            gsResAlpha[li1] = rawS1.a;
        }
        [branch]
        if (hasPatchDiv) {
            if (gi < 25u) {
                int2 pdp = clamp(pdTileOrigin + int2(gi % 5u, gi / 5u), int2(0, 0), quarterMax);
                gsPatchDiv[gi] = g_PatchDiv.Load(int3(pdp, 0));
            }
        }
    }
    GroupMemoryBarrierWithGroupSync();
#endif

    if (px.x > maxOutPx.x || px.y > maxOutPx.y) {
        return;
    }

    float2 currUV = (float2(px) + 0.5f) * outputRes.zw;

    // Map output pixel into render space (works for both 1.0x native and renderScale < 1.0).
    // In EDPE, projection shifted geometry by +jitterPx in render pixels.
    float2 renderPos = currUV * renderRes.xy + jitterAndAlpha.xy;
    float2 baseRenderTexel = floor(renderPos) + 0.5f;
    float2 fracOffset = renderPos - baseRenderTexel;
    int2 baseRenderPx = clamp(int2(floor(renderPos)), int2(0, 0), maxRenderPx);
    int2 renderPx = clamp(int2(floor(currUV * renderRes.xy)), int2(0, 0), maxRenderPx);

    float2 mvUV = g_PrepassMv.Load(int3(renderPx, 0));
    float4 meta = g_PrepassMeta.Load(int3(renderPx, 0));
    float  disocc = meta.x;
    float  thin = meta.y;

    uint resFlags = uint(gammaAndReset.w + 0.5f);
    bool hasClass    = (resFlags & 1u) != 0u;
    bool hasReactive = (resFlags & 2u) != 0u;

    uint  mClass   = hasClass ? uint(meta.w * 16.0f) : 1u;
    float reactive = hasReactive ? meta.z : 0.0f;

    float2 mvPxOut = mvUV * outputRes.xy;
    float  velMagPx = length(mvPxOut);

    // Unvectored-motion 2D patch divergence (0 on 1px static/panning wires, high on moving objects)
    float patchDiv = 0.0f;
    [branch]
    if (hasPatchDiv) {
    if (!(hasClass && mClass == kClassCockpitStatic)) {
        int2 qp = clamp(int2(floor(renderPos * 0.25f)), int2(0, 0), quarterMax);
        float dC, dL, dR, dU, dD;
#ifndef EDPE_NO_LDS
        int2 relQ = qp - pdTileOrigin;
        if (useLds && relQ.x >= 1 && relQ.x <= 3 && relQ.y >= 1 && relQ.y <= 3) {
            dC = gsPatchDiv[relQ.y * 5 + relQ.x];
            dL = gsPatchDiv[relQ.y * 5 + (relQ.x - 1)];
            dR = gsPatchDiv[relQ.y * 5 + (relQ.x + 1)];
            dU = gsPatchDiv[(relQ.y - 1) * 5 + relQ.x];
            dD = gsPatchDiv[(relQ.y + 1) * 5 + relQ.x];
        } else
#endif
        {
            dC = g_PatchDiv.Load(int3(qp, 0));
            dL = g_PatchDiv.Load(int3(clamp(qp + int2(-1, 0), int2(0, 0), quarterMax), 0));
            dR = g_PatchDiv.Load(int3(clamp(qp + int2( 1, 0), int2(0, 0), quarterMax), 0));
            dU = g_PatchDiv.Load(int3(clamp(qp + int2( 0,-1), int2(0, 0), quarterMax), 0));
            dD = g_PatchDiv.Load(int3(clamp(qp + int2( 0, 1), int2(0, 0), quarterMax), 0));
        }
        float patch2D = min(max(dL, dR), max(dU, dD));
        float patchScore = min(dC, patch2D);
        patchDiv = smoothstep(0.075f, 0.20f, patchScore);
    }
    }

    // 1. 3x3 current-frame neighborhood in YCoCg + separable exp2 jitter-aware filter
    float3 m1 = 0.0f;
    float3 m2 = 0.0f;
    float3 min3x3   =  1e9f;
    float3 max3x3   = -1e9f;
    float3 minCross =  1e9f;
    float3 maxCross = -1e9f;

    float3 filteredCurr = 0.0f;
    float  filterWsum   = 0.0f;
    float3 centerYCoCg  = 0.0f;
    float3 dejitX = 0.0f, dejitY = 0.0f, dejitXY = 0.0f;
    float  centerAlpha  = 1.0f;

    float filterSigma = lerp(0.47f, 0.44f, saturate(velMagPx * 0.25f + disocc + patchDiv));
    float negInv = -1.44269504f * rcp(2.0f * filterSigma * filterSigma);
    float wx[3];
    wx[0] = exp2((-1.0f - fracOffset.x) * (-1.0f - fracOffset.x) * negInv);
    wx[1] = exp2((-fracOffset.x) * (-fracOffset.x) * negInv);
    wx[2] = exp2(( 1.0f - fracOffset.x) * ( 1.0f - fracOffset.x) * negInv);
    float wy[3];
    wy[0] = exp2((-1.0f - fracOffset.y) * (-1.0f - fracOffset.y) * negInv);
    wy[1] = exp2((-fracOffset.y) * (-fracOffset.y) * negInv);
    wy[2] = exp2(( 1.0f - fracOffset.y) * ( 1.0f - fracOffset.y) * negInv);
    int dSignX = (fracOffset.x >= 0.0f) ? 1 : -1;
    int dSignY = (fracOffset.y >= 0.0f) ? 1 : -1;

#ifndef EDPE_NO_LDS
    if (useLds) {
        int2 relRender = clamp(baseRenderPx - ldsTileOrigin, int2(1, 1), int2(8, 8));
        centerAlpha = gsResAlpha[relRender.y * 10 + relRender.x];
        centerYCoCg = gsResYcc[relRender.y * 10 + relRender.x];
        dejitX  = gsResYcc[relRender.y * 10 + (relRender.x + dSignX)];
        dejitY  = gsResYcc[(relRender.y + dSignY) * 10 + relRender.x];
        dejitXY = gsResYcc[(relRender.y + dSignY) * 10 + (relRender.x + dSignX)];
        [unroll]
        for (int dy = -1; dy <= 1; ++dy) {
            float wyv = wy[dy + 1];
            int rowBase = (relRender.y + dy) * 10 + relRender.x;
            [unroll]
            for (int dx = -1; dx <= 1; ++dx) {
                float3 ycc = gsResYcc[rowBase + dx];
                m1 += ycc;
                m2 += ycc * ycc;
                min3x3 = min(min3x3, ycc);
                max3x3 = max(max3x3, ycc);
                if (abs(dx) + abs(dy) <= 1) {
                    minCross = min(minCross, ycc);
                    maxCross = max(maxCross, ycc);
                }
                float w = wx[dx + 1] * wyv;
                filteredCurr += ycc * w;
                filterWsum   += w;
            }
        }
    } else
#endif
    {
        [loop]
        for (int dy = -1; dy <= 1; ++dy) {
            float wyv = wy[dy + 1];
            [loop]
            for (int dx = -1; dx <= 1; ++dx) {
                int2 sp = clamp(baseRenderPx + int2(dx, dy), int2(0, 0), maxRenderPx);
                float4 rawSample = g_CurrColor.Load(int3(sp, 0));
                if (dx == 0 && dy == 0) {
                    centerAlpha = rawSample.a;
                }
                float3 ycc = RGBToYCoCg(TonemapForward(rawSample.rgb, effectiveHdr));
                if (dx == 0 && dy == 0) centerYCoCg = ycc;
                if (dx == dSignX && dy == 0) dejitX = ycc;
                if (dx == 0 && dy == dSignY) dejitY = ycc;
                if (dx == dSignX && dy == dSignY) dejitXY = ycc;
                m1 += ycc;
                m2 += ycc * ycc;
                min3x3 = min(min3x3, ycc);
                max3x3 = max(max3x3, ycc);
                if (abs(dx) + abs(dy) <= 1) {
                    minCross = min(minCross, ycc);
                    maxCross = max(maxCross, ycc);
                }
                float w = wx[dx + 1] * wyv;
                filteredCurr += ycc * w;
                filterWsum   += w;
            }
        }
    }

    float dejitFx = abs(fracOffset.x);
    float dejitFy = abs(fracOffset.y);
    float3 dejitBilinear = lerp(lerp(centerYCoCg, dejitX, dejitFx), lerp(dejitY, dejitXY, dejitFx), dejitFy);

    filteredCurr = clamp(filteredCurr * rcp(max(filterWsum, 1e-5f)), min3x3, max3x3);
    // Under disocclusion/motion/patchDiv (high alpha), enforce exact bilinear subpixel dejitter
    // so current-frame Halton offset never leaks as visible edge wobble.
    float exactDejitW = saturate(disocc + patchDiv + saturate((velMagPx - 0.35f) * 0.25f));
    filteredCurr = lerp(filteredCurr, dejitBilinear, exactDejitW);

    // Global reset (scene_cut / teleport / resize / phase change / GuiFocus 6..9)
    if (gammaAndReset.z > 0.5f) {
        float3 outRgb = TonemapInverse(YCoCgToRGB(filteredCurr), effectiveHdr);
        g_OutColor[px] = float4(outRgb, centerAlpha);
        g_OutAux[px]   = float4(1.0f / 64.0f, 0.0f, 0.0f, 0.0f);
        return;
    }

    // 2. History fetch: exact center bypass in static/cockpit, Catmull-Rom in motion
    float2 prevUV = currUV + mvUV;
    bool offscreen = any(prevUV < 0.0f) || any(prevUV > 1.0f);
    bool skipHistory = offscreen || (disocc >= 0.999f);

    float3 histTm;
    float4 prevAux;
    float  prevSamples = 0.0f;
    bool isExactStatHistory = !skipHistory && ((hasClass && mClass == kClassCockpitStatic) || velMagPx < 0.05f);
    if (skipHistory) {
        histTm  = YCoCgToRGB(filteredCurr);
        prevAux = float4(0.0f, 0.0f, 0.0f, 0.0f);
        prevSamples = 0.0f;
        disocc  = 1.0f;
    } else if (isExactStatHistory) {
        histTm  = TonemapForward(g_HistoryColor.Load(int3(px, 0)).rgb, effectiveHdr);
        prevAux = g_HistoryAux.Load(int3(px, 0));
        prevSamples = prevAux.x * 64.0f;
    } else {
        histTm  = SampleHistoryCatmullRom(prevUV, effectiveHdr);
        prevAux = g_HistoryAux.SampleLevel(g_LinearClamp, prevUV, 0.0f);
        prevSamples = prevAux.x * 64.0f;
        if (velMagPx > 0.85f) {
            // Point-min sampleCount across 2x2 footprint in faster motion (>0.85px) so high history counts
            // never bleed across silhouettes, while sub-pixel (<0.85px) thin features keep their count.
            int2 auxBase = int2(floor(prevUV * outputRes.xy - 0.5f));
            float2 auxGatherUV = (float2(auxBase) + 1.0f) * outputRes.zw;
            float4 s4 = g_HistoryAux.GatherRed(g_PointClamp, auxGatherUV);
            float minSamples = min(min(s4.x, s4.y), min(s4.z, s4.w)) * 64.0f;
            prevSamples = lerp(prevSamples, minSamples, saturate((velMagPx - 0.85f) * 2.0f));
        }
    }

    float3 histYCoCg = RGBToYCoCg(histTm);

    // Gate patchDiv by pixel mismatch and stationary emissive reactive by distance outside
    // the 3x3 spatial envelope so static AA edges & slow edges in mixed blocks stay smooth.
    float patchPixelDiff = abs(histYCoCg.x - filteredCurr.x) + 0.5f * length(histYCoCg.yz - filteredCurr.yz);
    patchDiv *= smoothstep(0.045f, 0.14f, patchPixelDiff);
    if (velMagPx < 0.25f && disocc < 0.05f && reactive < 0.96f &&
        !(hasClass && (mClass == kClassOffscreenFG || mClass == kClassReset))) {
        float outsideBox = length(max(0.0f, min3x3 - histYCoCg) + max(0.0f, histYCoCg - max3x3));
        reactive *= smoothstep(0.025f, 0.10f, outsideBox);
    }

    float prevLockLife    = prevAux.y;
    float prevOsc         = prevAux.z;

    // 3. 2D Vector velocity shock + Thin-feature lock update
    float velShock = 0.0f;
    [branch]
    if (hasPrevPrepass) {
        if (!skipHistory) {
            float2 prevMvUV;
            if (isExactStatHistory && !isSr) {
                prevMvUV = g_PrevPrepassMv.Load(int3(renderPx, 0));
            } else {
                prevMvUV = g_PrevPrepassMv.SampleLevel(g_PointClamp, clamp(prevUV, 0.0f, 1.0f), 0.0f);
            }
            float velDelta = length(mvPxOut - prevMvUV * outputRes.xy);
            velShock = saturate((velDelta - 1.25f) * 0.25f);
        }
    }

    bool isSkyPixel = hasClass && (mClass == kClassSky);
    float stationaryWeight = saturate(1.0f - velMagPx * 4.0f);
    float skyKillLock = isSkyPixel
        ? saturate(smoothstep(0.65f, 0.85f, velMagPx) +
                   smoothstep(0.05f, 0.12f, reactive) +
                   smoothstep(0.05f, 0.12f, patchDiv) +
                   smoothstep(0.05f, 0.15f, velShock))
        : 0.0f;
    float killLock = saturate(disocc + reactive * 1.5f + velShock + patchDiv * 1.5f + skyKillLock);
    float lockLife = max(prevLockLife * 0.90f, thin) * (1.0f - killLock);

    // 4. Variance Clipping + Clip-Toward-Curr + Motion-Gated Instability
)" R"(
    float3 mean  = m1 / 9.0f;
    float3 sigma = sqrt(max(m2 / 9.0f - mean * mean, 0.0f));

    float gamma = gammaAndReset.x; // baseGamma
    gamma = lerp(gamma, 0.80f, saturate(velMagPx * 0.12f + reactive + velShock));
    gamma = lerp(gamma, 0.65f, patchDiv);
    gamma = lerp(gamma, gammaAndReset.y, lockLife * (1.0f - saturate(velMagPx * 0.20f + patchDiv * 2.0f)));
    float3 gammaVec = float3(gamma, lerp(gamma, max(gamma, 1.10f), patchDiv), lerp(gamma, max(gamma, 1.10f), patchDiv));

    float3 softMin = 0.5f * (min3x3 + minCross);
    float3 softMax = 0.5f * (max3x3 + maxCross);
    float3 varMin  = mean - gammaVec * sigma;
    float3 varMax  = mean + gammaVec * sigma;

    // Balance 3x3 diagonal corner retention in static scenes with cross-rounded clamping in motion.
    float softBoxWeight = lerp(0.45f, 1.0f, saturate(velMagPx * 0.25f + patchDiv));
    float3 boxMinEff = lerp(min3x3, softMin, softBoxWeight);
    float3 boxMaxEff = lerp(max3x3, softMax, softBoxWeight);

    float lockBoxExpand = lockLife * (1.0f - saturate(patchDiv * 2.0f));
    float3 clipMin = lerp(max(varMin, boxMinEff), varMin, lockBoxExpand);
    float3 clipMax = lerp(min(varMax, boxMaxEff), varMax, lockBoxExpand);
    if (patchDiv > 0.10f) {
        clipMin = max(clipMin, min3x3);
        clipMax = min(clipMax, max3x3);
    }

    float3 clipTarget = lerp(0.5f * (clipMin + clipMax), filteredCurr, saturate(patchDiv));
    float maUnit = 0.0f;
    float3 clippedHist = ClipAABBToward(clipMin, clipMax, clipTarget, histYCoCg, maUnit);

    // Gated by maUnit > 1.0 so unclipped pixels skip both neighbor shift probes and ridge loads.
    float statRidgeWeight = stationaryWeight * (1.0f - killLock);
    float neighborShifted = 0.0f;
    float histThinRidge = 0.0f;
    if (maUnit > 1.0f && statRidgeWeight > 0.0f && patchDiv < 0.10f) {
        float centerDrop = histYCoCg.x - centerYCoCg.x;
        float2 histBaseUv = isExactStatHistory ? currUV : prevUV;
        if (thin < 0.05f && abs(centerDrop) > 0.08f) {
            // Probe +-2..3 px only when neighbor lacked prior thin lock (nPrevLock < 0.05),
            // preventing false firing on static parallel railings spaced 2-3 px apart.
            static const int2 kShiftOffs[8] = {
                int2(-2, 0), int2(2, 0), int2(0, -2), int2(0, 2),
                int2(-3, 0), int2(3, 0), int2(0, -3), int2(0, 3)
            };
            [loop]
            for (int si = 0; si < 8; ++si) {
                int2 off = kShiftOffs[si];
                float2 hUv = histBaseUv + float2(off) * outputRes.zw;
                float nPrevLock = g_HistoryAux.SampleLevel(g_LinearClamp, clamp(hUv, 0.0f, 1.0f), 0.0f).y;
                if (nPrevLock < 0.05f) {
                    float hN = SampleHistY(hUv, effectiveHdr);
                    int2 sp = clamp(baseRenderPx + off, int2(0, 0), maxRenderPx);
                    float cN = RGBToYCoCg(TonemapForward(g_CurrColor.Load(int3(sp, 0)).rgb, effectiveHdr)).x;
                    float nGain = cN - hN;
                    if (nGain * centerDrop > 0.025f && abs(hN - centerYCoCg.x) < 0.06f) {
                        neighborShifted = 1.0f;
                        break;
                    }
                }
            }
        }

        if (neighborShifted > 0.5f) {
            killLock = 1.0f;
            lockLife = 0.0f;
            float3 tightMin = max(varMin, min3x3);
            float3 tightMax = min(varMax, max3x3);
            clippedHist = ClipAABBToward(tightMin, tightMax, filteredCurr, histYCoCg, maUnit);
        } else if (prevLockLife > 0.05f) {
            // Sub-pixel (<1px) stationary thin-ridge retention across missed Halton phases.
            float2 ht = outputRes.zw;
            float hL  = SampleHistY(histBaseUv + float2(-ht.x,  0.0f), effectiveHdr);
            float hR  = SampleHistY(histBaseUv + float2( ht.x,  0.0f), effectiveHdr);
            float hU  = SampleHistY(histBaseUv + float2( 0.0f, -ht.y), effectiveHdr);
            float hD  = SampleHistY(histBaseUv + float2( 0.0f,  ht.y), effectiveHdr);
            float hL2 = SampleHistY(histBaseUv + float2(-2.0f * ht.x, 0.0f), effectiveHdr);
            float hR2 = SampleHistY(histBaseUv + float2( 2.0f * ht.x, 0.0f), effectiveHdr);
            float hU2 = SampleHistY(histBaseUv + float2(0.0f, -2.0f * ht.y), effectiveHdr);
            float hD2 = SampleHistY(histBaseUv + float2(0.0f,  2.0f * ht.y), effectiveHdr);

            float ridgeX = max(0.0f, abs(histYCoCg.x - 0.5f * (hL + hR)) - 0.5f * abs(hL - hR));
            float ridgeY = max(0.0f, abs(histYCoCg.x - 0.5f * (hU + hD)) - 0.5f * abs(hU - hD));
            float ridge2X = max(
                min(max(0.0f, abs(histYCoCg.x - 0.5f * (hL2 + hR)) - 0.5f * abs(hL2 - hR)),
                    max(0.0f, abs(hL - 0.5f * (hL2 + hR)) - 0.5f * abs(hL2 - hR))),
                min(max(0.0f, abs(histYCoCg.x - 0.5f * (hL + hR2)) - 0.5f * abs(hL - hR2)),
                    max(0.0f, abs(hR - 0.5f * (hL + hR2)) - 0.5f * abs(hL - hR2))));
            float ridge2Y = max(
                min(max(0.0f, abs(histYCoCg.x - 0.5f * (hU2 + hD)) - 0.5f * abs(hU2 - hD)),
                    max(0.0f, abs(hU - 0.5f * (hU2 + hD)) - 0.5f * abs(hU2 - hD))),
                min(max(0.0f, abs(histYCoCg.x - 0.5f * (hU + hD2)) - 0.5f * abs(hU - hD2)),
                    max(0.0f, abs(hD - 0.5f * (hU + hD2)) - 0.5f * abs(hU - hD2))));
            float ridgeStr = max(max(ridgeX, ridgeY), 0.85f * max(ridge2X, ridge2Y));
            histThinRidge = saturate((ridgeStr - 0.006f) * 30.0f);
            clippedHist = lerp(clippedHist, histYCoCg, 0.98f * statRidgeWeight * histThinRidge);
            lockLife = max(lockLife, prevLockLife * 0.94f * histThinRidge * statRidgeWeight);
        }
    }

    // Motion-gated instability & thin-feature protection (extends smoothly through slow pan < 1.25 px/f).
    float slowThinWeight = saturate(1.0f - velMagPx * 0.8f);
    float thinProtect = saturate(max(lockLife * slowThinWeight, histThinRidge * statRidgeWeight) * 2.0f);

    float lumaDiff = abs(histYCoCg.x - centerYCoCg.x);
    bool quietStat = (velMagPx < 0.15f && patchDiv < 0.05f && neighborShifted < 0.5f);
    float excThresh = quietStat ? 3.20f : ((velMagPx > 0.05f && velMagPx < 0.75f) ? 2.40f : 1.65f);
    float clipDist = abs(histYCoCg.x - clippedHist.x) + 0.5f * length(histYCoCg.yz - clippedHist.yz);
    float significantClip = smoothstep(0.045f, 0.12f, clipDist);
    float clipExcursion = saturate((maUnit - excThresh) * 2.0f) * significantClip * (1.0f - thinProtect);
    float unvectoredFlag = saturate(patchDiv + neighborShifted + clipExcursion);
    float rawInstab = saturate((lumaDiff - 0.04f) * 6.0f) * (1.0f - disocc) * (1.0f - reactive) * (1.0f - unvectoredFlag);
    float oscillation = lerp(prevOsc * 0.85f, rawInstab, 0.35f) * (1.0f - unvectoredFlag);

    // 5. Progressive convergence + Resample-Blur Compensation + Clip Rejection
    float clipReject = saturate((maUnit - excThresh) * 0.45f) * significantClip * (1.0f - thinProtect);
    if (quietStat) {
        clipReject *= 0.25f;
    }
    float sampleDecay = saturate(disocc + reactive * 0.85f + patchDiv * 0.85f + neighborShifted * 0.85f + clipReject * 0.65f + velShock * 0.50f);
    float validSamples = prevSamples * (1.0f - sampleDecay);
    float newSamples   = min(validSamples + 1.0f, 64.0f);
    float convAlpha    = 1.0f / max(newSamples, 1.0f);

    float2 fPrev = abs(frac(prevUV * outputRes.xy - 0.5f) - 0.5f);
    float thinLockProt = saturate(max(lockLife, thin) * 2.0f);
    float resampleBlur = (velMagPx >= 0.25f) ? ((1.0f - 2.0f * min(fPrev.x, fPrev.y)) * (1.0f - thinLockProt)) : 0.0f;

    float motionBoost = saturate(reactive * 0.9f + velShock * 0.5f + velMagPx * 0.04f + resampleBlur * 0.55f);
    float minAlphaEff = lerp(jitterAndAlpha.z, jitterAndAlpha.w, motionBoost);
    minAlphaEff = max(minAlphaEff, max(max(patchDiv * 0.65f, neighborShifted * 0.65f), clipReject * 0.45f));

    float flickerDamp = lerp(1.0f, 0.25f,
        max(oscillation, max(lockLife, histThinRidge)) * (1.0f - saturate(killLock + clipReject + unvectoredFlag)));
    float alpha = max(convAlpha * lerp(1.0f, flickerDamp, saturate((newSamples - 6.0f) * 0.20f)),
                      max(minAlphaEff * flickerDamp, resampleBlur * 0.16f));

    // Edge-Aware Spatial AA fallback when history is thin (disocclusion / fast motion)
    float3 currForBlend = filteredCurr;
    if (newSamples < 2.5f) {
        float3 cT = 0.0f, cB = 0.0f, cL = 0.0f, cR = 0.0f;
        float gx = 0.0f, gy = 0.0f;
#ifndef EDPE_NO_LDS
        if (useLds) {
            int2 relRender = clamp(baseRenderPx - ldsTileOrigin, int2(1, 1), int2(8, 8));
            float yTL = gsResYcc[(relRender.y - 1) * 10 + (relRender.x - 1)].x;
            cT        = gsResYcc[(relRender.y - 1) * 10 +  relRender.x     ];
            float yTR = gsResYcc[(relRender.y - 1) * 10 + (relRender.x + 1)].x;
            cL        = gsResYcc[ relRender.y      * 10 + (relRender.x - 1)];
            cR        = gsResYcc[ relRender.y      * 10 + (relRender.x + 1)];
            float yBL = gsResYcc[(relRender.y + 1) * 10 + (relRender.x - 1)].x;
            cB        = gsResYcc[(relRender.y + 1) * 10 +  relRender.x     ];
            float yBR = gsResYcc[(relRender.y + 1) * 10 + (relRender.x + 1)].x;
            gx = (yTR + 2.0f * cR.x + yBR) - (yTL + 2.0f * cL.x + yBL);
            gy = (yBL + 2.0f * cB.x + yBR) - (yTL + 2.0f * cT.x + yTR);
        } else
#endif
        {
            float yTL = 0.0f, yTR = 0.0f, yBL = 0.0f, yBR = 0.0f;
            [loop]
            for (int sy = -1; sy <= 1; ++sy) {
                [loop]
                for (int sx = -1; sx <= 1; ++sx) {
                    if (sx == 0 && sy == 0) continue;
                    int2 sp = clamp(baseRenderPx + int2(sx, sy), int2(0, 0), maxRenderPx);
                    float3 ycc = RGBToYCoCg(TonemapForward(g_CurrColor.Load(int3(sp, 0)).rgb, effectiveHdr));
                    if (sy == -1 && sx == -1) yTL = ycc.x;
                    else if (sy == -1 && sx == 0) cT = ycc;
                    else if (sy == -1 && sx == 1) yTR = ycc.x;
                    else if (sy == 0 && sx == -1) cL = ycc;
                    else if (sy == 0 && sx == 1) cR = ycc;
                    else if (sy == 1 && sx == -1) yBL = ycc.x;
                    else if (sy == 1 && sx == 0) cB = ycc;
                    else if (sy == 1 && sx == 1) yBR = ycc.x;
                }
            }
            gx = (yTR + 2.0f * cR.x + yBR) - (yTL + 2.0f * cL.x + yBL);
            gy = (yBL + 2.0f * cB.x + yBR) - (yTL + 2.0f * cT.x + yTR);
        }
        float edgeMag = sqrt(gx * gx + gy * gy);
        if (edgeMag > 0.08f) {
            bool horizEdge = abs(gy) >= abs(gx);
            float3 tA = horizEdge ? cL : cT;
            float3 tB = horizEdge ? cR : cB;
            float3 tangentAvg = 0.5f * (tA + tB);
            float aaWeight = 0.28f * saturate((2.5f - newSamples) * 0.67f) * saturate((edgeMag - 0.08f) * 3.0f);
            currForBlend = lerp(currForBlend, tangentAvg, aaWeight);
        }
    }

    if (disocc > 0.95f) {
        alpha = 1.0f;
    }

    // Preserve isolated 1px sky-star impulses: avoid 3x3 Gaussian blur attenuation and
    // replenish subpixel Catmull-Rom peak loss without affecting non-sky or multi-pixel HDR.
    float skyStarProtect = isSkyPixel ? saturate(thin * (1.0f - killLock) * 1.25f) : 0.0f;
    if (skyStarProtect > 0.0f) {
        currForBlend = lerp(currForBlend, centerYCoCg, skyStarProtect);
        if (centerYCoCg.x > clippedHist.x) {
            alpha = max(alpha, 0.72f * skyStarProtect);
        }
    }

    float3 resolvedYCoCg = lerp(clippedHist, currForBlend, saturate(alpha));
    float3 outRgb = TonemapInverse(YCoCgToRGB(resolvedYCoCg), effectiveHdr);

#ifndef EDPE_TAA_SDR
    if (!all(abs(outRgb) <= 3.402823e38f)) {
        float3 fallbackRgb = g_CurrColor.Load(int3(renderPx, 0)).rgb;
        outRgb = !all(abs(fallbackRgb) <= 3.402823e38f) ? float3(0.0f, 0.0f, 0.0f) : max(fallbackRgb, 0.0f);
    }
#endif

    g_OutColor[px] = float4(outRgb, centerAlpha);
    g_OutAux[px]   = float4(newSamples * (1.0f / 64.0f), lockLife, oscillation, 0.0f);
}
)";

// ============================================================================
// EDPE TAAv2 - Pass 3: Instability-Aware Post-RCAS (Outside History Loop)
// Performs CAS weights in Peak-Karis normalized space; reaches exact 0 at effSharp == 0.
// ============================================================================
inline constexpr char kTaaPostRcasShader[] = R"(
cbuffer RcasCB : register(b0) {
    float2 g_Resolution;
    float  g_Sharpness;
    float  g_EffectiveHdr;
};

Texture2D<float4>   g_TaaColor : register(t0);
Texture2D<float4>   g_TaaAux   : register(t1); // R = sampleCount, G = lockLife, B = oscillation
RWTexture2D<float4> g_OutFinal : register(u0);

// Universal Peak-Karis compression for Post-RCAS (identical for LDR and HDR).
float3 TonemapForward(float3 rgb, bool effectiveHdr) {
#ifdef EDPE_TAA_SDR
    float peak = max(rgb.r, max(rgb.g, rgb.b));
    return rgb * rcp(1.0f + peak);
#else
    rgb = !all(abs(rgb) <= 3.402823e38f) ? float3(0.0f, 0.0f, 0.0f) : max(rgb, 0.0f);
    float peak = max(rgb.r, max(rgb.g, rgb.b));
    return rgb / (1.0f + peak);
#endif
}

float3 TonemapInverse(float3 tm, bool effectiveHdr) {
#ifdef EDPE_TAA_SDR
    float peak = max(tm.r, max(tm.g, tm.b));
    return saturate(tm * rcp(max(1.0f - peak, 1.0f / 65504.0f)));
#else
    tm = !all(abs(tm) <= 3.402823e38f) ? float3(0.0f, 0.0f, 0.0f) : max(tm, 0.0f);
    float peak = max(tm.r, max(tm.g, tm.b));
    float3 rgb = tm / max(1.0f - peak, 1.0f / 65504.0f);
    return min(rgb, float3(65024.0f, 65024.0f, 64512.0f));
#endif
}

#ifndef EDPE_NO_LDS
groupshared float4 gsRcasTmA[100];
#endif

[numthreads(8, 8, 1)]
void cs_taa_post_rcas(uint3 dtid : SV_DispatchThreadID, uint3 gtid : SV_GroupThreadID, uint3 gid : SV_GroupID, uint gi : SV_GroupIndex) {
    int2 px = int2(dtid.xy);
    int2 maxPx = int2(g_Resolution) - 1;
    bool effectiveHdr = (g_EffectiveHdr > 0.5f);

    if (g_Sharpness <= 1e-4f) {
        if (px.x <= maxPx.x && px.y <= maxPx.y) {
            g_OutFinal[px] = g_TaaColor.Load(int3(px, 0));
        }
        return;
    }

#ifndef EDPE_NO_LDS
    int2 tileOrigin = int2(gid.xy * 8u) - int2(1, 1);
    // Explicit 2-step LDS load avoids [unroll] on runtime SV_GroupIndex bounds (Issue #33).
    {
        int2 lp0 = clamp(tileOrigin + int2(gi % 10u, gi / 10u), int2(0, 0), maxPx);
        float4 raw0 = g_TaaColor.Load(int3(lp0, 0));
        gsRcasTmA[gi] = float4(TonemapForward(raw0.rgb, effectiveHdr), raw0.a);
        uint li1 = gi + 64u;
        if (li1 < 100u) {
            int2 lp1 = clamp(tileOrigin + int2(li1 % 10u, li1 / 10u), int2(0, 0), maxPx);
            float4 raw1 = g_TaaColor.Load(int3(lp1, 0));
            gsRcasTmA[li1] = float4(TonemapForward(raw1.rgb, effectiveHdr), raw1.a);
        }
    }
    GroupMemoryBarrierWithGroupSync();
#endif

    if (px.x > maxPx.x || px.y > maxPx.y) {
        return;
    }

#ifndef EDPE_NO_LDS
    int lx = int(gtid.x) + 1;
    int ly = int(gtid.y) + 1;
    float4 cTmA = gsRcasTmA[ly * 10 + lx];
    float3 cTm = cTmA.rgb;
    float3 nTm = gsRcasTmA[(ly - 1) * 10 + lx].rgb;
    float3 sTm = gsRcasTmA[(ly + 1) * 10 + lx].rgb;
    float3 wTm = gsRcasTmA[ly * 10 + (lx - 1)].rgb;
    float3 eTm = gsRcasTmA[ly * 10 + (lx + 1)].rgb;
    float centerA = cTmA.a;
#else
    float4 center = g_TaaColor.Load(int3(px, 0));
    float centerA = center.a;
    float3 cTm = TonemapForward(center.rgb, effectiveHdr);
    float3 nTm = TonemapForward(g_TaaColor.Load(int3(clamp(px + int2( 0, -1), int2(0, 0), maxPx), 0)).rgb, effectiveHdr);
    float3 sTm = TonemapForward(g_TaaColor.Load(int3(clamp(px + int2( 0,  1), int2(0, 0), maxPx), 0)).rgb, effectiveHdr);
    float3 wTm = TonemapForward(g_TaaColor.Load(int3(clamp(px + int2(-1,  0), int2(0, 0), maxPx), 0)).rgb, effectiveHdr);
    float3 eTm = TonemapForward(g_TaaColor.Load(int3(clamp(px + int2( 1,  0), int2(0, 0), maxPx), 0)).rgb, effectiveHdr);
#endif

    float4 aux = g_TaaAux.Load(int3(px, 0));
    float sampleGate = saturate((aux.x * 64.0f - 1.0f) * 0.25f + 0.20f);
    float effSharp = saturate(g_Sharpness) * (1.0f - saturate(aux.z * 1.25f)) * sampleGate;

    float3 minRGB = min(cTm, min(min(nTm, sTm), min(wTm, eTm)));
    float3 maxRGB = max(cTm, max(max(nTm, sTm), max(wTm, eTm)));
    float3 amp    = saturate(min(minRGB, 2.0f - maxRGB) * rcp(max(maxRGB, 1e-4f)));
    float  peak   = -0.20f * effSharp;
    float3 weight = sqrt(amp) * peak;

    float3 sharpenedTm = saturate((cTm + (nTm + sTm + wTm + eTm) * weight) * rcp(max(1.0f + 4.0f * weight, 1e-4f)));
    float3 outRgb = TonemapInverse(sharpenedTm, effectiveHdr);
#ifndef EDPE_TAA_SDR
    if (!all(abs(outRgb) <= 3.402823e38f)) {
#ifndef EDPE_NO_LDS
        float3 fallback = TonemapInverse(cTm, effectiveHdr);
        outRgb = !all(abs(fallback) <= 3.402823e38f) ? float3(0.0f, 0.0f, 0.0f) : max(fallback, 0.0f);
#else
        outRgb = !all(abs(center.rgb) <= 3.402823e38f) ? float3(0.0f, 0.0f, 0.0f) : max(center.rgb, 0.0f);
#endif
    }
#endif
    g_OutFinal[px] = float4(outRgb, centerA);
}
)";

// ============================================================================
// EDPE TAAv2 - Display Blit (with Inline Post-RCAS) & Read-Only Debug Views (1..4)
// Supports arbitrary destination RTV formats and DEV debug visualizations
// without ever modifying historyTexture_ or historyAuxTex_.
// ============================================================================
inline constexpr char kTaaBlitShader[] = R"(
cbuffer BlitCB : register(b0) {
    float4 outputRes;  // x: outW, y: outH, z: 1/outW, w: 1/outH
    uint4  debugInfo;  // x: debugView (0=Off, 1=Disocclusion, 2=ThinFeatureLock, 3=LumaInstability, 4=SampleCount)
    float4 rcasParams; // x: rcasSharpness, y: effectiveHdr (0/1), zw: unused
};

Texture2D<float4>   g_DisplayColor : register(t0);
Texture2D<float4>   g_Aux          : register(t1);
Texture2D<float4>   g_PrepassMeta  : register(t2);
RWTexture2D<float4> g_OutDebug     : register(u0);

SamplerState g_PointClamp : register(s0);

struct VSOut {
    float4 pos : SV_Position;
    float2 uv  : TEXCOORD0;
};

VSOut vs_taa_blit(uint id : SV_VertexID) {
    VSOut o;
    float2 corner = float2((id << 1) & 2, id & 2);
    o.pos = float4(corner * float2(2.0f, -2.0f) + float2(-1, 1), 0.0f, 1.0f);
    o.uv = corner;
    return o;
}

// Universal Peak-Karis compression for inline Post-RCAS in ps_taa_blit (identical for LDR and HDR).
float3 TonemapForwardBlit(float3 rgb) {
#ifdef EDPE_TAA_SDR
    float peak = max(rgb.r, max(rgb.g, rgb.b));
    return rgb * rcp(1.0f + peak);
#else
    rgb = !all(abs(rgb) <= 3.402823e38f) ? float3(0.0f, 0.0f, 0.0f) : max(rgb, 0.0f);
    float peak = max(rgb.r, max(rgb.g, rgb.b));
    return rgb / (1.0f + peak);
#endif
}

float3 TonemapInverseBlit(float3 tm) {
#ifdef EDPE_TAA_SDR
    float peak = max(tm.r, max(tm.g, tm.b));
    return saturate(tm * rcp(max(1.0f - peak, 1.0f / 65504.0f)));
#else
    tm = !all(abs(tm) <= 3.402823e38f) ? float3(0.0f, 0.0f, 0.0f) : max(tm, 0.0f);
    float peak = max(tm.r, max(tm.g, tm.b));
    float3 rgb = tm / max(1.0f - peak, 1.0f / 65504.0f);
    return min(rgb, float3(65024.0f, 65024.0f, 64512.0f));
#endif
}

float4 applyInlinePostRcas(int2 px, int2 maxPx, float sharpness) {
    float4 center = g_DisplayColor.Load(int3(px, 0));
    float4 aux = g_Aux.Load(int3(px, 0));
    float sampleGate = saturate((aux.x * 64.0f - 1.0f) * 0.25f + 0.20f);
    float effSharp = saturate(sharpness) * (1.0f - saturate(aux.z * 1.25f)) * sampleGate;
    if (effSharp <= 1e-4f) {
        return center;
    }

    float3 cTm = TonemapForwardBlit(center.rgb);
    float3 nTm = TonemapForwardBlit(g_DisplayColor.Load(int3(clamp(px + int2( 0,-1), int2(0, 0), maxPx), 0)).rgb);
    float3 sTm = TonemapForwardBlit(g_DisplayColor.Load(int3(clamp(px + int2( 0, 1), int2(0, 0), maxPx), 0)).rgb);
    float3 wTm = TonemapForwardBlit(g_DisplayColor.Load(int3(clamp(px + int2(-1, 0), int2(0, 0), maxPx), 0)).rgb);
    float3 eTm = TonemapForwardBlit(g_DisplayColor.Load(int3(clamp(px + int2( 1, 0), int2(0, 0), maxPx), 0)).rgb);

    float3 minRGB = min(cTm, min(min(nTm, sTm), min(wTm, eTm)));
    float3 maxRGB = max(cTm, max(max(nTm, sTm), max(wTm, eTm)));
    float3 amp    = saturate(min(minRGB, 2.0f - maxRGB) * rcp(max(maxRGB, 1e-4f)));
    float  peak   = -0.20f * effSharp;
    float3 weight = sqrt(amp) * peak;

    float3 sharpenedTm = saturate((cTm + (nTm + sTm + wTm + eTm) * weight) * rcp(max(1.0f + 4.0f * weight, 1e-4f)));
    float3 outRgb = TonemapInverseBlit(sharpenedTm);
#ifndef EDPE_TAA_SDR
    if (!all(abs(outRgb) <= 3.402823e38f)) {
        outRgb = !all(abs(center.rgb) <= 3.402823e38f) ? float3(0.0f, 0.0f, 0.0f) : max(center.rgb, 0.0f);
    }
#endif
    return float4(outRgb, center.a);
}

float3 computeDebugColor(int2 px, float2 uv) {
    float3 baseCol = max(g_DisplayColor.Load(int3(px, 0)).rgb, 0.0f);
    float baseLuma = dot(baseCol, float3(0.2126f, 0.7152f, 0.0722f));
    float bg = (baseLuma / (1.0f + baseLuma)) * 0.25f;

    float4 aux = g_Aux.Load(int3(px, 0));
    float4 preMeta = g_PrepassMeta.SampleLevel(g_PointClamp, uv, 0.0f);

    if (debugInfo.x == 1u) {
        // 1 = Disocclusion (red/orange)
        float v = saturate(preMeta.x);
        return lerp(float3(bg, bg, bg), float3(1.0f, 0.15f, 0.05f), v);
    } else if (debugInfo.x == 2u) {
        // 2 = ThinFeatureLock (cyan/green)
        float v = saturate(aux.y);
        return lerp(float3(bg, bg, bg), float3(0.10f, 0.95f, 0.75f), v);
    } else if (debugInfo.x == 3u) {
        // 3 = LumaOscillation (magenta/amber)
        float v = saturate(aux.z);
        return lerp(float3(bg, bg, bg), float3(1.0f, 0.25f, 0.85f), v);
    } else if (debugInfo.x == 4u) {
        // 4 = SampleCount (red 0 -> yellow 0.5 -> green 1.0 over 1..16)
        float t = saturate((aux.x * 64.0f - 1.0f) / 15.0f);
        float3 lowMid = lerp(float3(0.95f, 0.10f, 0.10f), float3(0.95f, 0.85f, 0.10f), saturate(t * 2.0f));
        float3 midHi  = lerp(float3(0.95f, 0.85f, 0.10f), float3(0.10f, 0.90f, 0.25f), saturate((t - 0.5f) * 2.0f));
        float3 heat   = (t < 0.5f) ? lowMid : midHi;
        return lerp(float3(bg, bg, bg), heat, 0.85f);
    }
    return baseCol;
}

float4 ps_taa_blit(VSOut pin) : SV_Target {
    int2 maxPx = int2(outputRes.xy) - 1;
    int2 px = clamp(int2(pin.pos.xy), int2(0, 0), maxPx);
    if (debugInfo.x == 0u) {
        if (rcasParams.x > 1e-4f) {
            return applyInlinePostRcas(px, maxPx, rcasParams.x);
        }
        return g_DisplayColor.Load(int3(px, 0));
    }
    return float4(computeDebugColor(px, pin.uv), 1.0f);
}

[numthreads(8, 8, 1)]
void cs_taa_debug(uint3 dtid : SV_DispatchThreadID) {
    int2 px = int2(dtid.xy);
    int2 maxPx = int2(outputRes.xy) - 1;
    if (px.x > maxPx.x || px.y > maxPx.y) {
        return;
    }
    float2 uv = (float2(px) + 0.5f) * outputRes.zw;
    g_OutDebug[px] = float4(computeDebugColor(px, uv), 1.0f);
}
)";

// ============================================================================
// EDPE Classic Single-Pass TAA ("TAA")
// Lightweight baseline: 1 compute pass, bilinear history reprojection,
// 3x3 YCoCg variance clamp (gamma=1.0), fixed alpha blend, universal Peak-Karis
// with NaN/Inf/negative sanitization. No prepass, patchDiv, thin-feature lock,
// sky-star protection, reactive mask, or PostRCAS.
// Target: cs_5_0 (Direct3D 11, compiled with -O1 on Wine/Proton, -O3 on Windows)
// ============================================================================
inline constexpr char kBasicTaaResolveShader[] = R"(
cbuffer BasicTaaCB : register(b0) {
    float4 outputRes; // x: outW, y: outH, z: 1/outW, w: 1/outH
    float4 renderRes; // x: renW, y: renH, z: 1/renW, w: 1/renH
    float4 params;    // x: jitterX, y: jitterY, z: resetFlag, w: hasMotion
};

#ifdef EDPE_BASIC_TAA_INLINE_MV
cbuffer BasicTaaInlineMotionCB : register(b1) {
    float4 mRel0;
    float4 mRel1;
    float4 mRel2;
    float4 mInvProj;          // 2/w, -2/h, 1/now.scaleX, 1/now.scaleY
    float4 mPrevProjHalf;     // prev.scaleX*0.5*w, -prev.scaleY*0.5*h, 0.5*w, 0.5*h
    float4 mMotionInfo;       // depthB, celestialDepthThresh, minWeaponDepth, flags (bit0=hasStencil, bit1=clampCockpit)
    float4 mJitterAndCockpit; // jitterX, jitterY, minCockpitDepth, 0
};
#endif

Texture2D<float4>   g_CurrColor     : register(t0);
Texture2D<float4>   g_HistoryColor  : register(t1);
#ifdef EDPE_BASIC_TAA_INLINE_MV
Texture2D<float>    g_SceneDepth    : register(t2);
Texture2D<uint2>    g_SceneStencil  : register(t3);
#else
Texture2D<float2>   g_MotionVectors : register(t2);
#endif
RWTexture2D<float4> g_OutColor      : register(u0);

SamplerState g_LinearClamp : register(s0);

#ifdef EDPE_BASIC_TAA_INLINE_MV
float2 computeInlineBasicMv(int2 baseRenderPx) {
    float depth = g_SceneDepth.Load(int3(baseRenderPx, 0));
    float depthB = mMotionInfo.x;
    float celestialDepthThresh = mMotionInfo.y;
    float minWeaponDepth = mMotionInfo.z;
    uint mFlags = (uint)(mMotionInfo.w + 0.1f);
    bool hasStencil = (mFlags & 1u) != 0u;
    bool clampCockpit = (mFlags & 2u) != 0u;
    bool isSkyDepth = (depth <= 0.0f || depth > 1.0f || depth < celestialDepthThresh);

    [branch]
    if (hasStencil) {
    if (!isSkyDepth && (clampCockpit || depth > minWeaponDepth)) {
        uint st = g_SceneStencil.Load(int3(baseRenderPx, 0)).g;
        if (clampCockpit) {
            if ((st & 0x80u) != 0u && depth > mJitterAndCockpit.z) {
                return float2(0.0f, 0.0f);
            }
        } else {
            if ((st & 0x80u) == 0u && depth > minWeaponDepth) {
                return float2(0.0f, 0.0f);
            }
        }
    }
    }

    float2 rawPixel = (float2(baseRenderPx) + 0.5f) - mJitterAndCockpit.xy;
    float2 ndc = rawPixel * mInvProj.xy + float2(-1.0f, 1.0f);
    float2 mv = float2(0.0f, 0.0f);
    if (isSkyDepth) {
        float3 viewRay = float3(ndc * mInvProj.zw, 1.0f);
        float3 priorRay = float3(dot(mRel0.xyz, viewRay),
                                 dot(mRel1.xyz, viewRay),
                                 dot(mRel2.xyz, viewRay));
        if (priorRay.z <= 0.0f) {
            return float2(0.0f, 0.0f);
        }
        float2 priorPixel = priorRay.xy * rcp(priorRay.z) * mPrevProjHalf.xy + mPrevProjHalf.zw;
        mv = priorPixel - rawPixel;
    } else {
        float z = depthB / depth;
        float3 view = float3(ndc * mInvProj.zw * z, z);
        float3 prior = float3(dot(mRel0.xyz, view) + mRel0.w,
                              dot(mRel1.xyz, view) + mRel1.w,
                              dot(mRel2.xyz, view) + mRel2.w);
        if (prior.z <= 0.0f) {
            return float2(0.0f, 0.0f);
        }
        float2 priorPixel = prior.xy * rcp(prior.z) * mPrevProjHalf.xy + mPrevProjHalf.zw;
        mv = priorPixel - rawPixel;
    }
    return all(abs(mv) <= 3.402823e38f) ? clamp(mv, -65504.0f, 65504.0f) : float2(0.0f, 0.0f);
}
#endif

float3 BasicTonemapForward(float3 rgb) {
#ifdef EDPE_TAA_SDR
    float peak = max(rgb.r, max(rgb.g, rgb.b));
    return rgb * rcp(1.0f + peak);
#else
    rgb = !all(abs(rgb) <= 3.402823e38f) ? float3(0.0f, 0.0f, 0.0f) : max(rgb, 0.0f);
    float peak = max(rgb.r, max(rgb.g, rgb.b));
    return rgb / (1.0f + peak);
#endif
}

float3 BasicTonemapInverse(float3 tm) {
#ifdef EDPE_TAA_SDR
    float peak = max(tm.r, max(tm.g, tm.b));
    return saturate(tm * rcp(max(1.0f - peak, 1.0f / 65504.0f)));
#else
    tm = !all(abs(tm) <= 3.402823e38f) ? float3(0.0f, 0.0f, 0.0f) : max(tm, 0.0f);
    float peak = max(tm.r, max(tm.g, tm.b));
    float3 rgb = tm / max(1.0f - peak, 1.0f / 65504.0f);
    return min(rgb, float3(65024.0f, 65024.0f, 64512.0f));
#endif
}

float3 BasicRGBToYCoCg(float3 rgb) {
    float Y  =  0.25f * rgb.r + 0.5f * rgb.g + 0.25f * rgb.b;
    float Co =  0.50f * rgb.r                - 0.50f * rgb.b;
    float Cg = -0.25f * rgb.r + 0.5f * rgb.g - 0.25f * rgb.b;
    return float3(Y, Co, Cg);
}

float3 BasicYCoCgToRGB(float3 ycc) {
    float tmp = ycc.x - ycc.z;
    float r   = tmp + ycc.y;
    float g   = ycc.x + ycc.z;
    float b   = tmp - ycc.y;
    return max(float3(r, g, b), 0.0f);
}

#ifndef EDPE_NO_LDS
groupshared float3 gsBasicYcc[100];
groupshared float  gsBasicAlpha[100];
#endif

[numthreads(8, 8, 1)]
void cs_basic_taa_resolve(uint3 dtid : SV_DispatchThreadID, uint3 gid : SV_GroupID, uint gi : SV_GroupIndex) {
    int2 px = int2(dtid.xy);
    int2 maxOutPx = int2(outputRes.xy) - 1;
    int2 maxRenderPx = int2(renderRes.xy) - 1;

#ifndef EDPE_NO_LDS
    bool useLds = (renderRes.x <= outputRes.x + 0.5f) && (renderRes.y <= outputRes.y + 0.5f);
    float2 grpMinUV = (float2(gid.xy * 8u) + 0.5f) * outputRes.zw;
    int2 grpMinRenderPx = clamp(int2(floor(grpMinUV * renderRes.xy + params.xy)), int2(0, 0), maxRenderPx);
    int2 ldsTileOrigin = grpMinRenderPx - int2(1, 1);
    if (useLds) {
        int2 lp0 = clamp(ldsTileOrigin + int2(gi % 10u, gi / 10u), int2(0, 0), maxRenderPx);
        float4 raw0 = g_CurrColor.Load(int3(lp0, 0));
        gsBasicYcc[gi] = BasicRGBToYCoCg(BasicTonemapForward(raw0.rgb));
        gsBasicAlpha[gi] = raw0.a;
        uint li1 = gi + 64u;
        if (li1 < 100u) {
            int2 lp1 = clamp(ldsTileOrigin + int2(li1 % 10u, li1 / 10u), int2(0, 0), maxRenderPx);
            float4 raw1 = g_CurrColor.Load(int3(lp1, 0));
            gsBasicYcc[li1] = BasicRGBToYCoCg(BasicTonemapForward(raw1.rgb));
            gsBasicAlpha[li1] = raw1.a;
        }
    }
    GroupMemoryBarrierWithGroupSync();
#endif

    if (px.x > maxOutPx.x || px.y > maxOutPx.y) {
        return;
    }

    float2 currUV = (float2(px) + 0.5f) * outputRes.zw;
    // EDPE projection shifts geometry by +jitterPx in render pixels; sample at +jitterPx to dejitter.
    float2 renderPos = currUV * renderRes.xy + params.xy;
    float2 baseRenderTexel = floor(renderPos) + 0.5f;
    float2 fracOffset = renderPos - baseRenderTexel;
    int2 baseRenderPx = clamp(int2(floor(renderPos)), int2(0, 0), maxRenderPx);

    float3 m1 = 0.0f;
    float3 m2 = 0.0f;
    float3 min3x3 =  1e9f;
    float3 max3x3 = -1e9f;
    float3 cC = 0.0f, dejitX = 0.0f, dejitY = 0.0f, dejitXY = 0.0f;
    float centerAlpha = 1.0f;
#ifndef EDPE_TAA_SDR
    float3 centerRawRgb = 0.0f;
#endif
    int dSignX = (fracOffset.x >= 0.0f) ? 1 : -1;
    int dSignY = (fracOffset.y >= 0.0f) ? 1 : -1;

#ifndef EDPE_NO_LDS
    if (useLds) {
        int2 relRender = clamp(baseRenderPx - ldsTileOrigin, int2(1, 1), int2(8, 8));
        int cIdx = relRender.y * 10 + relRender.x;
        centerAlpha = gsBasicAlpha[cIdx];
        cC      = gsBasicYcc[cIdx];
        dejitX  = gsBasicYcc[cIdx + dSignX];
        dejitY  = gsBasicYcc[cIdx + dSignY * 10];
        dejitXY = gsBasicYcc[cIdx + dSignY * 10 + dSignX];
        [unroll]
        for (int dy = -1; dy <= 1; ++dy) {
            int rowBase = (relRender.y + dy) * 10 + relRender.x;
            [unroll]
            for (int dx = -1; dx <= 1; ++dx) {
                float3 ycc = gsBasicYcc[rowBase + dx];
                m1 += ycc;
                m2 += ycc * ycc;
                min3x3 = min(min3x3, ycc);
                max3x3 = max(max3x3, ycc);
            }
        }
#ifndef EDPE_TAA_SDR
        centerRawRgb = g_CurrColor.Load(int3(baseRenderPx, 0)).rgb;
#endif
    } else
#endif
    {
        float4 centerRaw = g_CurrColor.Load(int3(baseRenderPx, 0));
        centerAlpha = centerRaw.a;
#ifndef EDPE_TAA_SDR
        centerRawRgb = centerRaw.rgb;
#endif
        [loop]
        for (int dy = -1; dy <= 1; ++dy) {
            [loop]
            for (int dx = -1; dx <= 1; ++dx) {
                int2 sp = clamp(baseRenderPx + int2(dx, dy), int2(0, 0), maxRenderPx);
                float3 ycc = BasicRGBToYCoCg(BasicTonemapForward(g_CurrColor.Load(int3(sp, 0)).rgb));
                if (dx == 0 && dy == 0) cC = ycc;
                if (dx == dSignX && dy == 0) dejitX = ycc;
                if (dx == 0 && dy == dSignY) dejitY = ycc;
                if (dx == dSignX && dy == dSignY) dejitXY = ycc;
                m1 += ycc;
                m2 += ycc * ycc;
                min3x3 = min(min3x3, ycc);
                max3x3 = max(max3x3, ycc);
            }
        }
    }

    float dejitFx = abs(fracOffset.x);
    float dejitFy = abs(fracOffset.y);
    float3 dejitCurr = lerp(lerp(cC, dejitX, dejitFx), lerp(dejitY, dejitXY, dejitFx), dejitFy);

    if (params.z > 0.5f) {
        float3 outReset = BasicTonemapInverse(BasicYCoCgToRGB(dejitCurr));
        g_OutColor[px] = float4(outReset, centerAlpha);
        return;
    }

#ifdef EDPE_BASIC_TAA_INLINE_MV
    float2 mvPx = (params.w > 0.5f) ? computeInlineBasicMv(baseRenderPx) : float2(0.0f, 0.0f);
#else
    float2 mvPx = float2(0.0f, 0.0f);
    [branch]
    if (params.w > 0.5f) {
        mvPx = g_MotionVectors.Load(int3(baseRenderPx, 0));
    }
#endif
    float2 prevUV = currUV + mvPx * renderRes.zw;
    bool offscreen = any(prevUV < 0.0f) || any(prevUV > 1.0f);

    float3 resolvedYcc = dejitCurr;
    if (!offscreen) {
        float3 histYcc = BasicRGBToYCoCg(BasicTonemapForward(g_HistoryColor.SampleLevel(g_LinearClamp, prevUV, 0.0f).rgb));
        float3 mean  = m1 * (1.0f / 9.0f);
        float3 sigma = sqrt(max(m2 * (1.0f / 9.0f) - mean * mean, 0.0f));
        float3 clipMin = max(mean - sigma, min3x3);
        float3 clipMax = min(mean + sigma, max3x3);
        float3 clampedHist = clamp(histYcc, clipMin, clipMax);
        float alpha = (dot(mvPx, mvPx) > 0.25f) ? 0.12f : 0.08f;
        resolvedYcc = lerp(clampedHist, dejitCurr, alpha);
    }

    float3 outRgb = BasicTonemapInverse(BasicYCoCgToRGB(resolvedYcc));
#ifndef EDPE_TAA_SDR
    if (!all(abs(outRgb) <= 3.402823e38f)) {
        outRgb = !all(abs(centerRawRgb) <= 3.402823e38f) ? float3(0.0f, 0.0f, 0.0f) : max(centerRawRgb, 0.0f);
    }
#endif
    g_OutColor[px] = float4(outRgb, centerAlpha);
}
)";

} // namespace edpe
