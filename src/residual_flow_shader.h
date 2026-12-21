#pragma once

namespace edpe {

// ============================================================================
// EDPE Sparse Coarse-to-Fine Residual Optical Flow Shaders (cs_5_0, -O1 safe)
//
// Refines camera+depth base motion vectors with strictly confidence-gated
// residual screen-space displacement for moving unvectored world geometry
// (ships, SRVs, NPCs, station rings, animated parts) while protecting sky,
// static cockpit/weapon viewmodels, stationary sub-pixel lines, and flat areas.
// ============================================================================

inline constexpr char kRFlowPyr0Shader[] = R"(
// vkd3d-shader (Wine/Proton) lacks SM4 isfinite; NaN/Inf fail this compare. Works for scalars and vectors.
#define isfinite(x) (abs(x) <= 3.402823e38)
static const uint kClassSky           = 0u;
static const uint kClassCockpitStatic = 2u;
static const uint kClassDisoccluded   = 3u;
static const uint kClassWeapon        = 4u;
static const uint kClassCelestial     = 5u;
static const uint kClassOffscreenFG   = 6u;
static const uint kClassReset         = 7u;

cbuffer RFlowPyr0CB : register(b0) {
    float4 renderRes; // x: rW, y: rH, z: 1/rW, w: 1/rH
    float4 quarterRes;// x: qW, y: qH, z: 1/qW, w: 1/qH
    float4 flags;     // x: hasClass (0/1), yzw: unused
};

Texture2D<float4> g_CurrColor   : register(t0);
Texture2D<float>  g_CurrDepth   : register(t1);
Texture2D<uint>   g_MotionClass : register(t2);

RWTexture2D<float4>      g_OutLumaQ    : register(u0); // x: meanY, y: maxY-minY, z: repDepth, w: eligible (0/1)
RWTexture2D<unorm float> g_OutLumaFull : register(u1); // full-res Karis luma for per-pixel verification

float KarisLuma(float3 rgb) {
    rgb = max(rgb, 0.0f);
    float peak = max(rgb.r, max(rgb.g, rgb.b));
    float3 tm = rgb / (1.0f + peak);
    return dot(tm, float3(0.25f, 0.50f, 0.25f));
}

void accumDepthTap(float d, float fgThresh, inout int nearMaxCount, inout float bgSum, inout int bgCount) {
    if (d < 0.0f) return;
    if (d >= fgThresh) {
        ++nearMaxCount;
    } else if (d > 0.0f) {
        bgSum += d;
        ++bgCount;
    }
}

void accumDepthRow(float4 rowD, float fgThresh, inout int nearMaxCount, inout float bgSum, inout int bgCount) {
    accumDepthTap(rowD.x, fgThresh, nearMaxCount, bgSum, bgCount);
    accumDepthTap(rowD.y, fgThresh, nearMaxCount, bgSum, bgCount);
    accumDepthTap(rowD.z, fgThresh, nearMaxCount, bgSum, bgCount);
    accumDepthTap(rowD.w, fgThresh, nearMaxCount, bgSum, bgCount);
}

[numthreads(8, 8, 1)]
void cs_rflow_pyr0(uint3 dtid : SV_DispatchThreadID) {
    int2 qp = int2(dtid.xy);
    int2 qDims = int2(quarterRes.xy);
    if (qp.x >= qDims.x || qp.y >= qDims.y) {
        return;
    }

    bool hasClass = (flags.x > 0.5f);
    int2 rDims = int2(renderRes.xy);
    int2 basePx = qp * 4;

    float sumY = 0.0f;
    float minY = 1e9f;
    float maxY = -1e9f;
    float maxDepth = 0.0f;
    float minDepth = 1e9f;
    int validCount = 0;
    int eligCount = 0;

    // Keep [loop] and store loaded depths in 4 register vectors instead of an indexed local array:
    // avoids vkd3d-shader 1.19 compile hangs (Issue #33) while eliminating a second 4x4 depth pass.
    float4 dRow0 = float4(-1.0f, -1.0f, -1.0f, -1.0f);
    float4 dRow1 = float4(-1.0f, -1.0f, -1.0f, -1.0f);
    float4 dRow2 = float4(-1.0f, -1.0f, -1.0f, -1.0f);
    float4 dRow3 = float4(-1.0f, -1.0f, -1.0f, -1.0f);

    [loop]
    for (int dy = 0; dy < 4; ++dy) {
        float rd0 = -1.0f, rd1 = -1.0f, rd2 = -1.0f, rd3 = -1.0f;
        [loop]
        for (int dx = 0; dx < 4; ++dx) {
            int2 rp = basePx + int2(dx, dy);
            if (rp.x < rDims.x && rp.y < rDims.y) {
                float y = KarisLuma(g_CurrColor.Load(int3(rp, 0)).rgb);
                float d = g_CurrDepth.Load(int3(rp, 0));
                if (!isfinite(y)) y = 0.0f;
                if (!isfinite(d)) d = 0.0f;
                g_OutLumaFull[rp] = saturate(y);
                sumY += y;
                minY = min(minY, y);
                maxY = max(maxY, y);
                maxDepth = max(maxDepth, d);
                minDepth = min(minDepth, d);
                ++validCount;
                if (dx == 0) rd0 = d;
                else if (dx == 1) rd1 = d;
                else if (dx == 2) rd2 = d;
                else rd3 = d;

                bool ok = (d > 1e-6f);
                if (hasClass && ok) {
                    uint cls = g_MotionClass.Load(int3(rp, 0));
                    if (cls == kClassSky || cls == kClassCockpitStatic ||
                        cls == kClassDisoccluded ||
                        cls == kClassWeapon || cls == kClassCelestial ||
                        cls == kClassOffscreenFG || cls == kClassReset) {
                        ok = false;
                    }
                }
                if (ok) {
                    ++eligCount;
                }
            }
        }
        float4 rowD = float4(rd0, rd1, rd2, rd3);
        if (dy == 0) dRow0 = rowD;
        else if (dy == 1) dRow1 = rowD;
        else if (dy == 2) dRow2 = rowD;
        else dRow3 = rowD;
    }

    float repDepth = maxDepth;
    bool isThinSpike = false;
    bool isMixedDepth = false;
    if (validCount > 0 && maxDepth > max(minDepth * 1.35f, 1e-5f)) {
        int nearMaxCount = 0;
        float bgSum = 0.0f;
        int bgCount = 0;
        float fgThresh = maxDepth * 0.70f;
        accumDepthRow(dRow0, fgThresh, nearMaxCount, bgSum, bgCount);
        accumDepthRow(dRow1, fgThresh, nearMaxCount, bgSum, bgCount);
        accumDepthRow(dRow2, fgThresh, nearMaxCount, bgSum, bgCount);
        accumDepthRow(dRow3, fgThresh, nearMaxCount, bgSum, bgCount);
        // Reject isolated <=1.25px thin wires/spikes (<6 of 16 pixels at foreground depth)
        // and mixed foreground/background depth-silhouette blocks (<14 of 16 at foreground depth)
        // so camera parallax across a depth edge never mixes luma or induces fake flow.
        if (nearMaxCount * 16 < validCount * 6) {
            isThinSpike = true;
            repDepth = (bgCount > 0) ? (bgSum / float(bgCount)) : minDepth;
        } else if (nearMaxCount * 16 < validCount * 14) {
            isMixedDepth = true;
        }
    }

    float invN = (validCount > 0) ? (1.0f / float(validCount)) : 0.0f;
    float meanY = sumY * invN;
    float contrast = (!isThinSpike && !isMixedDepth && validCount > 0) ? max(maxY - minY, 0.0f) : 0.0f;
    int minElig = hasClass ? ((validCount + 1) / 2) : 1;
    float eligible = (!isThinSpike && !isMixedDepth && repDepth > 1e-6f && eligCount >= minElig) ? 1.0f : 0.0f;

    g_OutLumaQ[qp] = float4(meanY, contrast, repDepth, eligible);
}
)";

