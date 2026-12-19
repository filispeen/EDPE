#include "shader_opt.h"

#include <atomic>
#include <cstring>

#ifdef _WIN32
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
// 1. DefLight_PS_1A53D2791C12CE92 — Shadowed Spotlight (Dual Static+Dynamic EVSM)
//    Zero-visual-loss optimization: early discard when (flags & 32) == 0 and
//    dot(N, L) <= 0.0, skipping t4 load, 7x ByteAddressBuffer loads, 2-4x Gather4
//    EVSM evaluations, and full GGX BRDF for back-facing pixels whose output is 0.
// -----------------------------------------------------------------------------
const char kShadowedSpotPsHlsl[] = R"HLSL(
cbuffer CB2 : register(b2) {
    float4 cb2[49];
};

SamplerState s0 : register(s0);
ByteAddressBuffer t0 : register(t0);
Texture2D<float4> t1 : register(t1);
Texture2D<float4> t2 : register(t2);
Texture2D<float4> t3 : register(t3);
Texture2D<float4> t4 : register(t4);
Texture2D<float4> t5 : register(t5);

struct PsIn {
    nointerpolation uint4 tc1 : TEXCOORD1;
    nointerpolation uint4 tc2 : TEXCOORD2;
    nointerpolation uint4 tc3 : TEXCOORD3;
    nointerpolation uint2 tc4 : TEXCOORD4;
    nointerpolation uint3 tc5 : TEXCOORD5;
    float3 tc6                : TEXCOORD6;
    float4 pos                : SV_POSITION;
};

struct PsOut {
    float3 color : SV_TARGET0;
    float luma   : SV_TARGET1;
};

float evalEvsmShadow(float2 projXy, float2 atlasScale, float2 atlasOffset,
                     float2 atlasSize, float expZ, float minVar, float lbrScale) {
    float2 uv = projXy * atlasScale + atlasOffset;
    float2 texel = uv * atlasSize - 0.5f;
    float2 base = floor(texel);
    float2 fracUv = texel - base;
    float2 gatherUv = (base + 1.0f) / atlasSize;

    float4 gR = t5.GatherRed(s0, gatherUv);
    float4 gG = t5.GatherGreen(s0, gatherUv);
    float2 top = lerp(float2(gR.w, gG.w), float2(gR.z, gG.z), fracUv.x);
    float2 bot = lerp(float2(gR.x, gG.x), float2(gR.y, gG.y), fracUv.x);
    float2 m = exp2(lerp(top, bot, fracUv.y) * 1.442695f);

    float variance = max(minVar, m.y - m.x * m.x);
    float d = expZ - m.x;
    float pMax = variance / (variance + d * d);
    float t = saturate((pMax - 1.0f) * lbrScale);
    float s = min(t * t * (3.0f - 2.0f * t), 1.0f);
    return (m.x >= expZ) ? 1.0f : (1.0f - s);
}

