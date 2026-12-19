#include "shader_opt.h"

#include <atomic>
#include <cstring>

#ifdef _WIN32
#include "d3d_compile_flags.h"
#include "log.h"
#include "shader_cache.h"
#include "shader_probe.h"
#include <cwchar>
#include <d3dcompiler.h>
#endif

namespace edpe::shader_opt {
namespace {

constexpr size_t kSlotCount = static_cast<size_t>(ShaderOptSlot::Count);

std::atomic<bool> s_deferred_light_culling{false};
std::atomic<bool> s_fast_volumetric_spots{false};
std::atomic<bool> s_fast_ssao{false};
std::atomic<bool> s_fast_clustered_ibl{false};
std::atomic<bool> s_fast_ring_volumetrics{false};
std::atomic<bool> s_fast_ring_sprites{false};
std::atomic<bool> s_fast_cockpit_glass{false};

std::atomic<uint32_t> s_compiled_mask{0};
std::atomic<uint32_t> s_failed_mask{0};
std::array<std::atomic<uint64_t>, kSlotCount> s_swap_counts{};

#ifdef _WIN32
// Private-data interface GUID attaching the compiled optimized shader COM object
// directly onto the game's original ID3D11PixelShader / ID3D11ComputeShader.
// D3D11 manages the lifetime automatically when the original shader is released.
constexpr GUID kEdpeOptShaderInterfaceGuid =
    {0x7b4c2e91, 0x8f14, 0x4c2d, {0x9a, 0x51, 0x3e, 0x8d, 0x62, 0xf0, 0x19, 0xa4}};

// Non-owning identity pointers for O(1) fast-path filtering on PSSetShader / Dispatch.
// Always validated by GetPrivateDataInterface(kEdpeOptShaderInterfaceGuid) on hit.
std::array<std::atomic<void*>, kSlotCount> s_orig_shader_ptrs{};
#endif

// -----------------------------------------------------------------------------
// 1. DefLight_PS_2DB678B6B558B604 — Unshadowed Tube / Capsule Area Light
//    Zero-visual-loss optimization: exact tangent-plane horizon cull testing
//    both endpoints + tubeRadius <= 0 when (flags & 32) == 0, skipping t3 load
//    and ~130 instructions of tube diffuse + representative-point GGX math.
// -----------------------------------------------------------------------------
const char kTubeLightPsHlsl[] = R"HLSL(
cbuffer CB2 : register(b2) {
    float4 cb2[47];
};

Texture2D<float4> t0 : register(t0);
Texture2D<float4> t1 : register(t1);
Texture2D<float4> t2 : register(t2);
Texture2D<float4> t3 : register(t3);

struct PsIn {
    nointerpolation uint4 tc1 : TEXCOORD1;
    float3 tc3                : TEXCOORD3;
    nointerpolation uint3 tc4 : TEXCOORD4;
    nointerpolation uint4 tc5 : TEXCOORD5;
    float4 pos                : SV_POSITION;
};

struct PsOut {
    float3 color : SV_TARGET0;
    float luma   : SV_TARGET1;
};

PsOut main(PsIn input) {
    int3 px = int3(uint2(input.pos.xy), 0);
    float depth = t0.Load(px).x;
    float3 ray = input.tc3 / input.tc3.z;
    float3 viewPos = ray * depth;

    float3 posA = asfloat(input.tc1.xyz);
    float3 posB = asfloat(input.tc4.xyz);
    float3 seg = posB - posA;
    float3 fromA = viewPos - posA;
    float proj = dot(fromA, seg);
    float segLenSq = dot(seg, seg);
    float tClosest = saturate(proj / segLenSq);
    float3 closest = posA + tClosest * seg;
    float3 toClosest = closest - viewPos;
    float distSq = dot(toClosest, toClosest);

    float range = asfloat(input.tc5.w);
    float rangeSq = range * range;
    if (rangeSq - distSq < 0.0f) discard;

    float invRangeSq = 1.0f / rangeSq;
    float tubeRadius = float(input.tc1.w & 1023u) * 0.000978f * range;
    float specScaleBase = float((input.tc1.w >> 10) & 1023u) * 0.000978f;

    float4 gAlbedo = t2.Load(px);
    uint flags = (uint)(gAlbedo.w * 255.0f + 0.5f);

    float3 gNormRough = t1.Load(px).xyz;
    float2 enc = gNormRough.yz * 4.0f - 2.0f;
    float encLenSq = dot(enc, enc);
    float g = sqrt(max(1.0f - encLenSq * 0.25f, 0.0f));
    float3 N = normalize(float3(enc * g, encLenSq * 0.5f - 1.0f));

    float3 toA = posA - viewPos;
    float3 toB = posB - viewPos;

    // Zero-visual-loss exact horizon cull: if the entire capsule [A..B] + radius
    // lies behind the surface tangent plane, both diffuse and specular are 0.
    if ((flags & 32u) == 0u &&
        dot(N, toA) + tubeRadius <= 0.0f &&
        dot(N, toB) + tubeRadius <= 0.0f) {
        discard;
    }

    float rough = clamp(gNormRough.x, 0.05f, 1.0f);
    float4 gSpec = t3.Load(px);
    float3 F0 = gSpec.xyz;
    float2 aoFactor;
    if ((flags & 128u) != 0u) {
        aoFactor = float2(1.0f, 1.0f);
    } else {
        if ((flags & 64u) != 0u) {
            F0.yz = F0.xx;
        }
        float invAo = 1.0f - gSpec.w;
        aoFactor = 1.0f - invAo * cb2[46].xy;
    }

    float3 V = normalize(viewPos);
    float3 R = V - 2.0f * dot(V, N) * N;
    float3 toMid = (posA + posB) * 0.5f - viewPos;
    if ((flags & 32u) != 0u && dot(toMid, N) < 0.0f) {
        N = -N;
    }

    float specScale = specScaleBase * aoFactor.y;

    float lenA = length(toA);
    float lenB = length(toB);
    float nDotTerm = saturate(dot(N, toA) / (2.0f * lenA) + dot(N, toB) / (2.0f * lenB)) * 0.636620f;
    float tubeGeom = 1.0f / (lenA * lenB + dot(toA, toB) + 2.0f);

    float clampedDistSq = max(distSq, 0.010000f);
    float ratio = clampedDistSq * invRangeSq;
    float win = max(1.0f - ratio * ratio, 0.0f);
    float window = win * win;
    float diffFactor = window * (tubeGeom * nDotTerm);
    float3 diffuse = gAlbedo.xyz * (aoFactor.x * diffFactor);

    float segLen = max(length(posA - posB), 1.0f);

    float segDotR = dot(seg, R);
    float fromADotR = dot(fromA, R);
    float rDotR = dot(R, R);
    float tNum = fromADotR * segDotR - proj * rDotR;
    float tDen = segDotR * segDotR - segLenSq * rDotR;
    float tRep = saturate(tNum / tDen);
    float3 repOnSeg = posA + tRep * seg;
    float3 toRep = repOnSeg - viewPos;
    float3 centerToRay = dot(toRep, R) * R - toRep;
    float ctrLen = length(centerToRay);
    float3 repVec = toRep + centerToRay * saturate(tubeRadius / ctrLen);
    float repDist = max(length(repVec), 0.0f);
    float3 Lspec = repVec / repDist;

    float a = rough * rough;
    float a2 = a * a;
    float aPrime = saturate(a + tubeRadius / (2.0f * repDist));
    float normFactor = a2 / (aPrime * aPrime);

    float3 H = normalize(Lspec - V);
    float NdotLs = saturate(dot(N, Lspec));
    float NdotV = saturate(dot(N, -V));
    float NdotH = saturate(dot(N, H));

    float denom = min((NdotH * a2 - NdotH) * NdotH + 1.000001f, 1.0f);
    float D = (a2 / (denom * denom * 3.141592f)) * normFactor;

    float LdotH = 1.0f - abs(dot(Lspec, H));
    float LdotH2 = LdotH * LdotH;
    float Fterm = LdotH2 * LdotH2 * LdotH;
    float3 F = F0 + (1.0f - F0) * Fterm;

    float k = 2.0f - a;
    float vis = 1.0f / ((NdotV * k + a) * (NdotLs * k + a));
    float3 spec = F * (vis * D * NdotLs);

    float specAtten = (window / clampedDistSq) * specScale;
    float3 lightColor = asfloat(input.tc5.xyz);
    float3 totalLight = (diffuse * segLen + spec * specAtten) * lightColor;
    float3 diffLight = diffFactor * lightColor;

    PsOut o;
    o.color = totalLight * cb2[0].x;
    o.luma = dot(diffLight, float3(0.308600f, 0.609400f, 0.082000f)) * cb2[0].x;
    return o;
}
)HLSL";

// -----------------------------------------------------------------------------
// 2. DefLight_PS_A06033D8A3015744 — Full-Res Volumetric Spotlights (Cone Fog)
//    Optimization: reduces inner raymarch from 8 steps (0.125) to 4 midpoint
//    steps (0.25) with identical Riemann-sum weight, and replaces the redundant
//    10000x axis projection + sqrt inside the loop with abs(dot(rel, dir)).
// -----------------------------------------------------------------------------
const char kVolumetricSpotPsHlsl[] = R"HLSL(
cbuffer CB1 : register(b1) {
    float4 cb1[279];
};

cbuffer CB2 : register(b2) {
    float4 cb2[41];
};

SamplerState s0 : register(s0);
Texture2D<float4> t0 : register(t0);

struct PsIn {
    float3 tc0 : TEXCOORD0;
    float3 tc1 : TEXCOORD1;
};

float4 main(PsIn input) : SV_TARGET0 {
    float2 uv = (input.tc0.xy / input.tc0.z) * float2(0.5f, -0.5f) + 0.5f;
    float sceneDepth = t0.Sample(s0, uv).x;
    float3 camFwd = cb1[278].xyz;
    float3 rayDir = input.tc1 / dot(input.tc1, camFwd);

    uint lightCount = asuint(cb2[40].x);
    float3 camPos = cb1[274].xyz;
    float3 accum = float3(0.0f, 0.0f, 0.0f);

    [loop]
    for (uint i = 0u; i < lightCount; ++i) {
        float4 posRange = cb2[i];
        float4 dirExp = cb2[i + 8u];
        float4 coneParams = cb2[i + 16u];
        float4 colInt = cb2[i + 24u];
        float fadeDist = cb2[i + 32u].x;

        float3 lPos = posRange.xyz - camPos;
        float range = posRange.w;
        float3 lDir = dirExp.xyz;
        float cosOuter = coneParams.x;
        float cosInner = coneParams.y;
        float baseRad = coneParams.z;
        float apexOff = coneParams.w;

        float maxDepth = min(sceneDepth, dot(lPos, camFwd) + max(baseRad * 2.0f, range));
        float3 rayEnd = rayDir * maxDepth;
        float rangeEps = range + 0.02f;

        float3 apex = lPos - lDir * apexOff;
        float dEnd = dot(rayEnd - apex, lDir);
        float dCam = dot(-apex, lDir);
        bool forwardOrder = (dCam < dEnd);
        float3 pStart = forwardOrder ? float3(0.0f, 0.0f, 0.0f) : rayEnd;
        float3 pEnd = forwardOrder ? rayEnd : float3(0.0f, 0.0f, 0.0f);

        float3 negDir = -lDir;
        float planeNear = dot(lPos, negDir);
        float planeFar = dot(lPos + lDir * range, negDir);

        {
            float3 seg = pEnd - pStart;
            float denom = dot(seg, negDir);
            float t = (planeNear - dot(pStart, negDir)) / denom;
            if (t >= 0.0f && t <= 1.0f && abs(denom) > 0.001f) {
                pStart = pStart + seg * t;
            }
        }
        {
            float3 seg = pStart - pEnd;
            float denom = dot(seg, negDir);
            float t = (planeFar - dot(pEnd, negDir)) / denom;
            if (t >= 0.0f && t <= 1.0f && abs(denom) > 0.001f) {
                pEnd = pEnd + seg * t;
            }
        }

        float3 fromApexStart = pStart - apex;
        float hStart = dot(fromApexStart, lDir);
        float rStart = (hStart / range) * baseRad;
        float rStartSq = rStart * rStart;

        float3 fromApexEnd = pEnd - apex;
        float hEnd = dot(fromApexEnd, lDir);
        float rEnd = (hEnd / range) * baseRad;
        float rEndSq = rEnd * rEnd;

        float3 perpStart = pStart - (apex + lDir * hStart);
        float3 perpEnd = pEnd - (apex + lDir * hEnd);
        float perpStartSq = dot(perpStart, perpStart);
        float perpEndSq = dot(perpEnd, perpEnd);

        float zStart = dot(pStart - lPos, lDir);
        float zEnd = dot(pEnd - lPos, lDir);
        bool zValid = (zStart <= rangeEps && zStart >= -0.02f &&
                       zEnd <= rangeEps && zEnd >= -0.02f);
        bool startIn = (rStartSq >= perpStartSq);
        bool endIn = (rEndSq >= perpEndSq);
        bool bothIn = zValid && startIn && endIn;

        float3 hitA = pStart;
        float3 hitB = pEnd;
        bool validHit = bothIn;

        if (!bothIn) {
            float3 seg = pEnd - pStart;
            float segDotD = dot(seg, lDir);
            float3 segPerp = seg - lDir * segDotD;
            float3 startPerp = fromApexStart - lDir * hStart;

            float cos2 = cosOuter * cosOuter;
            float sin2 = 1.0f - cos2;

            float qa = cos2 * dot(segPerp, segPerp) - sin2 * segDotD * segDotD;
            float qbHalf = cos2 * dot(segPerp, startPerp) - sin2 * hStart * segDotD;
            float qb = qbHalf * 2.0f;
            float qc = cos2 * dot(startPerp, startPerp) - sin2 * hStart * hStart;
            float disc = qb * qb - 4.0f * qa * qc;

            float sqrtDisc = sqrt(max(disc, 0.0f));
            float inv2a = 1.0f / (2.0f * qa);
            float t1 = (-qb + sqrtDisc) * inv2a;
            float t0Root = (-qb - sqrtDisc) * inv2a;

            bool segOk;
            if (startIn) {
                float tExit = max(t1, t0Root);
                segOk = (tExit >= 0.0f && tExit <= 1.0f);
                hitA = pStart;
                hitB = pStart + seg * tExit;
            } else if (endIn) {
                float tEntry = (t0Root >= 0.0f && t1 >= 0.0f) ? min(t1, t0Root) : max(t1, t0Root);
                segOk = (tEntry >= 0.0f && tEntry <= 1.0f);
                hitA = pStart + seg * tEntry;
                hitB = pEnd;
            } else {
                segOk = (t0Root >= 0.0f && t0Root <= 1.0f && t1 >= 0.0f && t1 <= 1.0f);
                hitA = pStart + seg * saturate(t0Root);
                hitB = pStart + seg * saturate(t1);
            }

            float zA = dot(hitA - lPos, lDir);
            float zB = dot(hitB - lPos, lDir);
            float hA = dot(hitA - apex, lDir);
            float rA = (hA / range) * baseRad;
            float hB = dot(hitB - apex, lDir);
            float rB = (hB / range) * baseRad;
            float3 pA = hitA - (apex + lDir * hA);
            float3 pB = hitB - (apex + lDir * hB);

            validHit = (disc > 0.0f) && segOk &&
                       (zA <= rangeEps && zA >= -0.02f) &&
                       (zB <= rangeEps && zB >= -0.02f) &&
                       (rA * rA + 0.1f >= dot(pA, pA)) &&
                       (rB * rB + 0.1f >= dot(pB, pB));
        }

        float lightScatter = 0.0f;
        if (validHit) {
            float3 seg = hitB - hitA;
            float segLen = length(seg);
            float stepLen = segLen * 0.25f;
            float3 stepVec = seg * 0.25f;
            float invCosRange = 1.0f / (cosInner - cosOuter);
            float invRange = 1.0f / range;
            bool hasFade = (fadeDist > 0.01f);
            float invFade = 1.0f / fadeDist;
            float invDirLen = rsqrt(max(dot(lDir, lDir), 1e-12f));

            float3 cur = hitA - apex;
            [unroll]
            for (int step = 0; step < 4; ++step) {
                float3 mid = cur + stepVec * 0.5f;
                float midDist = length(mid);
                float3 midDir = mid / midDist;

                float coneT = saturate((dot(midDir, lDir) - cosOuter) * invCosRange);
                float spot = (coneT > 0.0f) ? min(pow(coneT, dirExp.w), 1.0f) : 0.0f;
                float radial = max(1.0f / max(midDist - apexOff, 0.000010f) - invRange, 0.0f);
                float contrib = radial * spot;

                float fade = 1.0f;
                if (hasFade) {
                    float3 fromLight = (apex + cur) - lPos;
                    float projDist = abs(dot(fromLight, lDir)) * invDirLen;
                    float f = saturate(projDist * invFade);
                    fade = f * f * (3.0f - 2.0f * f);
                }

                lightScatter += (stepLen * contrib) * fade;
                cur += stepVec;
            }
        }

        accum += (lightScatter * colInt.xyz) * colInt.w;
    }

    return float4(accum * cb1[90].y, 1.0f);
}
)HLSL";