inline constexpr char kRFlowPyr1Shader[] = R"(
cbuffer RFlowPyr1CB : register(b0) {
    float4 quarterRes; // x: qW, y: qH, z: 1/qW, w: 1/qH
    float4 eighthRes;  // x: eW, y: eH, z: 1/eW, w: 1/eH
};

Texture2D<float4> g_LumaQ : register(t0);
RWTexture2D<float4> g_OutLumaE : register(u0); // x: meanY, y: maxContrast, z: maxDepth, w: anyEligible

[numthreads(8, 8, 1)]
void cs_rflow_pyr1(uint3 dtid : SV_DispatchThreadID) {
    int2 ep = int2(dtid.xy);
    int2 eDims = int2(eighthRes.xy);
    if (ep.x >= eDims.x || ep.y >= eDims.y) {
        return;
    }

    int2 qDims = int2(quarterRes.xy);
    int2 baseQ = ep * 2;
    float sumY = 0.0f;
    float maxC = 0.0f;
    float maxD = 0.0f;
    float elig = 0.0f;
    int validCount = 0;

    [unroll]
    for (int dy = 0; dy < 2; ++dy) {
        [unroll]
        for (int dx = 0; dx < 2; ++dx) {
            int2 qp = baseQ + int2(dx, dy);
            if (qp.x < qDims.x && qp.y < qDims.y) {
                float4 q = g_LumaQ.Load(int3(qp, 0));
                sumY += q.x;
                maxC = max(maxC, q.y);
                maxD = max(maxD, q.z);
                elig = max(elig, q.w);
                ++validCount;
            }
        }
    }

    float invN = (validCount > 0) ? (1.0f / float(validCount)) : 0.0f;
    g_OutLumaE[ep] = float4(sumY * invN, maxC, maxD, elig);
}
)";

inline constexpr char kRFlowCoarseShader[] = R"(
// vkd3d-shader (Wine/Proton) lacks SM4 isfinite; NaN/Inf fail this compare. Works for scalars and vectors.
#define isfinite(x) (abs(x) <= 3.402823e38)
cbuffer RFlowSearchCB : register(b0) {
    float4 renderRes;  // x: rW, y: rH, z: 1/rW, w: 1/rH
    float4 gridRes;    // x: gW, y: gH, z: 1/gW, w: 1/gH (eighthRes here)
    float4 extraRes;   // x: unused, y: unused, z: jitterDeltaX, w: jitterDeltaY (prevJ - currJ)
    float4 flags;      // x: hasPrev (0/1), y: reset (0/1), z: unused, w: unused
};

Texture2D<float4> g_CurrLumaE   : register(t0);
Texture2D<float4> g_PrevLumaE   : register(t1);
Texture2D<float2> g_BaseMotion  : register(t2);

RWTexture2D<float4> g_OutCoarseFlow : register(u0); // xy: bestDeltaRenderPx, z: bestSad, w: baseSad

SamplerState g_LinearClamp : register(s0);

// Thread-private patch state avoids passing float[9] arrays by value into evalSadE()
// across multiple call sites, and [loop] without continue prevents vkd3d-shader hangs (Issue #33).
static float s_currYE[9];
static float s_currDE[9];
static float s_tapWE[5];

float evalSadE(int2 ep, int2 eMax, float2 baseMv, float2 deltaRenderPx, float invSumW) {
    static const int kIdx[5] = { 1, 3, 4, 5, 7 };
    static const int2 kOff[5] = {
        int2( 0, -1), int2(-1,  0), int2( 0,  0), int2( 1,  0), int2( 0,  1)
    };

    float2 shiftPx = baseMv + deltaRenderPx + extraRes.zw;
    float2 invScale = 0.125f * gridRes.zw;
    float sad = 0.0f;
    [loop]
    for (int i = 0; i < 5; ++i) {
        float w = s_tapWE[i];
        if (w > 0.0f) {
            int ci = kIdx[i];
            int2 tep = clamp(ep + kOff[i], int2(0, 0), eMax);
            float2 prevUv = (float2(tep) * 8.0f + 4.0f + shiftPx) * invScale;
            float pSad = 0.25f;
            if (!any(prevUv < 0.0f) && !any(prevUv > 1.0f)) {
                float4 prevSample = g_PrevLumaE.SampleLevel(g_LinearClamp, prevUv, 0.0f);
                pSad = abs(s_currYE[ci] - prevSample.x);
                if (s_currDE[ci] > 1e-6f && prevSample.z <= 1e-6f) {
                    pSad += 0.15f;
                }
            }
            sad += w * pSad;
        }
    }
    return sad * invSumW;
}