PsOut main(PsIn input) {
    int3 px = int3(uint2(input.pos.xy), 0);
    float depth = t1.Load(px).x;
    float3 ray = input.tc6 / input.tc6.z;
    float3 viewPos = ray * depth;

    float3 lightPos = asfloat(input.tc5.xyz);
    float3 toLight = lightPos - viewPos;
    float distSq = dot(toLight, toLight);

    float invRangeSq = asfloat(input.tc2.w);
    if (1.0f - distSq * invRangeSq < 0.0f) discard;

    float minDistSq = asfloat(input.tc3.x);
    if (distSq - minDistSq < 0.0f) discard;

    float invDist = rsqrt(distSq);
    float3 L = toLight * invDist;

    float3 spotDir = asfloat(input.tc2.xyz);
    float cosOuter = asfloat(input.tc4.x);
    if (-(dot(spotDir, L) + cosOuter) < 0.0f) discard;

    float4 gAlbedo = t3.Load(px);
    uint flags = (uint)(gAlbedo.w * 255.0f + 0.5f);

    float3 gNormRough = t2.Load(px).xyz;
    float2 enc = gNormRough.yz * 4.0f - 2.0f;
    float encLenSq = dot(enc, enc);
    float g = sqrt(max(1.0f - encLenSq * 0.25f, 0.0f));
    float3 N = normalize(float3(enc * g, encLenSq * 0.5f - 1.0f));

    // Zero-visual-loss back-face cull: when not two-sided (bit 5 == 0) and
    // dot(N, L) <= 0, both diffuse and specular are multiplied by NdotL == 0.
    float NdotLRaw = dot(N, L);
    if ((flags & 32u) == 0u && NdotLRaw <= 0.0f) discard;

    float4 gSpec = t4.Load(px);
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

    uint baseOff = input.tc1.w * 112u;
    uint4 raw0 = t0.Load4(baseOff);
    float2 dynScale = float2(f16tof32(raw0.x & 0xFFFFu), f16tof32(raw0.x >> 16));
    float2 dynOffset = float2(f16tof32(raw0.y & 0xFFFFu), f16tof32(raw0.y >> 16));

    float4 m0 = asfloat(t0.Load4(baseOff + 16u));
    float4 m1 = asfloat(t0.Load4(baseOff + 32u));
    float4 m2 = asfloat(t0.Load4(baseOff + 48u));
    float4 m3 = asfloat(t0.Load4(baseOff + 64u));
    float4 zParams = asfloat(t0.Load4(baseOff + 80u));
    uint2 rawTail = t0.Load2(baseOff + 96u);
    float dynBlend = f16tof32(rawTail.x & 0xFFFFu);

    float4 viewPos4 = float4(viewPos, 1.0f);
    float3 proj = float3(dot(m0, viewPos4), dot(m1, viewPos4), dot(m2, viewPos4)) / dot(m3, viewPos4);

    uint cb47z = asuint(cb2[47].z);
    float biasBase = f16tof32(cb47z & 0xFFFFu);
    float biasScale = f16tof32(cb47z >> 16);
    float coneTerm = cosOuter * 0.5f + 0.5f;
    float NdotLSat = saturate(NdotLRaw);
    float bias = (coneTerm * coneTerm) * biasScale + biasBase + NdotLSat * 0.35f;
    float lbr = saturate(NdotLSat * 0.25f + cb2[47].w);
    float lbrScale = 1.0f / (lbr - 1.0f);

    float zLin = saturate((zParams.x * rcp(max(zParams.y + proj.z, 0.0f)) - zParams.w) / zParams.z);
    float expZ = exp2(zLin * cb2[48].x * 1.442695f);
    float minVarTerm = expZ * (bias * cb2[48].x) * 0.01f;
    float minVar = minVarTerm * minVarTerm;
    float2 atlasSize = float2(asuint(cb2[47].xy));

    float shadow;
    if (rawTail.y != 0u) {
        float2 statScale = float2(f16tof32(raw0.z & 0xFFFFu), f16tof32(raw0.z >> 16));
        float2 statOffset = float2(f16tof32(raw0.w & 0xFFFFu), f16tof32(raw0.w >> 16));
        float statFloor = f16tof32(rawTail.x >> 16);

        float sStat = evalEvsmShadow(proj.xy, statScale, statOffset, atlasSize, expZ, minVar, lbrScale);
        float sDyn = evalEvsmShadow(proj.xy, dynScale, dynOffset, atlasSize, expZ, minVar, lbrScale);
        float sStatLifted = statFloor * (1.0f - sStat) + sStat;
        shadow = dynBlend * (sStatLifted - sDyn) + sDyn;
    } else {
        float sDyn = evalEvsmShadow(proj.xy, dynScale, dynOffset, atlasSize, expZ, minVar, lbrScale);
        shadow = saturate(dynBlend + sDyn);
    }

    if (shadow <= 0.000001f) discard;

    float rough = clamp(gNormRough.x, 0.05f, 1.0f);
    float3 V = normalize(viewPos);
    if ((flags & 32u) != 0u && NdotLRaw < 0.0f) {
        N = -N;
    }

    float specScale = aoFactor.y * asfloat(input.tc3.w);
    float3 H = normalize(L - V);
    float NdotL = saturate(dot(N, L));
    float NdotV = saturate(dot(N, -V));
    float NdotH = saturate(dot(N, H));

    float diffFactor = NdotL * 0.318310f;
    float3 diffuse = gAlbedo.xyz * diffFactor;

    float a = rough * rough;
    float a2 = a * a;
    float denom = min((NdotH * a2 - NdotH) * NdotH + 1.000001f, 1.0f);
    float D = a2 / (denom * denom * 3.141592f);

    float LdotH = 1.0f - abs(dot(L, H));
    float LdotH2 = LdotH * LdotH;
    float Fterm = LdotH2 * LdotH2 * LdotH;
    float3 F = F0 + (1.0f - F0) * Fterm;

    float k = 2.0f - a;
    float vis = 1.0f / ((NdotV * k + a) * (NdotL * k + a));
    float3 spec = F * (vis * D * NdotL);

    float attenDist = max(distSq, asfloat(input.tc3.y));
    float rangeRatio = attenDist * invRangeSq;
    float window = max(1.0f - rangeRatio * rangeRatio, 0.0f);
    float atten = (window * window) / attenDist;

    float cosInner = asfloat(input.tc4.y);
    float spotExp = asfloat(input.tc3.z);
    float coneT = saturate((dot(spotDir, -L) - cosOuter) / (cosInner - cosOuter));
    float coneAtten = (coneT > 0.0f) ? pow(coneT, spotExp) : 0.0f;
    atten = max(atten * coneAtten, 0.0f);

    float3 lightColor = asfloat(input.tc1.xyz);
    float3 totalLight = (diffuse * (atten * aoFactor.x) + spec * (atten * specScale)) * lightColor * shadow;
    float3 diffLight = (atten * diffFactor) * lightColor * shadow;

    PsOut o;
    o.color = totalLight * cb2[0].x;
    o.luma = dot(diffLight, float3(0.308600f, 0.609400f, 0.082000f)) * cb2[0].x;
    return o;
}
)HLSL";