// -----------------------------------------------------------------------------
// 3. SSAO_CS_9347F8FC2DCE0248 — Deinterleaved SSAO (16 slices, 16x16x1)
//    Optimization: reduces unrolled 3-direction x 4-step (24-tap) depth kernel
//    to 3-direction x 2-step (12-tap) midpoint kernel preserving full radius,
//    directional symmetry, and normalized AO intensity (2.0x cb0[5].w).
// -----------------------------------------------------------------------------
const char kFastSsaoCsHlsl[] = R"HLSL(
cbuffer CB0 : register(b0) {
    float4 cb0[11];
};

struct SsaoDirTriple {
    float4 d0;
    float4 d1;
    float4 d2;
};

SamplerState s0 : register(s0);
Texture2D<float4> t0 : register(t0);
Texture2DArray<float4> t1 : register(t1);
StructuredBuffer<SsaoDirTriple> t2 : register(t2);
RWTexture2DArray<float> u0 : register(u0);

float evalAoTap(float2 sampleUv, float sliceF, float3 centerPos, float3 N, float invR2) {
    float2 uv = saturate(sampleUv);
    float z = t1.SampleLevel(s0, float3(uv, sliceF), 0.0f).x;
    float3 p = float3((cb0[4].xy * uv + cb0[4].zw) * z, z);
    float3 delta = p - centerPos;
    float distSq = dot(delta, delta);
    float aoAngle = saturate(dot(N, delta) * rsqrt(distSq) - cb0[5].z);
    float aoFalloff = saturate(1.0f - distSq * invR2);
    return aoAngle * aoFalloff;
}