[numthreads(8, 8, 1)]
void cs_rflow_coarse(uint3 dtid : SV_DispatchThreadID) {
    int2 ep = int2(dtid.xy);
    int2 eDims = int2(gridRes.xy);
    if (ep.x >= eDims.x || ep.y >= eDims.y) {
        return;
    }

    if (flags.x < 0.5f || flags.y > 0.5f) {
        g_OutCoarseFlow[ep] = float4(0.0f, 0.0f, 0.0f, 0.0f);
        return;
    }

    float4 centerE = g_CurrLumaE.Load(int3(ep, 0));
    if (centerE.w < 0.5f) {
        g_OutCoarseFlow[ep] = float4(0.0f, 0.0f, 0.0f, 0.0f);
        return;
    }

    int2 eMax = max(eDims - 1, int2(0, 0));
    float currOk[9];
    float minY = centerE.x;
    float maxY = centerE.x;
    float maxC = centerE.y;
    float eDepthTol = max(centerE.z * 0.25f, 1e-5f);

    [unroll]
    for (int dy = -1; dy <= 1; ++dy) {
        [unroll]
        for (int dx = -1; dx <= 1; ++dx) {
            int idx = (dy + 1) * 3 + (dx + 1);
            int2 tep = clamp(ep + int2(dx, dy), int2(0, 0), eMax);
            float4 s = g_CurrLumaE.Load(int3(tep, 0));
            s_currYE[idx] = s.x;
            s_currDE[idx] = s.z;
            bool compat = (s.w > 0.5f && abs(s.z - centerE.z) <= eDepthTol);
            currOk[idx] = compat ? 1.0f : 0.0f;
            if (compat) {
                minY = min(minY, s.x);
                maxY = max(maxY, s.x);
                maxC = max(maxC, s.y);
            }
        }
    }

    float patchContrast = max(maxC, maxY - minY);
    if (patchContrast < 0.025f) {
        g_OutCoarseFlow[ep] = float4(0.0f, 0.0f, 0.0f, 0.0f);
        return;
    }

    static const int kTapIdx[5] = { 1, 3, 4, 5, 7 };
    static const float kTapBaseW[5] = { 0.50f, 0.50f, 1.00f, 0.50f, 0.50f };
    float sumTapW = 0.0f;
    [unroll]
    for (int ti = 0; ti < 5; ++ti) {
        s_tapWE[ti] = kTapBaseW[ti] * currOk[kTapIdx[ti]];
        sumTapW += s_tapWE[ti];
    }
    if (sumTapW < 1.5f) {
        g_OutCoarseFlow[ep] = float4(0.0f, 0.0f, 0.0f, 0.0f);
        return;
    }
    float invSumW = 1.0f / sumTapW;

    int2 maxRenderPx = max(int2(renderRes.xy) - 1, int2(0, 0));
    int2 centerRenderPx = clamp(ep * 8 + int2(4, 4), int2(0, 0), maxRenderPx);
    float2 baseMv = g_BaseMotion.Load(int3(centerRenderPx, 0));
    if (!all(isfinite(baseMv))) {
        baseMv = float2(0.0f, 0.0f);
    }

    float baseSad = evalSadE(ep, eMax, baseMv, float2(0.0f, 0.0f), invSumW);
    if (baseSad >= 0.048f && dot(extraRes.zw, extraRes.zw) > 1e-4f) {
        float baseSadNoJ = evalSadE(ep, eMax, baseMv, -extraRes.zw, invSumW);
        baseSad = min(baseSad, baseSadNoJ);
    }
    if (baseSad < 0.048f) {
        g_OutCoarseFlow[ep] = float4(0.0f, 0.0f, baseSad, baseSad);
        return;
    }

    float2 bestDelta = float2(0.0f, 0.0f);
    float bestCost = baseSad;
    float bestSad = baseSad;

    // Stage 1: 5x5 grid at step 8 px (+-16 px full 2D) + +-24 px outer ring (8 pts)
    [loop]
    for (int gy = -2; gy <= 2; ++gy) {
        [loop]
        for (int gx = -2; gx <= 2; ++gx) {
            if (gx == 0 && gy == 0) continue;
            float2 cand = float2(float(gx * 8), float(gy * 8));
            float sad = evalSadE(ep, eMax, baseMv, cand, invSumW);
            float cost = sad + 0.0005f * length(cand);
            if (cost < bestCost) {
                bestCost = cost;
                bestSad = sad;
                bestDelta = cand;
            }
        }
    }

    static const float2 kOuter8[8] = {
        float2(-24.0f,   0.0f), float2( 24.0f,   0.0f),
        float2(  0.0f, -24.0f), float2(  0.0f,  24.0f),
        float2(-24.0f, -24.0f), float2( 24.0f, -24.0f),
        float2(-24.0f,  24.0f), float2( 24.0f,  24.0f)
    };
    // Keep [loop] (not [unroll]) so vkd3d-shader (Wine/Proton) does not stall
    // inlining evalSadE() with array-by-value arguments across 16+ unrolled sites (Issue #33).
    [loop]
    for (int oi = 0; oi < 8; ++oi) {
        float2 cand = kOuter8[oi];
        float sad = evalSadE(ep, eMax, baseMv, cand, invSumW);
        float cost = sad + 0.0005f * length(cand);
        if (cost < bestCost) {
            bestCost = cost;
            bestSad = sad;
            bestDelta = cand;
        }
    }

    // Stage 2: +-4 px refinement around Stage 1 winner
    float2 stage1Delta = bestDelta;
    static const float2 kStep4[8] = {
        float2(-4.0f,  0.0f), float2( 4.0f,  0.0f),
        float2( 0.0f, -4.0f), float2( 0.0f,  4.0f),
        float2(-4.0f, -4.0f), float2( 4.0f, -4.0f),
        float2(-4.0f,  4.0f), float2( 4.0f,  4.0f)
    };
    [loop]
    for (int si = 0; si < 8; ++si) {
        float2 cand = stage1Delta + kStep4[si];
        float sad = evalSadE(ep, eMax, baseMv, cand, invSumW);
        float cost = sad + 0.0005f * length(cand);
        if (cost < bestCost) {
            bestCost = cost;
            bestSad = sad;
            bestDelta = cand;
        }
    }

    g_OutCoarseFlow[ep] = float4(bestDelta.x, bestDelta.y, bestSad, baseSad);
}
)";

