#pragma once

namespace edpe {

// Pre-Lighting Geometric Specular AA Compute Shader (Phase 18.2b A/B test variant matching commit 87f7a0b).
// Uses sqrt(saturate(rough * rough + kernelVar * (1 - F0))) without the extra square/sqrt, where
// F0 = max(RTV2.rgb) when params.w > 0.5, while keeping the verified Pass 23 + RTV0.r + Lambert Azimuthal
// pipeline intact for isolated comparison.
// DXBC-verified Cobra 4.5.x layout:
//   RTV0 (R10G10B10A2_UNORM) packs perceptual roughness in .r (Cobra GGX uses alpha = r^2, alpha^2 = r^4)
//   and Lambert Azimuthal view-space normals in .gb.
//   RTV2 (R8G8B8A8_UNORM) packs specular reflectance F0 in .rgb and AO/cavity in .a.
// Filters ONLY RTV0.r immediately before Pass 23 deferred lighting (after Pass 09/10/13) while preserving
// RTV0.gba (normals + 2-bit alpha) verbatim.
// Uses symmetric 4-neighbor depth-gated finite differences so right/bottom silhouette edges
// fall back to left/top neighbors without bleeding across depth discontinuities.
// Linux/Proton (vkd3d-shader) compliant: zero isfinite/isnan/isinf (uses abs(x) <= 3.402823e38),
// zero [unroll] on SV_GroupIndex, zero TGSM, single-pass [numthreads(8, 8, 1)].
inline constexpr char kSpecularAaShader[] = R"(
cbuffer SpecularAaConstants : register(b0) {
    uint4 dims;    // x: width, y: height, z: normalEncoding (0=LambertAzimuthalGb, 1..3 fallbacks), w: reserved
    float4 params; // x: varianceScale (sigma^2), y: maxKernelVariance (kappa), z: hasDepth (0|1), w: hasMaterial (0|1)
};

Texture2D<float4> gRtv0In   : register(t0); // RTV0 Pass 10 snapshot (R10G10B10A2_UNORM: R=Roughness, GB=Normal)
Texture2D<float>  gDepth    : register(t1); // Optional current-frame DSV #2 reversed-Z depth
Texture2D<float4> gMaterial : register(t2); // Optional RTV2 Pass 10 snapshot (R8G8B8A8_UNORM: RGB=F0, A=AO)

RWTexture2D<unorm float4> gRtv0Out : register(u0); // Live RTV0 UAV or scratch UAV (R10G10B10A2_UNORM)

float safeSat(float x) {
    return (abs(x) <= 3.402823e38) ? saturate(x) : 0.0;
}

bool isDepthEdgeValid(float dNeighbor, float dCenter) {
    if (!(abs(dNeighbor) <= 3.402823e38) || dNeighbor <= 1e-6) return false;
    float rel = abs(dNeighbor - dCenter) / max(dCenter, 1e-5);
    return rel < 0.05;
}

float3 decodeUnitNormal(float4 texel, uint enc) {
    float3 rawN;
    if (enc == 0u) {
        // DXBC-verified Cobra 4.5.x Lambert Azimuthal Equal-Area transform on RTV0.gb.
        float2 fenc = texel.gb * 4.0 - 2.0;
        float f = dot(fenc, fenc);
        float g = sqrt(max(1.0 - f * 0.25, 0.0));
        rawN = float3(fenc * g, f * 0.5 - 1.0);
    } else if (enc == 1u) {
        rawN = texel.rgb * 2.0 - 1.0;
    } else if (enc == 2u) {
        float2 e = texel.rg * 2.0 - 1.0;
        rawN = float3(e.x, e.y, 1.0 - abs(e.x) - abs(e.y));
        if (rawN.z < 0.0) {
            float sx = (e.x >= 0.0) ? 1.0 : -1.0;
            float sy = (e.y >= 0.0) ? 1.0 : -1.0;
            rawN.xy = (1.0 - abs(e.yx)) * float2(sx, sy);
        }
    } else {
        float2 p = (texel.rg * 2.0 - 1.0) * 1.7777;
        float denom = dot(p, p) + 1.0;
        float invD = 1.0 / max(denom, 1e-5);
        rawN = float3(2.0 * p.x * invD, 2.0 * p.y * invD, (1.0 - dot(p, p)) * invD);
    }
    float lenSq = dot(rawN, rawN);
    if (lenSq > 1e-8 && abs(lenSq) <= 3.402823e38) {
        return rawN * rsqrt(lenSq);
    }
    return float3(0.0, 0.0, 1.0);
}

[numthreads(8, 8, 1)]
void cs_main(uint3 tid : SV_DispatchThreadID) {
    if (tid.x >= dims.x || tid.y >= dims.y) return;

    int2 p = int2(tid.xy);
    int2 maxP = int2(int(dims.x) - 1, int(dims.y) - 1);
    float4 rtv0In = gRtv0In.Load(int3(p, 0));

    float rough = safeSat(rtv0In.r);
    if (rough >= 0.999) {
        gRtv0Out[tid.xy] = rtv0In;
        return;
    }

    bool hasDepth = (params.z > 0.5);
    float depthC = hasDepth ? gDepth.Load(int3(p, 0)) : 1.0;
    if (hasDepth && (!(abs(depthC) <= 3.402823e38) || depthC <= 1e-6)) {
        gRtv0Out[tid.xy] = rtv0In;
        return;
    }

    int2 pR = min(p + int2(1, 0), maxP);
    int2 pL = max(p - int2(1, 0), int2(0, 0));
    int2 pD = min(p + int2(0, 1), maxP);
    int2 pU = max(p - int2(0, 1), int2(0, 0));

    bool okR = (p.x < maxP.x);
    bool okL = (p.x > 0);
    bool okD = (p.y < maxP.y);
    bool okU = (p.y > 0);

    if (hasDepth) {
        if (okR) okR = isDepthEdgeValid(gDepth.Load(int3(pR, 0)), depthC);
        if (okL) okL = isDepthEdgeValid(gDepth.Load(int3(pL, 0)), depthC);
        if (okD) okD = isDepthEdgeValid(gDepth.Load(int3(pD, 0)), depthC);
        if (okU) okU = isDepthEdgeValid(gDepth.Load(int3(pU, 0)), depthC);
    }

    if (!okR && !okL && !okD && !okU) {
        gRtv0Out[tid.xy] = rtv0In;
        return;
    }

    float3 nC = decodeUnitNormal(rtv0In, dims.z);

    float duSq = 0.0;
    if (okR && okL) {
        float3 dR = decodeUnitNormal(gRtv0In.Load(int3(pR, 0)), dims.z) - nC;
        float3 dL = nC - decodeUnitNormal(gRtv0In.Load(int3(pL, 0)), dims.z);
        duSq = 0.5 * (dot(dR, dR) + dot(dL, dL));
    } else if (okR) {
        float3 dR = decodeUnitNormal(gRtv0In.Load(int3(pR, 0)), dims.z) - nC;
        duSq = dot(dR, dR);
    } else if (okL) {
        float3 dL = nC - decodeUnitNormal(gRtv0In.Load(int3(pL, 0)), dims.z);
        duSq = dot(dL, dL);
    }

    float dvSq = 0.0;
    if (okD && okU) {
        float3 dD = decodeUnitNormal(gRtv0In.Load(int3(pD, 0)), dims.z) - nC;
        float3 dU = nC - decodeUnitNormal(gRtv0In.Load(int3(pU, 0)), dims.z);
        dvSq = 0.5 * (dot(dD, dD) + dot(dU, dU));
    } else if (okD) {
        float3 dD = decodeUnitNormal(gRtv0In.Load(int3(pD, 0)), dims.z) - nC;
        dvSq = dot(dD, dD);
    } else if (okU) {
        float3 dU = nC - decodeUnitNormal(gRtv0In.Load(int3(pU, 0)), dims.z);
        dvSq = dot(dU, dU);
    }

    float derivSq = min(duSq + dvSq, 8.0);
    if (!(abs(derivSq) <= 3.402823e38) || derivSq <= 1e-8) {
        gRtv0Out[tid.xy] = rtv0In;
        return;
    }

    float f0Scale = 1.0;
    if (params.w > 0.5) {
        float3 f0Rgb = gMaterial.Load(int3(p, 0)).rgb;
        float f0 = safeSat(max(f0Rgb.r, max(f0Rgb.g, f0Rgb.b)));
        f0Scale = 1.0 - f0;
    }
    float sigma2 = safeSat(params.x);
    float kappa = safeSat(params.y);
    float kernelVar = min(2.0 * sigma2 * derivSq, kappa) * f0Scale;
    float filtered = sqrt(saturate(rough * rough + kernelVar));
    filtered = max(rough, safeSat(filtered));

    // Preserve RTV0.gba (packed Lambert Azimuthal normal + 2-bit alpha) verbatim.
    gRtv0Out[tid.xy] = float4(filtered, rtv0In.g, rtv0In.b, rtv0In.a);
}
)";

} // namespace edpe