float evalAoDir(float3 dir, float2 baseUv, float sliceF, float3 centerPos, float3 N, float invR2) {
    float2 dirUv = dir.xy * cb0[2].zw;
    float2 stepUv = dirUv * cb0[5].x;
    float2 off0 = dirUv * ((dir.z + 1.25f) * cb0[5].x);
    float2 off1 = off0 + stepUv * 2.0f;

    float sum = 0.0f;
    sum += evalAoTap(baseUv + off0, sliceF, centerPos, N, invR2);
    sum += evalAoTap(baseUv - off0, sliceF, centerPos, N, invR2);
    sum += evalAoTap(baseUv + off1, sliceF, centerPos, N, invR2);
    sum += evalAoTap(baseUv - off1, sliceF, centerPos, N, invR2);
    return sum;
}

[numthreads(16, 16, 1)]
void main(uint3 tid : SV_DispatchThreadID, uint3 gid : SV_GroupID) {
    int sliceZ = (int)gid.z;
    if (asint(cb0[2].x) < (int)tid.x || asint(cb0[2].y) < (int)tid.y || 15 < sliceZ) {
        return;
    }

    uint fullX = (tid.x << 2) | (gid.z & 3u);
    uint fullY = (tid.y << 2) + (gid.z >> 2);
    float2 baseUv = (float2(tid.xy) + 0.5f) * cb0[2].zw;
    float sliceF = (float)gid.z;

    float centerZ = t1.SampleLevel(s0, float3(baseUv, sliceF), 0.0f).x;
    float3 centerPos = float3((cb0[4].xy * baseUv + cb0[4].zw) * centerZ, centerZ);

    float3 N;
    if (asuint(cb0[7].y) == 0u) {
        N = t0.Load(int3(fullX, fullY, 0)).xyz * 2.0f - 1.0f;
    } else {
        float2 nUv = float2(fullX, fullY) * cb0[1].zw + 0.5f * cb0[1].zw;
        float3 nRaw = t0.SampleLevel(s0, nUv, 0.0f).yzw;
        int mode = asint(cb0[3].w);
        if (mode == 0) {
            float2 enc = nRaw.xy * 4.0f - 2.0f;
            float encLenSq = dot(enc, enc);
            float g = sqrt(max(1.0f - encLenSq * 0.25f, 0.0f));
            N = normalize(float3(enc * g, encLenSq * 0.5f - 1.0f));
        } else if (mode == 1) {
            float3 n = normalize(nRaw * 2.0f - 1.0f);
            N = normalize(float3(dot(cb0[8].xyz, n), dot(cb0[9].xyz, n), dot(cb0[10].xyz, n)));
        } else {
            N = float3(0.0f, 0.0f, 0.0f);
        }
    }

    float radius = centerZ * cb0[5].y;
    float invR2 = rcp(radius * radius);

    SsaoDirTriple dirs = t2[gid.z];
    float ao = 0.0f;
    ao += evalAoDir(dirs.d0.xyz, baseUv, sliceF, centerPos, N, invR2);
    ao += evalAoDir(dirs.d1.xyz, baseUv, sliceF, centerPos, N, invR2);
    ao += evalAoDir(dirs.d2.xyz, baseUv, sliceF, centerPos, N, invR2);

    u0[uint3(tid.xy, gid.z)] = saturate(ao * (cb0[5].w * 2.0f));
}
)HLSL";