inline constexpr char kRFlowRefineShader[] = R"(
// vkd3d-shader (Wine/Proton) lacks SM4 isfinite; NaN/Inf fail this compare. Works for scalars and vectors.
#define isfinite(x) (abs(x) <= 3.402823e38)
cbuffer RFlowRefineCB : register(b0) {
    float4 renderRes;  // x: rW, y: rH, z: 1/rW, w: 1/rH
    float4 gridRes;    // x: qW, y: qH, z: 1/qW, w: 1/qH (quarterRes)
    float4 extraRes;   // x: eW, y: eH, z: jitterDeltaX, w: jitterDeltaY
    float4 flags;      // x: hasPrev (0/1), y: reset (0/1), z: unused, w: unused
};

Texture2D<float4> g_CurrLumaQ   : register(t0);
Texture2D<float4> g_PrevLumaQ   : register(t1);
Texture2D<float2> g_BaseMotion  : register(t2);
Texture2D<float4> g_CoarseFlow  : register(t3);

RWTexture2D<float4> g_OutRefineFlow : register(u0); // xy: deltaRenderPx, z: confidence [0,1], w: currQ.z (maxDepth)

SamplerState g_LinearClamp : register(s0);

// Thread-private patch state avoids passing three float[9] arrays by value into evalSadQ()
// across 8 call sites, and [loop] without continue prevents vkd3d-shader hangs (Issue #33).
static float s_currYQ[9];
static float s_currDQ[9];
static float s_tapWQ[9];

float evalSadQ(int2 qp, int2 qMax, float2 baseMv, float2 deltaRenderPx, float invSumW) {
    static const int2 kOff[9] = {
        int2(-1, -1), int2(0, -1), int2(1, -1),
        int2(-1,  0), int2(0,  0), int2(1,  0),
        int2(-1,  1), int2(0,  1), int2(1,  1)
    };

    float2 jDelta = extraRes.zw;
    float sad = 0.0f;
    [loop]
    for (int i = 0; i < 9; ++i) {
        float w = s_tapWQ[i];
        if (w > 0.0f) {
            int2 tqp = clamp(qp + kOff[i], int2(0, 0), qMax);
            float2 currCenterPx = float2(tqp) * 4.0f + 2.0f;
            float2 prevPx = currCenterPx + baseMv + deltaRenderPx + jDelta;
            float2 prevUv = prevPx * 0.25f * gridRes.zw;
            float pSad = 0.25f;
            if (!any(prevUv < 0.0f) && !any(prevUv > 1.0f)) {
                float4 prevSample = g_PrevLumaQ.SampleLevel(g_LinearClamp, prevUv, 0.0f);
                float cd = s_currDQ[i];
                pSad = abs(s_currYQ[i] - prevSample.x);
                if (cd > 1e-6f && prevSample.z <= 1e-6f) {
                    pSad += 0.15f;
                } else if (cd > 1e-6f) {
                    float dRel = abs(prevSample.z - cd) / max(cd, 1e-5f);
                    if (dRel > 0.35f) {
                        pSad += min(dRel - 0.35f, 1.0f) * 0.12f;
                    }
                }
            }
            sad += w * pSad;
        }
    }
    return sad * invSumW;
}