// -----------------------------------------------------------------------------
// 2. DefLight_PS_D3891373E13BAD40 — Shadowed Rectangular Area Light (Dual EVSM)
//    Zero-visual-loss optimization: exact tangent-plane horizon cull testing
//    dot(N, center - P) + |dot(N, right)| * halfW + |dot(N, up)| * halfH <= 0
//    when (flags & 32) == 0, skipping t4, 7x ld_raw, 2-4x Gather4 EVSM, and GGX.
// -----------------------------------------------------------------------------
const char kShadowedRectPsHlsl[] = R"HLSL(
cbuffer CB2 : register(b2) {
    float4 cb2[49];
};

SamplerState s0 : register(s0);
ByteAddressBuffer t0 : register(t0);
Texture2D<float4> t1 : register(t1);
Texture2D<float4> t2 : register(t2);
Texture2D<float4> t3 : register(t3);
Texture2D<float4> t4 : register(t4);
Texture2D<float4> t5 : register(t5);

struct PsIn {
    nointerpolation uint4 tc1 : TEXCOORD1;
    nointerpolation uint2 tc3 : TEXCOORD3;
    float3 tc4                : TEXCOORD4;
    nointerpolation uint4 tc5 : TEXCOORD5;
    nointerpolation uint3 tc6 : TEXCOORD6;
    nointerpolation uint3 tc7 : TEXCOORD7;
    nointerpolation uint3 tc8 : TEXCOORD8;
    float4 pos                : SV_POSITION;
};

struct PsOut {
    float3 color : SV_TARGET0;
    float luma   : SV_TARGET1;
};