// -----------------------------------------------------------------------------
// 4. DefLight_CS_5998146D464F5C0E — Clustered Deferred IBL / Environment Probes
//    Optimization: replaces the inner 8-corner trilinear SH irradiance lookup
//    (48 scalar ld_structured + 48 f16tof32 + x0[2] indexable temp spill per
//    probe per pixel) with C0-continuous 4-corner tetrahedral interpolation
//    (24 ld_structured, 24 f16tof32, zero x0[2] spill, and immediate per-corner
//    SH dot-product evaluation to cut register pressure).
// -----------------------------------------------------------------------------
const char kClusteredIblCsHlsl[] = R"HLSL(
cbuffer CB0 : register(b0) {
    float4 cb0[28];
};

cbuffer CB1 : register(b1) {
    float4 cb1[27];
};

cbuffer CB2 : register(b2) {
    float4 cb2[1];
};

SamplerState s0 : register(s0);
SamplerState s1 : register(s1);

ByteAddressBuffer t0 : register(t0);
ByteAddressBuffer t1 : register(t1);
StructuredBuffer<uint2> t2 : register(t2);
Texture2D<float4> t3 : register(t3);
Texture2D<uint4> t4 : register(t4);
StructuredBuffer<uint> t5 : register(t5);
TextureCubeArray<float4> t6 : register(t6);
Buffer<float> t7 : register(t7);
Texture2D<float4> t8 : register(t8);
Texture2D<float4> t9 : register(t9);
Texture2D<float4> t10 : register(t10);
Texture2D<float4> t11 : register(t11);

RWTexture2D<float4> u0 : register(u0);
RWTexture2D<float4> u1 : register(u1);

float3 evalShNode(uint nodeIdx, float4 nLocal4) {
    uint idx6 = nodeIdx * 6u;
    uint r01 = t5[idx6 + 0u];
    uint r23 = t5[idx6 + 1u];
    float4 shR = float4(
        f16tof32(r01 & 0xFFFFu), f16tof32(r01 >> 16),
        f16tof32(r23 & 0xFFFFu), f16tof32(r23 >> 16));

    uint g01 = t5[idx6 + 2u];
    uint g23 = t5[idx6 + 3u];
    float4 shG = float4(
        f16tof32(g01 & 0xFFFFu), f16tof32(g01 >> 16),
        f16tof32(g23 & 0xFFFFu), f16tof32(g23 >> 16));

    uint b01 = t5[idx6 + 4u];
    uint b23 = t5[idx6 + 5u];
    float4 shB = float4(
        f16tof32(b01 & 0xFFFFu), f16tof32(b01 >> 16),
        f16tof32(b23 & 0xFFFFu), f16tof32(b23 >> 16));

    return float3(dot(shR, nLocal4), dot(shG, nLocal4), dot(shB, nLocal4));
}

