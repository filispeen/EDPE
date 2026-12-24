#pragma once

namespace edpe {

// Pre-Lighting Geometric Specular AA Compute Shader (Phase 18.2b, Tokuyoshi & Kaplanyan 2019/2021).
// DXBC-verified Cobra 4.5.x layout:
//   RTV0 (R10G10B10A2_UNORM) packs perceptual roughness in .r (alpha = r^2, alpha^2 = r^4)
//   and Lambert Azimuthal view-space normals in .gb.
// Filters ONLY RTV0.r between Pass 10 exit and Pass 23 deferred lighting while preserving
// RTV0.gba (normals + 2-bit alpha) verbatim.
// Linux/Proton (vkd3d-shader) compliant: zero isfinite/isnan/isinf (uses abs(x) <= 3.402823e38),
// zero [unroll] on SV_GroupIndex, zero TGSM, single-pass [numthreads(8, 8, 1)].
inline constexpr char kSpecularAaShader[] = R"(
cbuffer SpecularAaConstants : register(b0) {
    uint4 dims;    // x: width, y: height, z: normalEncoding (0=LambertAzimuthalGb, 1..3 fallbacks), w: reserved
    float4 params; // x: varianceScale (sigma^2), y: maxKernelVariance (kappa), z: hasDepth (0|1), w: reserved
};

Texture2D<float4> gRtv0In : register(t0); // RTV0 Pass 10 snapshot (R10G10B10A2_UNORM: R=Roughness, GB=Normal)
Texture2D<float>  gDepth  : register(t1); // Optional DSV #2 reversed-Z depth

RWTexture2D<unorm float4> gRtv0Out : register(u0); // Filtered RTV0 scratch UAV (R10G10B10A2_UNORM)

float safeSat(float x) {
    return (abs(x) <= 3.402823e38) ? saturate(x) : 0.0;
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

    bool hasDepth = (params.z > 0.5);
    float depthC = hasDepth ? gDepth.Load(int3(p, 0)) : 1.0;
    if (hasDepth && (!(abs(depthC) <= 3.402823e38) || depthC <= 1e-6)) {
        gRtv0Out[tid.xy] = rtv0In;
        return;
    }

    float3 nC = decodeUnitNormal(rtv0In, dims.z);
    int2 pR = min(p + int2(1, 0), maxP);
    int2 pD = min(p + int2(0, 1), maxP);
    float3 nR = decodeUnitNormal(gRtv0In.Load(int3(pR, 0)), dims.z);
    float3 nD = decodeUnitNormal(gRtv0In.Load(int3(pD, 0)), dims.z);

    float wR = 1.0;
    float wD = 1.0;
    if (hasDepth) {
        float dR = gDepth.Load(int3(pR, 0));
        float dD = gDepth.Load(int3(pD, 0));
        float relR = abs(dR - depthC) / max(depthC, 1e-5);
        float relD = abs(dD - depthC) / max(depthC, 1e-5);
        wR = (dR > 1e-6 && relR < 0.05) ? 1.0 : 0.0;
        wD = (dD > 1e-6 && relD < 0.05) ? 1.0 : 0.0;
    }

    float3 du = (nR - nC) * wR;
    float3 dv = (nD - nC) * wD;
    float derivSq = min(dot(du, du) + dot(dv, dv), 8.0);

    float rough = safeSat(rtv0In.r);
    float sigma2 = safeSat(params.x);
    float kappa = safeSat(params.y);
    float kernelVar = min(2.0 * sigma2 * derivSq, kappa);
    float alpha = rough * rough;
    float alpha2 = alpha * alpha;
    float filtered = sqrt(sqrt(saturate(alpha2 + kernelVar)));
    filtered = max(rough, safeSat(filtered));

    // Preserve RTV0.gba (packed Lambert Azimuthal normal + 2-bit alpha) verbatim.
    gRtv0Out[tid.xy] = float4(filtered, rtv0In.g, rtv0In.b, rtv0In.a);
}
)";

} // namespace edpe