[numthreads(8, 8, 1)]
void cs_rflow_refine(uint3 dtid : SV_DispatchThreadID) {
    int2 qp = int2(dtid.xy);
    int2 qDims = int2(gridRes.xy);
    if (qp.x >= qDims.x || qp.y >= qDims.y) {
        return;
    }

    float4 centerQ = g_CurrLumaQ.Load(int3(qp, 0));
    if (flags.x < 0.5f || flags.y > 0.5f || centerQ.w < 0.5f) {
        g_OutRefineFlow[qp] = float4(0.0f, 0.0f, 0.0f, centerQ.z);
        return;
    }

    static const float kBaseW[9] = {
        0.25f, 0.50f, 0.25f,
        0.50f, 1.00f, 0.50f,
        0.25f, 0.50f, 0.25f
    };

    int2 qMax = max(qDims - 1, int2(0, 0));
    float sumTapW = 0.0f;
    float minY = centerQ.x;
    float maxY = centerQ.x;
    float maxC = centerQ.y;
    float centerDepthTol = max(centerQ.z * 0.20f, 1e-5f);

    [unroll]
    for (int dy = -1; dy <= 1; ++dy) {
        [unroll]
        for (int dx = -1; dx <= 1; ++dx) {
            int idx = (dy + 1) * 3 + (dx + 1);
            int2 tqp = clamp(qp + int2(dx, dy), int2(0, 0), qMax);
            float4 s = g_CurrLumaQ.Load(int3(tqp, 0));
            s_currYQ[idx] = s.x;
            s_currDQ[idx] = s.z;
            bool compat = (s.w > 0.5f && abs(s.z - centerQ.z) <= centerDepthTol);
            s_tapWQ[idx] = compat ? kBaseW[idx] : 0.0f;
            sumTapW += s_tapWQ[idx];
            if (compat) {
                minY = min(minY, s.x);
                maxY = max(maxY, s.x);
                maxC = max(maxC, s.y);
            }
        }
    }

    float patchContrast = max(maxC, maxY - minY);
    if (patchContrast < 0.025f || sumTapW < 2.25f) {
        g_OutRefineFlow[qp] = float4(0.0f, 0.0f, 0.0f, centerQ.z);
        return;
    }

    // 2D Structure Tensor gate over depth-compatible 2x2 sub-cells:
    // Rejects 1D straight edges/seams/light-bars at any orientation (aperture ambiguity).
    float jxx = 0.0f;
    float jyy = 0.0f;
    float jxy = 0.0f;
    int validCells = 0;
    [unroll]
    for (int r = 0; r < 2; ++r) {
        [unroll]
        for (int c = 0; c < 2; ++c) {
            int i00 = r * 3 + c;
            int i01 = i00 + 1;
            int i10 = i00 + 3;
            int i11 = i10 + 1;
            if (s_tapWQ[i00] > 0.0f && s_tapWQ[i01] > 0.0f && s_tapWQ[i10] > 0.0f && s_tapWQ[i11] > 0.0f) {
                float gx = 0.5f * ((s_currYQ[i01] - s_currYQ[i00]) + (s_currYQ[i11] - s_currYQ[i10]));
                float gy = 0.5f * ((s_currYQ[i10] - s_currYQ[i00]) + (s_currYQ[i11] - s_currYQ[i01]));
                jxx += gx * gx;
                jyy += gy * gy;
                jxy += gx * gy;
                ++validCells;
            }
        }
    }
    float stTrace = jxx + jyy;
    float stDet   = max(0.0f, jxx * jyy - jxy * jxy);
    float stDisc  = sqrt(max(0.0f, stTrace * stTrace - 4.0f * stDet));
    float stLmin  = 0.5f * (stTrace - stDisc);
    float stLmax  = 0.5f * (stTrace + stDisc);
    if (validCells == 0 || stLmin < 0.00015f || stLmin < 0.04f * stLmax) {
        g_OutRefineFlow[qp] = float4(0.0f, 0.0f, 0.0f, centerQ.z);
        return;
    }

    float invSumW = 1.0f / sumTapW;

    int2 maxRenderPx = max(int2(renderRes.xy) - 1, int2(0, 0));
    int2 basePx = qp * 4;
    int2 centerRenderPx = clamp(basePx + int2(2, 2), int2(0, 0), maxRenderPx);
    float2 baseMv = g_BaseMotion.Load(int3(centerRenderPx, 0));
    if (!all(isfinite(baseMv))) {
        baseMv = float2(0.0f, 0.0f);
    }

    // Reject 4x4 blocks straddling a base-motion (parallax) discontinuity
    float2 mv00 = g_BaseMotion.Load(int3(clamp(basePx + int2(0, 0), int2(0, 0), maxRenderPx), 0));
    float2 mv30 = g_BaseMotion.Load(int3(clamp(basePx + int2(3, 0), int2(0, 0), maxRenderPx), 0));
    float2 mv03 = g_BaseMotion.Load(int3(clamp(basePx + int2(0, 3), int2(0, 0), maxRenderPx), 0));
    float2 mv33 = g_BaseMotion.Load(int3(clamp(basePx + int2(3, 3), int2(0, 0), maxRenderPx), 0));
    float2 dm00 = mv00 - baseMv;
    float2 dm30 = mv30 - baseMv;
    float2 dm03 = mv03 - baseMv;
    float2 dm33 = mv33 - baseMv;
    if (!all(isfinite(mv00)) || !all(isfinite(mv30)) || !all(isfinite(mv03)) || !all(isfinite(mv33)) ||
        dot(dm00, dm00) > 2.25f || dot(dm30, dm30) > 2.25f ||
        dot(dm03, dm03) > 2.25f || dot(dm33, dm33) > 2.25f) {
        g_OutRefineFlow[qp] = float4(0.0f, 0.0f, 0.0f, centerQ.z);
        return;
    }

    // Gather starting candidates: (0,0) + center and 4 cardinal coarse neighbors
    int2 eDims = int2(extraRes.xy);
    int2 eMax = max(eDims - 1, int2(0, 0));
    int2 ep = clamp(qp / 2, int2(0, 0), eMax);
    float2 c0 = g_CoarseFlow.Load(int3(ep, 0)).xy;
    float2 c1 = g_CoarseFlow.Load(int3(clamp(ep + int2(-1, 0), int2(0, 0), eMax), 0)).xy;
    float2 c2 = g_CoarseFlow.Load(int3(clamp(ep + int2( 1, 0), int2(0, 0), eMax), 0)).xy;
    float2 c3 = g_CoarseFlow.Load(int3(clamp(ep + int2( 0, -1), int2(0, 0), eMax), 0)).xy;
    float2 c4 = g_CoarseFlow.Load(int3(clamp(ep + int2( 0,  1), int2(0, 0), eMax), 0)).xy;
    bool anyCoarseNonZero =
        (dot(c0, c0) > 0.01f && all(isfinite(c0))) ||
        (dot(c1, c1) > 0.01f && all(isfinite(c1))) ||
        (dot(c2, c2) > 0.01f && all(isfinite(c2))) ||
        (dot(c3, c3) > 0.01f && all(isfinite(c3))) ||
        (dot(c4, c4) > 0.01f && all(isfinite(c4)));

    float baseSad = evalSadQ(qp, qMax, baseMv, float2(0.0f, 0.0f), invSumW);
    if (!anyCoarseNonZero && baseSad < 0.042f) {
        g_OutRefineFlow[qp] = float4(0.0f, 0.0f, 0.0f, centerQ.z);
        return;
    }
    if (dot(extraRes.zw, extraRes.zw) > 1e-4f) {
        float baseSadNoJ = evalSadQ(qp, qMax, baseMv, -extraRes.zw, invSumW);
        baseSad = min(baseSad, baseSadNoJ);
    }

    float2 initDelta = float2(0.0f, 0.0f);
    float bestCost = baseSad;
    float bestSad = baseSad;

    if (anyCoarseNonZero) {
        [loop]
        for (int ci = 0; ci < 5; ++ci) {
            float2 cand = (ci == 0) ? c0 : (ci == 1) ? c1 : (ci == 2) ? c2 : (ci == 3) ? c3 : c4;
            if (dot(cand, cand) > 0.01f && all(isfinite(cand))) {
                float sad = evalSadQ(qp, qMax, baseMv, cand, invSumW);
                float cost = sad + 0.0005f * length(cand);
                if (cost < bestCost) {
                    bestCost = cost;
                    bestSad = sad;
                    initDelta = cand;
                }
            }
        }
    }

    if (baseSad < 0.042f && dot(initDelta, initDelta) < 1.0f) {
        g_OutRefineFlow[qp] = float4(0.0f, 0.0f, 0.0f, centerQ.z);
        return;
    }

    // Fine Step 1: +-4 px 3x3 around initDelta
    float2 bestDelta = initDelta;
    [loop]
    for (int dy4 = -1; dy4 <= 1; ++dy4) {
        [loop]
        for (int dx4 = -1; dx4 <= 1; ++dx4) {
            if (dx4 == 0 && dy4 == 0) continue;
            float2 cand = initDelta + float2(float(dx4 * 4), float(dy4 * 4));
            float sad = evalSadQ(qp, qMax, baseMv, cand, invSumW);
            float cost = sad + 0.0005f * length(cand);
            if (cost < bestCost) {
                bestCost = cost;
                bestSad = sad;
                bestDelta = cand;
            }
        }
    }

    // Fine Step 2: +-2 px 8-neighbor around step 1 winner
    float2 step1Delta = bestDelta;
    static const float2 kStep2[8] = {
        float2(-2.0f,  0.0f), float2( 2.0f,  0.0f),
        float2( 0.0f, -2.0f), float2( 0.0f,  2.0f),
        float2(-2.0f, -2.0f), float2( 2.0f, -2.0f),
        float2(-2.0f,  2.0f), float2( 2.0f,  2.0f)
    };
    [loop]
    for (int s2 = 0; s2 < 8; ++s2) {
        float2 cand = step1Delta + kStep2[s2];
        float sad = evalSadQ(qp, qMax, baseMv, cand, invSumW);
        float cost = sad + 0.0005f * length(cand);
        if (cost < bestCost) {
            bestCost = cost;
            bestSad = sad;
            bestDelta = cand;
        }
    }

    // Fine Step 3: +-1 px 4-cardinal + parabolic sub-pixel refinement
    float2 step2Delta = bestDelta;
    float sC = bestSad;
    float sL = 0.0f;
    float sR = 0.0f;
    float sU = 0.0f;
    float sD = 0.0f;
    [loop]
    for (int s1 = 0; s1 < 4; ++s1) {
        float2 off1 = (s1 == 0) ? float2(-1.0f,  0.0f) :
                      (s1 == 1) ? float2( 1.0f,  0.0f) :
                      (s1 == 2) ? float2( 0.0f, -1.0f) : float2(0.0f, 1.0f);
        float2 cand = step2Delta + off1;
        float sad = evalSadQ(qp, qMax, baseMv, cand, invSumW);
        if (s1 == 0) sL = sad;
        else if (s1 == 1) sR = sad;
        else if (s1 == 2) sU = sad;
        else sD = sad;
        float cost = sad + 0.0005f * length(cand);
        if (cost < bestCost) {
            bestCost = cost;
            bestSad = sad;
            bestDelta = cand;
        }
    }

    // Parabolic subpixel step when centered on step2Delta
    float2 subDiff = bestDelta - step2Delta;
    if (dot(subDiff, subDiff) < 1e-4f) {
        float denomX = sL + sR - 2.0f * sC;
        float denomY = sU + sD - 2.0f * sC;
        float subX = (denomX > 1e-4f) ? clamp(0.5f * (sL - sR) / denomX, -0.5f, 0.5f) : 0.0f;
        float subY = (denomY > 1e-4f) ? clamp(0.5f * (sU - sD) / denomY, -0.5f, 0.5f) : 0.0f;
        float2 subCand = step2Delta + float2(subX, subY);
        float subSad = evalSadQ(qp, qMax, baseMv, subCand, invSumW);
        if (subSad < bestSad) {
            bestSad = subSad;
            bestDelta = subCand;
        }
    }

    // Strict Confidence Gate:
    //   1) Meaningful SAD improvement (< 40% of baseSad) & low absolute residual error (< 0.055)
    //   2) Residual speed in [1.75, 32.0] px (immune to <= +-0.5 px Halton jitter & 4x4 blur shift)
    //   3) 2D uniqueness (both +-4 px along dir AND perpendicular to dir are noticeably worse)
    //   4) Target prev block must be eligible and depth-compatible with centerQ
    float dMag = length(bestDelta);
    float conf = 0.0f;
    if (bestSad < baseSad * 0.40f && bestSad < 0.055f && dMag >= 1.75f && dMag <= 32.0f) {
        float2 dir  = bestDelta / max(dMag, 1e-4f);
        float2 perp = float2(-dir.y, dir.x);
        float sadDirP = 0.0f;
        float sadDirM = 0.0f;
        float sadPerpP = 0.0f;
        float sadPerpM = 0.0f;
        [loop]
        for (int ui = 0; ui < 4; ++ui) {
            float2 uOff = (ui == 0) ? ( dir  * 4.0f) :
                          (ui == 1) ? (-dir  * 4.0f) :
                          (ui == 2) ? ( perp * 4.0f) : (-perp * 4.0f);
            float uSad = evalSadQ(qp, qMax, baseMv, bestDelta + uOff, invSumW);
            if (ui == 0) sadDirP = uSad;
            else if (ui == 1) sadDirM = uSad;
            else if (ui == 2) sadPerpP = uSad;
            else sadPerpM = uSad;
        }
        if (min(sadDirP, sadDirM) > bestSad + 0.012f && max(sadPerpP, sadPerpM) > bestSad + 0.015f) {
            float2 prevCenterPx = float2(qp) * 4.0f + 2.0f + baseMv + bestDelta + extraRes.zw;
            float2 prevCenterUv = prevCenterPx * 0.25f * gridRes.zw;
            if (!any(prevCenterUv < 0.0f) && !any(prevCenterUv > 1.0f)) {
                float4 prevCenter = g_PrevLumaQ.SampleLevel(g_LinearClamp, prevCenterUv, 0.0f);
                if (prevCenter.w > 0.5f && prevCenter.z > 1e-6f &&
                    abs(prevCenter.z - centerQ.z) <= max(centerQ.z * 0.25f, 1e-5f)) {
                    conf = saturate((0.40f - bestSad / max(baseSad, 1e-4f)) * 4.5f) *
                           saturate((0.058f - bestSad) * 25.0f);
                }
            }
        }
    }

    g_OutRefineFlow[qp] = float4(bestDelta.x, bestDelta.y, conf, centerQ.z);
}
)";