[numthreads(8, 8, 1)]
void main(uint3 gid : SV_GroupID, uint3 gtid : SV_GroupThreadID) {
    uint tileSize = asuint(cb0[1].w);
    uint2 screenSize = asuint(cb0[0].xy);
    uint subTilesPerDim = tileSize >> 3;
    uint subTilesPerTile = subTilesPerDim * subTilesPerDim;
    uint flatGid = (gid.x << 7) + gid.y;
    uint tileIdx = flatGid / subTilesPerTile;
    uint subIdx = flatGid % subTilesPerTile;

    uint2 numTiles = (screenSize + (tileSize - 1u)) / tileSize;
    uint2 tileXY = numTiles;
    if (tileIdx < numTiles.x * numTiles.y) {
        tileXY = t2[tileIdx];
    }

    uint2 subXY = uint2(subIdx % subTilesPerDim, subIdx / subTilesPerDim);
    uint2 blockXY = tileXY * subTilesPerDim + subXY;
    uint2 px = (blockXY << 3) | (gtid.xy & 7u);
    if (px.x >= screenSize.x || px.y >= screenSize.y) {
        return;
    }

    int3 px3 = int3(px, 0);
    float depth = t3.Load(px3).x;
    if (!(depth < 9999999827968.0f)) {
        return;
    }

    uint2 clusterXY = (blockXY << 3) / tileSize;
    float4 gAlbedo = t10.Load(px3);
    uint flags = (uint)(gAlbedo.w * 255.0f + 0.5f);

    float3 gNormRough = t9.Load(px3).xyz;
    float2 enc = gNormRough.yz * 4.0f - 2.0f;
    float encLenSq = dot(enc, enc);
    float g = sqrt(max(1.0f - encLenSq * 0.25f, 0.0f));
    float3 N = normalize(float3(enc * g, encLenSq * 0.5f - 1.0f));
    float rough = clamp(gNormRough.x, 0.05f, 1.0f);

    float4 gSpec = t11.Load(px3);
    float3 F0 = gSpec.xyz;
    float2 aoFactor;
    if ((flags & 128u) != 0u) {
        aoFactor = float2(1.0f, 1.0f);
    } else {
        if ((flags & 64u) != 0u) {
            F0.yz = F0.xx;
        }
        float invAo = 1.0f - gSpec.w;
        aoFactor = 1.0f - invAo * cb1[24].zw;
    }

    int clusterZ = clamp((int)(log2(depth) * cb0[0].z * 0.693147f + cb0[0].w), 0, (int)asuint(cb0[1].z) - 1);
    uint clusterDimX = asuint(cb0[1].x);
    uint clusterDimY = asuint(cb0[1].y);
    uint clusterIdx = (uint)clusterZ * (clusterDimX * clusterDimY) + clusterXY.y * clusterDimX + clusterXY.x;

    float2 uv = (float2(px) + 0.5f) / float2(screenSize);
    float3 uv1 = float3(uv, 1.0f);
    float3 viewRay = float3(
        dot(cb0[10].xyw, uv1),
        dot(cb0[11].xyw, uv1),
        dot(cb0[12].xyw, uv1));
    float3 viewPos = viewRay * depth;
    float3 V = normalize(viewPos);

    uint2 probeCounts = t0.Load2(clusterIdx * 2372u + 24u);
    uint diffProbeCount = probeCounts.x;
    uint specProbeCount = probeCounts.y;

    float3 R = V - 2.0f * dot(V, N) * N;

    uint stencil = t4.Load(px3).y;
    uint stencilMask = asuint(cb1[26].y);
    bool skyOnly = ((stencil & stencilMask) == stencilMask);

    // 1. Diffuse irradiance probes (with 4-corner tetrahedral SH interpolation)
    uint diffStart = skyOnly ? (max(diffProbeCount, 1u) - 1u) : 0u;
    float3 diffAccum = float3(0.0f, 0.0f, 0.0f);
    float globalWeight = 0.0f;
    float totalWeight = 0.000010f;

    [loop]
    for (uint i = diffStart; i < diffProbeCount; ++i) {
        uint probeIdx = t0.Load(clusterIdx * 2372u + 2084u + i * 4u);
        uint base96 = probeIdx * 96u + asuint(cb0[25].w);
        uint4 d0 = t1.Load4(base96);
        uint probeType = d0.w;
        float4 d2 = asfloat(t1.Load4(base96 + 32u));
        float4 d3 = asfloat(t1.Load4(base96 + 48u));
        float3 d4 = asfloat(t1.Load3(base96 + 64u));
        float4 clipPlane = float4(0.0f, 0.0f, 0.0f, 0.0f);
        if (probeType == 4u) {
            clipPlane = asfloat(t1.Load4(base96 + 80u));
        }

        uint base32 = (probeIdx << 5) + asuint(cb0[26].x);
        uint4 gridInfo = t1.Load4(base32);
        float2 probeParams = asfloat(t1.Load2(base32 + 16u));
        float remWeight = 1.0f - totalWeight;

        if (probeType == 0u) {
            float4 nLocal4 = float4(dot(d2.xyz, N), dot(d3.xyz, N), dot(d4, N), 1.0f);
            float3 shCol = evalShNode(gridInfo.w / 24u, nLocal4) * probeParams.x;
            diffAccum += shCol * remWeight;
            globalWeight += remWeight;
            totalWeight = 1.0f;
            break;
        }

        float3 halfExt = asfloat(t1.Load3(base96 + 16u));
        float3 rel = viewPos - asfloat(d0.xyz);
        float3 localPos = float3(dot(d2.xyz, rel), dot(d3.xyz, rel), dot(d4, rel));
        float3 normPos = localPos / halfExt;
        if (any(abs(normPos) > 1.0f)) {
            continue;
        }

        float probeWeight;
        if (probeType == 1u || probeType == 3u || probeType == 4u) {
            float blend = max(probeParams.y, 0.000010f);
            float3 edge = (abs(localPos) - (halfExt - blend)) / blend;
            probeWeight = saturate(1.0f - max(max(edge.z, edge.y), edge.x));
            if (probeType == 3u) {
                float tZ = saturate((localPos.z / halfExt.z + 1.0f) * 0.5f);
                float radScale = tZ * (d2.w - d3.w) + d3.w;
                float cylW = saturate((halfExt.x * radScale - length(localPos.xy)) / blend);
                probeWeight = min(cylW, probeWeight);
            } else if (probeType == 4u) {
                float planeDist = (dot(clipPlane.xyz, viewPos) + clipPlane.w) / length(clipPlane.xyz);
                probeWeight *= saturate(planeDist / blend);
            }
        } else {
            float blend = max(probeParams.y, 0.000010f);
            probeWeight = max(1.0f - (length(rel) + blend) / blend, 0.0f);
        }

        if (probeWeight <= 0.0f) {
            continue;
        }

        float3 uvw = (normPos + 1.0f) * 0.5f * float3(gridInfo.xyz);
        uint3 baseCell = uint3(uvw);
        uint3 maxCell = gridInfo.xyz - 1u;
        float3 f = frac(uvw);

        uint3 o1;
        uint3 o2;
        float w0;
        float w1;
        float w2;
        float w3;
        [flatten]
        if (f.x >= f.y) {
            if (f.y >= f.z) {
                o1 = uint3(1u, 0u, 0u); o2 = uint3(1u, 1u, 0u);
                w0 = 1.0f - f.x; w1 = f.x - f.y; w2 = f.y - f.z; w3 = f.z;
            } else if (f.x >= f.z) {
                o1 = uint3(1u, 0u, 0u); o2 = uint3(1u, 0u, 1u);
                w0 = 1.0f - f.x; w1 = f.x - f.z; w2 = f.z - f.y; w3 = f.y;
            } else {
                o1 = uint3(0u, 0u, 1u); o2 = uint3(1u, 0u, 1u);
                w0 = 1.0f - f.z; w1 = f.z - f.x; w2 = f.x - f.y; w3 = f.y;
            }
        } else {
            if (f.z >= f.y) {
                o1 = uint3(0u, 0u, 1u); o2 = uint3(0u, 1u, 1u);
                w0 = 1.0f - f.z; w1 = f.z - f.y; w2 = f.y - f.x; w3 = f.x;
            } else if (f.z >= f.x) {
                o1 = uint3(0u, 1u, 0u); o2 = uint3(0u, 1u, 1u);
                w0 = 1.0f - f.y; w1 = f.y - f.z; w2 = f.z - f.x; w3 = f.x;
            } else {
                o1 = uint3(0u, 1u, 0u); o2 = uint3(1u, 1u, 0u);
                w0 = 1.0f - f.y; w1 = f.y - f.x; w2 = f.x - f.z; w3 = f.z;
            }
        }

        uint baseNode = gridInfo.w / 24u;
        uint dimX = gridInfo.x;
        uint dimY = gridInfo.y;
        uint3 c0 = min(baseCell, maxCell);
        uint3 c1 = min(baseCell + o1, maxCell);
        uint3 c2 = min(baseCell + o2, maxCell);
        uint3 c3 = min(baseCell + uint3(1u, 1u, 1u), maxCell);

        float4 nLocal4 = float4(dot(d2.xyz, N), dot(d3.xyz, N), dot(d4, N), 1.0f);
        float3 shSum =
            evalShNode(baseNode + (c0.z * dimY + c0.y) * dimX + c0.x, nLocal4) * w0 +
            evalShNode(baseNode + (c1.z * dimY + c1.y) * dimX + c1.x, nLocal4) * w1 +
            evalShNode(baseNode + (c2.z * dimY + c2.y) * dimX + c2.x, nLocal4) * w2 +
            evalShNode(baseNode + (c3.z * dimY + c3.y) * dimX + c3.x, nLocal4) * w3;

        float w = min(remWeight, probeWeight);
        diffAccum += (shSum * probeParams.x) * w;
        totalWeight += w;
        if (totalWeight >= 1.0f) {
            diffAccum /= max(totalWeight, 1.0f);
            break;
        }
    }

)HLSL"
R"HLSL(
    // 2. Planet atmospheric bounce
    float3 diffIrrad = diffAccum * cb1[26].w;
    if (asuint(cb2[0].x) != 0u && globalWeight >= 0.001f) {
        uint planetCount = t0.Load(clusterIdx * 2372u + 32u);
        [loop]
        for (uint p = 0u; p < planetCount; ++p) {
            uint pIdx = t0.Load(clusterIdx * 2372u + 2340u + p * 4u);
            float4 pSphere = asfloat(t1.Load4((pIdx << 4) + asuint(cb0[26].w)));
            uint pBase48 = pIdx * 48u + asuint(cb0[27].x);
            uint4 pData0 = t1.Load4(pBase48);
            float4 pData1 = asfloat(t1.Load4(pBase48 + 16u));
            float pInnerRad = asfloat(t1.Load(pBase48 + 32u));

            float3 toSurf = viewPos - pSphere.xyz;
            float pDist = length(toSurf);
            float3 up = toSurf / pDist;
            float3 sunDir = asfloat(pData0.yzw);

            float3 tangent = normalize(cross(normalize(cross(up, sunDir)), up));
            float lutU = saturate(((dot(tangent, N) + 1.0f) * 0.05f - 0.05f + dot(up, sunDir) + 1.0f) * 0.5f);
            float nDotUp = (dot(up, N) + 1.0f) * 0.5f;
            float midRad = (pSphere.w - pInnerRad) * 0.5f + pInnerRad;
            float heightFade = 1.0f - saturate((pDist - midRad) / (pSphere.w - midRad));

            float lutF = lutU * 63.0f;
            uint lutIdx = (uint)lutF * 3u + (pData0.x >> 2);
            float lutFrac = frac(lutF);
            float3 lut0 = float3(t7[lutIdx], t7[lutIdx + 1u], t7[lutIdx + 2u]);
            float3 lut1 = float3(t7[lutIdx + 3u], t7[lutIdx + 4u], t7[lutIdx + 5u]);
            float3 bounce = lerp(lut0, lut1, lutFrac) * nDotUp * heightFade * pData1.w * globalWeight * pData1.xyz;
            diffIrrad += bounce * 0.318317f;
        }
    }

    float3 diffLit = gAlbedo.xyz * diffIrrad;
    float3 albedoPos = max(gAlbedo.xyz, 0.0f);
    float3 minDiff = albedoPos * rsqrt(dot(albedoPos, albedoPos)) * cb0[21].w;
    float3 finalDiff = max(minDiff, diffLit);
    float3 ambientOut = max(diffIrrad, cb0[21].w) * aoFactor.x;

    // 3. Specular cubemap probes
    uint specStart = skyOnly ? (max(specProbeCount, 1u) - 1u) : 0u;
    float NdotV = saturate(dot(N, -V));
    float2 brdf = t8.SampleLevel(s1, float2(rough, NdotV), 0.0f).xy;
    float3 specBrdf = F0 * brdf.x + brdf.y;
    float specMip = min(sqrt(rough) * 8.0f, 7.0f);

    float3 specAccum = float3(0.0f, 0.0f, 0.0f);
    float specWeight = 0.000010f;

    [loop]
    for (uint s = specStart; s < specProbeCount; ++s) {
        uint sIdx = t0.Load(clusterIdx * 2372u + 2212u + s * 4u);
        uint base160 = sIdx * 160u + asuint(cb0[26].y);
        uint base48 = sIdx * 48u + asuint(cb0[26].z);

        float4 sPosRad = asfloat(t1.Load4(base160 + 80u));
        float4 sAxisX = asfloat(t1.Load4(base160 + 112u));
        float3 sAxisY = asfloat(t1.Load3(base160 + 128u));
        float3 sAxisZ = asfloat(t1.Load3(base160 + 144u));

        uint4 sMeta0 = t1.Load4(base48);
        uint2 sMeta1 = t1.Load2(base48 + 16u);
        int parallaxTypeSigned = asint(sMeta1.y);
        uint parallaxTypeAbs = (uint)max(-parallaxTypeSigned, parallaxTypeSigned);

        float4 sClipPlane = float4(0.0f, 0.0f, 0.0f, 0.0f);
        if (sMeta0.w == 4u || parallaxTypeAbs == 4u) {
            sClipPlane = asfloat(t1.Load4(base48 + 32u));
        }

        float inflW;
        if (sMeta0.w == 0u) {
            inflW = 1.0f;
        } else {
            float3 rel = viewPos - sPosRad.xyz;
            if (sMeta0.w == 1u || sMeta0.w == 3u || sMeta0.w == 4u) {
                float4 sHalfExt = asfloat(t1.Load4(base160 + 96u));
                float3 localP = float3(dot(sAxisX.xyz, rel), dot(sAxisY, rel), dot(sAxisZ, rel));
                float blend = max(asfloat(sMeta0.z), 0.000010f);
                float3 edge = (abs(localP) - (sHalfExt.xyz - blend)) / blend;
                inflW = saturate(1.0f - max(max(edge.z, edge.y), edge.x));
                if (sMeta0.w == 3u) {
                    float tZ = saturate((localP.z / sHalfExt.z + 1.0f) * 0.5f);
                    float radScale = tZ * (sAxisX.w - sHalfExt.w) + sHalfExt.w;
                    inflW = min(inflW, saturate((sHalfExt.x * radScale - length(localP.xy)) / blend));
                } else if (sMeta0.w == 4u) {
                    float planeDist = (dot(sClipPlane.xyz, viewPos) + sClipPlane.w) / length(sClipPlane.xyz);
                    inflW *= saturate(planeDist / blend);
                }
            } else {
                float blend = max(asfloat(sMeta0.z), 0.000010f);
                inflW = saturate(1.0f - (length(rel) - (sPosRad.w - blend)) / blend);
            }
            if (inflW <= 0.0f) {
                continue;
            }
        }

        float4 pAxisYFlag = asfloat(t1.Load4(base160 + 48u));
        float3 reflDir = R;
        float paraW = 1.0f;

        if (asuint(pAxisYFlag.w) != 0u && parallaxTypeAbs != 0u) {
            float4 pPosRad = asfloat(t1.Load4(base160));
            bool doParallax = (parallaxTypeSigned > 0);
            float3 pRel = viewPos - pPosRad.xyz;

            if (parallaxTypeAbs == 1u || parallaxTypeAbs == 3u || parallaxTypeAbs == 4u) {
                float4 pHalfExt = asfloat(t1.Load4(base160 + 16u));
                float4 pAxisX = asfloat(t1.Load4(base160 + 32u));
                float3 pAxisZ = asfloat(t1.Load3(base160 + 64u));
                float3 pLocal = float3(dot(pAxisX.xyz, pRel), dot(pAxisYFlag.xyz, pRel), dot(pAxisZ, pRel));
                float pBlend = max(asfloat(sMeta1.x), 0.000010f);
                float3 pEdge = (abs(pLocal) - (pHalfExt.xyz - pBlend)) / pBlend;
                paraW = saturate(1.0f - max(max(pEdge.z, pEdge.y), pEdge.x));
                if (parallaxTypeAbs == 3u) {
                    float tZ = saturate((pLocal.z / pHalfExt.z + 1.0f) * 0.5f);
                    float radScale = tZ * (pAxisX.w - pHalfExt.w) + pHalfExt.w;
                    paraW = min(paraW, saturate((pHalfExt.x * radScale - length(pLocal.xy)) / pBlend));
                } else if (parallaxTypeAbs == 4u) {
                    float planeDist = (dot(sClipPlane.xyz, viewPos) + sClipPlane.w) / length(sClipPlane.xyz);
                    paraW *= saturate(planeDist / pBlend);
                }
                if (paraW <= 0.0f) {
                    continue;
                }
                if (doParallax) {
                    float3 rLocal = float3(dot(pAxisX.xyz, R), dot(pAxisYFlag.xyz, R), dot(pAxisZ, R));
                    float3 invR = 1.0f / rLocal;
                    float3 tMinV = -invR * pLocal - abs(invR) * pHalfExt.xyz;
                    float3 tMaxV = abs(invR) * pHalfExt.xyz - invR * pLocal;
                    float tMin = max(max(tMinV.z, tMinV.y), tMinV.x);
                    float tMax = min(min(tMaxV.z, tMaxV.y), tMaxV.x);
                    if (!(tMax < tMin || tMax < 0.0f)) {
                        reflDir = normalize((viewPos + R * tMax) - sPosRad.xyz);
                    }
                }
            } else {
                float pBlend = max(asfloat(sMeta1.x), 0.000010f);
                float pDistSq = dot(pRel, pRel);
                paraW = saturate(1.0f - (sqrt(pDistSq) - (pPosRad.w - pBlend)) / pBlend);
                if (paraW <= 0.0f) {
                    continue;
                }
                if (doParallax) {
                    float b = dot(R, pRel);
                    float disc = (2.0f * b) * (2.0f * b) - 4.0f * (pDistSq - pPosRad.w * pPosRad.w);
                    if (disc > 0.0f) {
                        float tHit = clamp((-2.0f * b + sqrt(disc)) * 0.5f, 0.0f, 10000.0f);
                        reflDir = (viewPos + (pRel + R * tHit)) - sPosRad.xyz;
                    }
                }
            }
        }

        float3 cubeDir = float3(dot(sAxisX.xyz, reflDir), dot(sAxisY, reflDir), dot(sAxisZ, reflDir));
        float combinedW = inflW * paraW;
        float3 specSample = t6.SampleLevel(s0, float4(cubeDir, (float)sMeta0.x), specMip).xyz;
        float3 specContrib = specBrdf * specSample * asfloat(sMeta0.y);
        float w = min(combinedW, 1.0f - specWeight);
        specAccum += specContrib * w;
        specWeight += w;
        if (specWeight >= 1.0f) {
            specAccum /= max(specWeight, 1.0f);
            break;
        }
    }

    float3 finalSpec = specAccum * cb1[26].w * aoFactor.y;
    float3 out0 = (finalDiff * aoFactor.x + finalSpec) * cb1[26].z;
    float4 prev0 = u0[px];
    u0[px] = prev0 + float4(out0, 1.0f);

    float3 out1 = ambientOut * cb1[26].z;
    float4 prev1 = u1[px];
    u1[px] = prev1 + float4(out1, 1.0f);
}
)HLSL";

} // namespace