float evalEvsmShadow(float2 projXy, float2 atlasScale, float2 atlasOffset,
                     float2 atlasSize, float expZ, float minVar, float lbrScale) {
    float2 uv = projXy * atlasScale + atlasOffset;
    float2 texel = uv * atlasSize - 0.5f;
    float2 base = floor(texel);
    float2 fracUv = texel - base;
    float2 gatherUv = (base + 1.0f) / atlasSize;

    float4 gR = t5.GatherRed(s0, gatherUv);
    float4 gG = t5.GatherGreen(s0, gatherUv);
    float2 top = lerp(float2(gR.w, gG.w), float2(gR.z, gG.z), fracUv.x);
    float2 bot = lerp(float2(gR.x, gG.x), float2(gR.y, gG.y), fracUv.x);
    float2 m = exp2(lerp(top, bot, fracUv.y) * 1.442695f);

    float variance = max(minVar, m.y - m.x * m.x);
    float d = expZ - m.x;
    float pMax = variance / (variance + d * d);
    float t = saturate((pMax - 1.0f) * lbrScale);
    float s = min(t * t * (3.0f - 2.0f * t), 1.0f);
    return (m.x >= expZ) ? 1.0f : (1.0f - s);
}

PsOut main(PsIn input) {
    int3 px = int3(uint2(input.pos.xy), 0);
    float depth = t1.Load(px).x;
    float3 ray = input.tc4 / input.tc4.z;
    float3 viewPos = ray * depth;

    float3 lightCenter = asfloat(input.tc1.xyz);
    float invRangeSq = asfloat(input.tc1.w);
    float3 toCenter = lightCenter - viewPos;
    float distSq = dot(toCenter, toCenter);
    if (1.0f - distSq * invRangeSq < 0.0f) discard;

    float3 planeNormal = asfloat(input.tc7.xyz);
    float planeDist = dot(toCenter, planeNormal);
    if (-planeDist < 0.0f) discard;

    float3 Lcenter = toCenter * rsqrt(distSq);

    float4 gAlbedo = t3.Load(px);
    uint flags = (uint)(gAlbedo.w * 255.0f + 0.5f);

    float3 gNormRough = t2.Load(px).xyz;
    float2 enc = gNormRough.yz * 4.0f - 2.0f;
    float encLenSq = dot(enc, enc);
    float g = sqrt(max(1.0f - encLenSq * 0.25f, 0.0f));
    float3 N = normalize(float3(enc * g, encLenSq * 0.5f - 1.0f));

    // Zero-visual-loss exact horizon cull: if every corner of the rectangular
    // area light lies behind the surface tangent plane, output is identically 0.
    float2 halfSize = float2(f16tof32(input.tc5.w & 0xFFFFu), f16tof32(input.tc5.w >> 16));
    float3 rectRight = asfloat(input.tc5.xyz);
    float3 rectUp = asfloat(input.tc6.xyz);
    if ((flags & 32u) == 0u) {
        float maxExtent = abs(dot(N, rectRight)) * halfSize.x + abs(dot(N, rectUp)) * halfSize.y;
        if (dot(N, toCenter) + maxExtent <= 0.0f) discard;
    }

    float4 gSpec = t4.Load(px);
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

    uint baseOff = input.tc3.y * 112u;
    uint4 raw0 = t0.Load4(baseOff);
    float2 dynScale = float2(f16tof32(raw0.x & 0xFFFFu), f16tof32(raw0.x >> 16));
    float2 dynOffset = float2(f16tof32(raw0.y & 0xFFFFu), f16tof32(raw0.y >> 16));

    float4 m0 = asfloat(t0.Load4(baseOff + 16u));
    float4 m1 = asfloat(t0.Load4(baseOff + 32u));
    float4 m2 = asfloat(t0.Load4(baseOff + 48u));
    float4 m3 = asfloat(t0.Load4(baseOff + 64u));
    float4 zParams = asfloat(t0.Load4(baseOff + 80u));
    uint2 rawTail = t0.Load2(baseOff + 96u);
    float dynBlend = f16tof32(rawTail.x & 0xFFFFu);

    float4 viewPos4 = float4(viewPos, 1.0f);
    float3 proj = float3(dot(m0, viewPos4), dot(m1, viewPos4), dot(m2, viewPos4)) / dot(m3, viewPos4);

    uint cb47z = asuint(cb2[47].z);
    float biasBase = f16tof32(cb47z & 0xFFFFu);
    float biasScale = f16tof32(cb47z >> 16);
    float NdotLSat = saturate(dot(N, Lcenter));
    float bias = 0.25f * biasScale + biasBase + NdotLSat * 0.35f;
    float lbr = saturate(NdotLSat * 0.25f + cb2[47].w);
    float lbrScale = 1.0f / (lbr - 1.0f);

    float zLin = saturate((zParams.x * rcp(max(zParams.y + proj.z, 0.0f)) - zParams.w) / zParams.z);
    float expZ = exp2(zLin * cb2[48].x * 1.442695f);
    float minVarTerm = expZ * (bias * cb2[48].x) * 0.01f;
    float minVar = minVarTerm * minVarTerm;
    float2 atlasSize = float2(asuint(cb2[47].xy));

    float shadow;
    if (rawTail.y != 0u) {
        float2 statScale = float2(f16tof32(raw0.z & 0xFFFFu), f16tof32(raw0.z >> 16));
        float2 statOffset = float2(f16tof32(raw0.w & 0xFFFFu), f16tof32(raw0.w >> 16));
        float statFloor = f16tof32(rawTail.x >> 16);

        float sStat = evalEvsmShadow(proj.xy, statScale, statOffset, atlasSize, expZ, minVar, lbrScale);
        float sDyn = evalEvsmShadow(proj.xy, dynScale, dynOffset, atlasSize, expZ, minVar, lbrScale);
        float sStatLifted = statFloor * (1.0f - sStat) + sStat;
        shadow = dynBlend * (sStatLifted - sDyn) + sDyn;
    } else {
        float sDyn = evalEvsmShadow(proj.xy, dynScale, dynOffset, atlasSize, expZ, minVar, lbrScale);
        shadow = saturate(dynBlend + sDyn);
    }

    if (shadow <= 0.000001f) discard;

    float specScaleBase = f16tof32(input.tc3.x & 0xFFFFu);
    float areaRadius = f16tof32(input.tc3.x >> 16);
    float rough = clamp(gNormRough.x, 0.05f, 1.0f);

    float3 V = normalize(viewPos);
    float3 R = V - 2.0f * dot(V, N) * N;
    if ((flags & 32u) != 0u && dot(Lcenter, N) < 0.0f) {
        N = -N;
    }

    float specScale = specScaleBase * aoFactor.y;

    float rangeFadeT = saturate((distSq * invRangeSq - 0.683772f) * 3.162279f);
    float rangeFade = 1.0f - rangeFadeT * rangeFadeT * (3.0f - 2.0f * rangeFadeT);
    float planeFadeT = saturate((dot(-Lcenter, planeNormal) - 0.173649f) * 11.741117f);
    float planeFade = planeFadeT * planeFadeT * (3.0f - 2.0f * planeFadeT);
    float windowFade = rangeFade * planeFade;

    float NdotL = saturate(dot(N, Lcenter)) * 0.318310f;
    float3 diffuse = gAlbedo.xyz * NdotL;

    float3 inPlane = toCenter - planeDist * planeNormal;
    float d2 = max(dot(inPlane, inPlane) - halfSize.x * halfSize.y, 0.0f) + planeDist * planeDist;
    float invD2 = rcp(max(d2, 0.000100f));
    float diffAtten = invD2 * aoFactor.x * windowFade;
    float lumaAtten = invD2 * windowFade * NdotL;

    float tRay = planeDist / dot(planeNormal, R);
    float tSign = (tRay > 0.0f ? 1.0f : 0.0f) - (tRay < 0.0f ? 1.0f : 0.0f);
    bool finiteT = ((asuint(tRay) & 0x7F800000u) != 0x7F800000u);
    float3 hitPt = finiteT ? (viewPos + tRay * R) : lightCenter;
    float3 hitRel = hitPt - lightCenter;
    float2 projRect = float2(dot(rectRight, hitRel), dot(rectUp, hitRel));
    float2 clampedRect = clamp(projRect, -halfSize, halfSize) * tSign;
    float3 repPt = lightCenter + rectRight * clampedRect.x + rectUp * clampedRect.y;

    float frontMask = (planeDist <= 0.0f) ? 1.0f : 0.0f;
    float3 toRep = repPt - viewPos;
    float repDist = max(length(toRep), 0.0f);
    float3 Lspec = toRep / repDist;

    float a = rough * rough;
    float a2 = a * a;
    float aPrime = saturate(a + (areaRadius * 1.128379f) / (2.0f * repDist));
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

    float3 relCenter = viewPos - lightCenter;
    float2 cProj = clamp(float2(dot(rectRight, relCenter), dot(rectUp, relCenter)), -halfSize, halfSize);
    float3 closestPt = lightCenter + rectRight * cProj.x + rectUp * cProj.y;
    float3 toClosest = closestPt - viewPos;
    float cDistSq = max(dot(toClosest, toClosest), 0.010000f);
    float cRatio = cDistSq * invRangeSq;
    float cWin = max(1.0f - cRatio * cRatio, 0.0f);
    float specAtten = ((cWin * cWin) / cDistSq) * specScale * windowFade * frontMask;

    float3 lightColor = asfloat(input.tc8.xyz);
    float3 totalLight = (diffuse * diffAtten + spec * specAtten) * lightColor * shadow;
    float3 diffLight = lumaAtten * lightColor * shadow;

    PsOut o;
    o.color = totalLight * cb2[0].x;
    o.luma = dot(diffLight, float3(0.308600f, 0.609400f, 0.082000f)) * cb2[0].x;
    return o;
}
)HLSL";