inline constexpr char kRFlowApplyShader[] = R"(
// vkd3d-shader (Wine/Proton) lacks SM4 isfinite; NaN/Inf fail this compare. Works for scalars and vectors.
#define isfinite(x) (abs(x) <= 3.402823e38)
static const uint kClassSky           = 0u;
static const uint kClassCockpitStatic = 2u;
static const uint kClassDisoccluded   = 3u;
static const uint kClassWeapon        = 4u;
static const uint kClassCelestial     = 5u;
static const uint kClassOffscreenFG   = 6u;
static const uint kClassReset         = 7u;

cbuffer RFlowApplyCB : register(b0) {
    float4 renderRes;   // x: rW, y: rH, z: 1/rW, w: 1/rH
    float4 qRes;        // x: qW, y: qH, z: 1/qW, w: 1/qH
    float4 flags;       // x: hasPrev (0/1), y: reset (0/1), z: hasClass (0/1), w: unused
    float4 jitterDelta; // x: prevJ.x - currJ.x, y: prevJ.y - currJ.y, zw: unused
};

#ifndef EDPE_RFLOW_INPLACE
Texture2D<float2> g_BaseMotion   : register(t0);
#endif
Texture2D<float>  g_CurrDepth    : register(t1);
Texture2D<uint>   g_MotionClass  : register(t2);
Texture2D<float4> g_RefineFlow   : register(t3);
Texture2D<float>  g_CurrLumaFull : register(t4);
Texture2D<float>  g_PrevLumaFull : register(t5);