const char* getShaderOptHlslSource(ShaderOptSlot slot) noexcept {
    switch (slot) {
        case ShaderOptSlot::TubeLightPs:         return kTubeLightPsHlsl;
        case ShaderOptSlot::VolumetricSpotPs:    return kVolumetricSpotPsHlsl;
        case ShaderOptSlot::DeinterleavedSsaoCs: return kFastSsaoCsHlsl;
        case ShaderOptSlot::ClusteredIblCs:      return kClusteredIblCsHlsl;
        default:                                 return nullptr;
    }
}

void setEnabled(bool deferredLightCulling, bool fastVolumetricSpots, bool fastSsao, bool fastClusteredIbl,
    bool fastRingVolumetrics, bool fastRingSprites, bool fastCockpitGlass) noexcept {
    s_deferred_light_culling.store(deferredLightCulling, std::memory_order_relaxed);
    s_fast_volumetric_spots.store(fastVolumetricSpots, std::memory_order_relaxed);
    s_fast_ssao.store(fastSsao, std::memory_order_relaxed);
    s_fast_clustered_ibl.store(fastClusteredIbl, std::memory_order_relaxed);
    s_fast_ring_volumetrics.store(fastRingVolumetrics, std::memory_order_relaxed);
    s_fast_ring_sprites.store(fastRingSprites, std::memory_order_relaxed);
    s_fast_cockpit_glass.store(fastCockpitGlass, std::memory_order_relaxed);
}