// -----------------------------------------------------------------------------
// 3. DefLight_PS_2DB678B6B558B604 — Unshadowed Tube / Capsule Area Light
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
// 4. DefLight_PS_A06033D8A3015744 — Full-Res Volumetric Spotlights (Cone Fog)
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
// 5. SSAO_CS_9347F8FC2DCE0248 — Deinterleaved SSAO (16 slices, 16x16x1)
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

} // namespace

const char* getShaderOptHlslSource(ShaderOptSlot slot) noexcept {
    switch (slot) {
        case ShaderOptSlot::ShadowedSpotPs:      return kShadowedSpotPsHlsl;
        case ShaderOptSlot::ShadowedRectPs:      return kShadowedRectPsHlsl;
        case ShaderOptSlot::TubeLightPs:         return kTubeLightPsHlsl;
        case ShaderOptSlot::VolumetricSpotPs:    return kVolumetricSpotPsHlsl;
        case ShaderOptSlot::DeinterleavedSsaoCs: return kFastSsaoCsHlsl;
        default:                                 return nullptr;
    }
}

void setEnabled(bool deferredLightCulling, bool fastVolumetricSpots, bool fastSsao) noexcept {
    s_deferred_light_culling.store(deferredLightCulling, std::memory_order_relaxed);
    s_fast_volumetric_spots.store(fastVolumetricSpots, std::memory_order_relaxed);
    s_fast_ssao.store(fastSsao, std::memory_order_relaxed);
}

bool isGroupEnabled(ShaderOptGroup group) noexcept {
    switch (group) {
        case ShaderOptGroup::DeferredLightCulling:
            return s_deferred_light_culling.load(std::memory_order_relaxed);
        case ShaderOptGroup::FastVolumetricSpots:
            return s_fast_volumetric_spots.load(std::memory_order_relaxed);
        case ShaderOptGroup::FastSsao:
            return s_fast_ssao.load(std::memory_order_relaxed);
    }
    return false;
}

bool isAnyPixelOptEnabled() noexcept {
    return s_deferred_light_culling.load(std::memory_order_relaxed) ||
           s_fast_volumetric_spots.load(std::memory_order_relaxed);
}

bool isAnyComputeOptEnabled() noexcept {
    return s_fast_ssao.load(std::memory_order_relaxed);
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
        entry.entryPoint, entry.targetProfile, D3DCOMPILE_OPTIMIZATION_LEVEL3, 0,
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
        entry.entryPoint, entry.targetProfile, D3DCOMPILE_OPTIMIZATION_LEVEL3, 0,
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