RWTexture2D<float2> g_OutMotion  : register(u0);

SamplerState g_LinearClamp : register(s0);

#ifndef EDPE_NO_LDS
groupshared float4 gsRefine[16];
groupshared uint   gsAnyConf;
#endif

float evalFullTap(int2 px, int2 off, int2 rMax, float cY, float2 shift) {
    int2 tp = clamp(px + off, int2(0, 0), rMax);
    float2 prevUv = (float2(tp) + 0.5f + shift) * renderRes.zw;
    float pSad = 0.25f;
    if (!any(prevUv < 0.0f) && !any(prevUv > 1.0f)) {
        float pY = g_PrevLumaFull.SampleLevel(g_LinearClamp, prevUv, 0.0f);
        pSad = abs(cY - pY);
    }
    return pSad;
}

float evalFullSad(int2 px, int2 rMax, float2 mv, float2 jDelta, float c0, float4 cNb) {
    float2 shift = mv + jDelta;
    float sad =
        1.00f * evalFullTap(px, int2( 0,  0), rMax, c0,    shift) +
        0.50f * evalFullTap(px, int2(-1,  0), rMax, cNb.x, shift) +
        0.50f * evalFullTap(px, int2( 1,  0), rMax, cNb.y, shift) +
        0.50f * evalFullTap(px, int2( 0, -1), rMax, cNb.z, shift) +
        0.50f * evalFullTap(px, int2( 0,  1), rMax, cNb.w, shift);
    return sad * (1.0f / 3.0f);
}