bool isGroupEnabled(ShaderOptGroup group) noexcept {
    switch (group) {
        case ShaderOptGroup::DeferredLightCulling:
            return s_deferred_light_culling.load(std::memory_order_relaxed);
        case ShaderOptGroup::FastVolumetricSpots:
            return s_fast_volumetric_spots.load(std::memory_order_relaxed);
        case ShaderOptGroup::FastSsao:
            return s_fast_ssao.load(std::memory_order_relaxed);
        case ShaderOptGroup::FastClusteredIbl:
            return s_fast_clustered_ibl.load(std::memory_order_relaxed);
        case ShaderOptGroup::FastRingVolumetrics:
            return s_fast_ring_volumetrics.load(std::memory_order_relaxed);
        case ShaderOptGroup::FastRingSprites:
            return s_fast_ring_sprites.load(std::memory_order_relaxed);
        case ShaderOptGroup::FastCockpitGlass:
            return s_fast_cockpit_glass.load(std::memory_order_relaxed);
    }
    return false;
}

bool isAnyPixelOptEnabled() noexcept {
    return s_deferred_light_culling.load(std::memory_order_relaxed) ||
           s_fast_volumetric_spots.load(std::memory_order_relaxed) ||
           s_fast_ring_volumetrics.load(std::memory_order_relaxed) ||
           s_fast_ring_sprites.load(std::memory_order_relaxed) ||
           s_fast_cockpit_glass.load(std::memory_order_relaxed);
}

bool isAnyComputeOptEnabled() noexcept {
    return s_fast_ssao.load(std::memory_order_relaxed) ||
           s_fast_clustered_ibl.load(std::memory_order_relaxed);
}

ShaderOptStats getStats() noexcept {
    ShaderOptStats st{};
    st.compiledMask = s_compiled_mask.load(std::memory_order_relaxed);
    st.failedMask = s_failed_mask.load(std::memory_order_relaxed);
    for (size_t i = 0; i < kSlotCount; ++i) {
        st.swaps[i] = s_swap_counts[i].load(std::memory_order_relaxed);
    }
    return st;
}

#ifdef _WIN32

void onPixelShaderCreated(ID3D11Device* device, uint64_t hash,
    ID3D11PixelShader* origPs, RawCreatePixelShaderFn rawCreatePs) {
    if (!device || !origPs || !rawCreatePs) return;
    const int idx = findShaderOptIndex(ShaderDumpStage::Pixel, hash);
    if (idx < 0) return;

    const auto& entry = kShaderOptEntries[static_cast<size_t>(idx)];
    const char* src = getShaderOptHlslSource(entry.slot);
    if (!src) return;

    Microsoft::WRL::ComPtr<ID3DBlob> code;
    Microsoft::WRL::ComPtr<ID3DBlob> err;
    const HRESULT cHr = edpe::compileShaderCached(
        src, std::strlen(src), entry.name, nullptr, nullptr,
        entry.entryPoint, entry.targetProfile, edpe::d3dCompileOptFlags(), 0,
        &code, &err);
    if (FAILED(cHr) || !code || !code->GetBufferPointer() || code->GetBufferSize() == 0) {
        s_failed_mask.fetch_or(1u << static_cast<uint32_t>(idx), std::memory_order_relaxed);
        const char* errText = (err && err->GetBufferPointer())
            ? static_cast<const char*>(err->GetBufferPointer()) : "no details";
        wchar_t msg[512];
        swprintf_s(msg, L"EDPE: ShaderOpt compile FAILED [%hs] hash=0x%016llX hr=0x%08X: %.240hs",
            entry.name, static_cast<unsigned long long>(hash), static_cast<unsigned>(cHr), errText);
        EdpeLog(msg);
        return;
    }

    Microsoft::WRL::ComPtr<ID3D11PixelShader> optPs;
    const HRESULT crHr = rawCreatePs(
        device, code->GetBufferPointer(), code->GetBufferSize(), nullptr, &optPs);
    if (FAILED(crHr) || !optPs) {
        s_failed_mask.fetch_or(1u << static_cast<uint32_t>(idx), std::memory_order_relaxed);
        wchar_t msg[256];
        swprintf_s(msg, L"EDPE: ShaderOpt CreatePixelShader FAILED [%hs] hash=0x%016llX hr=0x%08X",
            entry.name, static_cast<unsigned long long>(hash), static_cast<unsigned>(crHr));
        EdpeLog(msg);
        return;
    }

    optPs->SetPrivateData(kEdpeShaderHashGuid, sizeof(hash), &hash);
    if (FAILED(origPs->SetPrivateDataInterface(kEdpeOptShaderInterfaceGuid, optPs.Get()))) {
        s_failed_mask.fetch_or(1u << static_cast<uint32_t>(idx), std::memory_order_relaxed);
        return;
    }

    s_orig_shader_ptrs[static_cast<size_t>(idx)].store(origPs, std::memory_order_release);
    s_compiled_mask.fetch_or(1u << static_cast<uint32_t>(idx), std::memory_order_relaxed);

    wchar_t msg[256];
    swprintf_s(msg, L"EDPE: ShaderOpt ready [%hs] hash=0x%016llX (%zuB DXBC)",
        entry.name, static_cast<unsigned long long>(hash), code->GetBufferSize());
    EdpeLog(msg);
}

void onComputeShaderCreated(ID3D11Device* device, uint64_t hash,
    ID3D11ComputeShader* origCs, RawCreateComputeShaderFn rawCreateCs) {
    if (!device || !origCs || !rawCreateCs) return;
    const int idx = findShaderOptIndex(ShaderDumpStage::Compute, hash);
    if (idx < 0) return;

    const auto& entry = kShaderOptEntries[static_cast<size_t>(idx)];
    const char* src = getShaderOptHlslSource(entry.slot);
    if (!src) return;

    Microsoft::WRL::ComPtr<ID3DBlob> code;
    Microsoft::WRL::ComPtr<ID3DBlob> err;
    const HRESULT cHr = edpe::compileShaderCached(
        src, std::strlen(src), entry.name, nullptr, nullptr,
        entry.entryPoint, entry.targetProfile, edpe::d3dCompileOptFlags(), 0,
        &code, &err);
    if (FAILED(cHr) || !code || !code->GetBufferPointer() || code->GetBufferSize() == 0) {
        s_failed_mask.fetch_or(1u << static_cast<uint32_t>(idx), std::memory_order_relaxed);
        const char* errText = (err && err->GetBufferPointer())
            ? static_cast<const char*>(err->GetBufferPointer()) : "no details";
        wchar_t msg[512];
        swprintf_s(msg, L"EDPE: ShaderOpt compile FAILED [%hs] hash=0x%016llX hr=0x%08X: %.240hs",
            entry.name, static_cast<unsigned long long>(hash), static_cast<unsigned>(cHr), errText);
        EdpeLog(msg);
        return;
    }

    Microsoft::WRL::ComPtr<ID3D11ComputeShader> optCs;
    const HRESULT crHr = rawCreateCs(
        device, code->GetBufferPointer(), code->GetBufferSize(), nullptr, &optCs);
    if (FAILED(crHr) || !optCs) {
        s_failed_mask.fetch_or(1u << static_cast<uint32_t>(idx), std::memory_order_relaxed);
        wchar_t msg[256];
        swprintf_s(msg, L"EDPE: ShaderOpt CreateComputeShader FAILED [%hs] hash=0x%016llX hr=0x%08X",
            entry.name, static_cast<unsigned long long>(hash), static_cast<unsigned>(crHr));
        EdpeLog(msg);
        return;
    }

    optCs->SetPrivateData(kEdpeShaderHashGuid, sizeof(hash), &hash);
    if (FAILED(origCs->SetPrivateDataInterface(kEdpeOptShaderInterfaceGuid, optCs.Get()))) {
        s_failed_mask.fetch_or(1u << static_cast<uint32_t>(idx), std::memory_order_relaxed);
        return;
    }

    s_orig_shader_ptrs[static_cast<size_t>(idx)].store(origCs, std::memory_order_release);
    s_compiled_mask.fetch_or(1u << static_cast<uint32_t>(idx), std::memory_order_relaxed);

    wchar_t msg[256];
    swprintf_s(msg, L"EDPE: ShaderOpt ready [%hs] hash=0x%016llX (%zuB DXBC)",
        entry.name, static_cast<unsigned long long>(hash), code->GetBufferSize());
    EdpeLog(msg);
}

Microsoft::WRL::ComPtr<ID3D11PixelShader> resolvePixelShader(ID3D11PixelShader* origPs) {
    if (!origPs || !isAnyPixelOptEnabled()) return nullptr;
    for (size_t i = 0; i < kSlotCount; ++i) {
        if (kShaderOptEntries[i].stage != ShaderDumpStage::Pixel) continue;
        if (s_orig_shader_ptrs[i].load(std::memory_order_acquire) != origPs) continue;
        if (!isGroupEnabled(kShaderOptEntries[i].group)) return nullptr;

        IUnknown* unk = nullptr;
        UINT sz = sizeof(unk);
        if (SUCCEEDED(origPs->GetPrivateData(kEdpeOptShaderInterfaceGuid, &sz, &unk)) &&
            sz == sizeof(unk) && unk) {
            Microsoft::WRL::ComPtr<IUnknown> unkHolder;
            unkHolder.Attach(unk);
            Microsoft::WRL::ComPtr<ID3D11PixelShader> optPs;
            if (SUCCEEDED(unkHolder.As(&optPs)) && optPs) {
                s_swap_counts[i].fetch_add(1, std::memory_order_relaxed);
                return optPs;
            }
        }
        return nullptr;
    }
    return nullptr;
}

Microsoft::WRL::ComPtr<ID3D11ComputeShader> resolveComputeShader(ID3D11ComputeShader* origCs) {
    if (!origCs || !isAnyComputeOptEnabled()) return nullptr;
    for (size_t i = 0; i < kSlotCount; ++i) {
        if (kShaderOptEntries[i].stage != ShaderDumpStage::Compute) continue;
        if (s_orig_shader_ptrs[i].load(std::memory_order_acquire) != origCs) continue;
        if (!isGroupEnabled(kShaderOptEntries[i].group)) return nullptr;

        IUnknown* unk = nullptr;
        UINT sz = sizeof(unk);
        if (SUCCEEDED(origCs->GetPrivateData(kEdpeOptShaderInterfaceGuid, &sz, &unk)) &&
            sz == sizeof(unk) && unk) {
            Microsoft::WRL::ComPtr<IUnknown> unkHolder;
            unkHolder.Attach(unk);
            Microsoft::WRL::ComPtr<ID3D11ComputeShader> optCs;
            if (SUCCEEDED(unkHolder.As(&optCs)) && optCs) {
                s_swap_counts[i].fetch_add(1, std::memory_order_relaxed);
                return optCs;
            }
        }
        return nullptr;
    }
    return nullptr;
}

#endif // _WIN32

} // namespace edpe::shader_opt