[numthreads(8, 8, 1)]
void cs_rflow_apply(uint3 dtid : SV_DispatchThreadID, uint3 gid : SV_GroupID, uint gi : SV_GroupIndex) {
    int2 px = int2(dtid.xy);
    int2 rDims = int2(renderRes.xy);
    int2 qMax = max(int2(qRes.xy) - 1, int2(0, 0));

#ifndef EDPE_NO_LDS
    if (gi == 0u) {
        gsAnyConf = 0u;
    }
    GroupMemoryBarrierWithGroupSync();
    if (gi < 16u) {
        int2 qpTileBase = int2(gid.xy * 2u) - int2(1, 1);
        int2 nqp = clamp(qpTileBase + int2(gi & 3u, gi >> 2u), int2(0, 0), qMax);
        float4 v = g_RefineFlow.Load(int3(nqp, 0));
        gsRefine[gi] = v;
        if (v.z > 0.30f && all(isfinite(v))) {
            InterlockedOr(gsAnyConf, 1u);
        }
    }
    GroupMemoryBarrierWithGroupSync();

    if (gsAnyConf == 0u) {
#ifndef EDPE_RFLOW_INPLACE
        if (px.x < rDims.x && px.y < rDims.y) {
            float2 bmv = g_BaseMotion.Load(int3(px, 0));
            if (!all(isfinite(bmv))) bmv = float2(0.0f, 0.0f);
            g_OutMotion[px] = clamp(bmv, -65504.0f, 65504.0f);
        }
#endif
        return;
    }
#endif

    if (px.x >= rDims.x || px.y >= rDims.y) {
        return;
    }

#ifdef EDPE_RFLOW_INPLACE
    float2 baseMv = g_OutMotion[px];
#else
    float2 baseMv = g_BaseMotion.Load(int3(px, 0));
#endif
    if (!all(isfinite(baseMv))) {
        baseMv = float2(0.0f, 0.0f);
    }

    if (flags.x < 0.5f || flags.y > 0.5f) {
#ifndef EDPE_RFLOW_INPLACE
        g_OutMotion[px] = clamp(baseMv, -65504.0f, 65504.0f);
#endif
        return;
    }

    float depth = g_CurrDepth.Load(int3(px, 0));
    if (!isfinite(depth) || depth <= 1e-6f) {
#ifndef EDPE_RFLOW_INPLACE
        g_OutMotion[px] = clamp(baseMv, -65504.0f, 65504.0f);
#endif
        return;
    }

    bool hasClass = (flags.z > 0.5f);
    if (hasClass) {
        uint cls = g_MotionClass.Load(int3(px, 0));
        if (cls == kClassSky || cls == kClassCockpitStatic ||
            cls == kClassDisoccluded ||
            cls == kClassWeapon || cls == kClassCelestial ||
            cls == kClassOffscreenFG || cls == kClassReset) {
#ifndef EDPE_RFLOW_INPLACE
            g_OutMotion[px] = clamp(baseMv, -65504.0f, 65504.0f);
#endif
            return;
        }
    }

    int2 qp = clamp(px / 4, int2(0, 0), qMax);
    float depthTol = max(depth * 0.15f, 1e-5f);

    float4 cand[9];
    float2 refMv = float2(0.0f, 0.0f);
    float  bestConf = 0.0f;

#ifndef EDPE_NO_LDS
    int2 lqBase = int2((px.x >> 2) - int(gid.x * 2u) + 1, (px.y >> 2) - int(gid.y * 2u) + 1);
    bool inTileQ = (lqBase.x >= 1 && lqBase.x <= 2 && lqBase.y >= 1 && lqBase.y <= 2);
#endif
    [unroll]
    for (int dy = -1; dy <= 1; ++dy) {
        [unroll]
        for (int dx = -1; dx <= 1; ++dx) {
            int idx = (dy + 1) * 3 + (dx + 1);
#ifndef EDPE_NO_LDS
            float4 nb = inTileQ
                ? gsRefine[(lqBase.y + dy) * 4 + (lqBase.x + dx)]
                : g_RefineFlow.Load(int3(clamp(qp + int2(dx, dy), int2(0, 0), qMax), 0));
#else
            int2 nqp = clamp(qp + int2(dx, dy), int2(0, 0), qMax);
            float4 nb = g_RefineFlow.Load(int3(nqp, 0));
#endif
            cand[idx] = nb;
            if (nb.z > 0.30f && all(isfinite(nb)) && abs(nb.w - depth) <= depthTol) {
                float score = nb.z * ((dx == 0 && dy == 0) ? 1.5f : 1.0f);
                if (score > bestConf) {
                    bestConf = score;
                    refMv = nb.xy;
                }
            }
        }
    }

    float2 sumMv = float2(0.0f, 0.0f);
    float  sumW  = 0.0f;
    int    agreeCount = 0;

    if (bestConf > 0.0f) {
        float dirTol = max(1.5f, 0.35f * length(refMv));
        float dirTolSq = dirTol * dirTol;
        [unroll]
        for (int i = 0; i < 9; ++i) {
            float4 nb = cand[i];
            float2 dmv = nb.xy - refMv;
            if (nb.z > 0.30f && all(isfinite(nb)) && abs(nb.w - depth) <= depthTol &&
                dot(dmv, dmv) <= dirTolSq) {
                float w = nb.z * ((i == 4) ? 2.0f : 1.0f);
                sumMv += nb.xy * w;
                sumW += w;
                ++agreeCount;
            }
        }
    }

    float2 outMv = baseMv;
    bool changed = false;
    if (agreeCount >= 3 && sumW > 1.0f) {
        float2 resMv = sumMv / sumW;
        int2 rMax = max(rDims - 1, int2(0, 0));
        float c0 = g_CurrLumaFull.Load(int3(clamp(px, int2(0, 0), rMax), 0));
        float4 cNb = float4(
            g_CurrLumaFull.Load(int3(clamp(px + int2(-1,  0), int2(0, 0), rMax), 0)),
            g_CurrLumaFull.Load(int3(clamp(px + int2( 1,  0), int2(0, 0), rMax), 0)),
            g_CurrLumaFull.Load(int3(clamp(px + int2( 0, -1), int2(0, 0), rMax), 0)),
            g_CurrLumaFull.Load(int3(clamp(px + int2( 0,  1), int2(0, 0), rMax), 0)));
        float fullBaseSad = evalFullSad(px, rMax, baseMv, jitterDelta.xy, c0, cNb);
        if (dot(jitterDelta.xy, jitterDelta.xy) > 1e-4f) {
            float fullBaseNoJ = evalFullSad(px, rMax, baseMv, float2(0.0f, 0.0f), c0, cNb);
            fullBaseSad = min(fullBaseSad, fullBaseNoJ);
        }
        float fullResSad  = evalFullSad(px, rMax, baseMv + resMv, jitterDelta.xy, c0, cNb);
        bool photoBetter  = (fullResSad < fullBaseSad * 0.55f && fullResSad < 0.055f &&
                             (fullBaseSad - fullResSad) > 0.015f);
        bool flatInterior = (fullBaseSad < 0.020f && fullResSad < 0.020f &&
                             fullResSad <= fullBaseSad * 0.85f + 0.001f &&
                             agreeCount >= 8 && cand[4].z > 0.75f);
        if (photoBetter || flatInterior) {
            outMv = baseMv + resMv;
            changed = true;
        }
    }
    if (!all(isfinite(outMv))) {
        outMv = baseMv;
    }
#ifdef EDPE_RFLOW_INPLACE
    if (changed) {
        g_OutMotion[px] = clamp(outMv, -65504.0f, 65504.0f);
    }
#else
    g_OutMotion[px] = clamp(outMv, -65504.0f, 65504.0f);
#endif
}
)";

} // namespace edpe
