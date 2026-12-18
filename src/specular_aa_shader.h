#pragma once

namespace edpe {

// Pre-Lighting Geometric Specular AA Compute Shader (Phase 18.2b, Tokuyoshi & Kaplanyan 2019/2021).
// Filters only the roughness channel of RTV2 between Pass 10 exit and Pass 23 deferred lighting
// while preserving all other channels of RTV2 verbatim.
// Linux/Proton (vkd3d-shader) compliant: zero isfinite/isnan/isinf (uses abs(x) <= 3.402823e38),
// zero [unroll] on SV_GroupIndex, zero TGSM, single-pass [numthreads(8, 8, 1)].
inline constexpr char kSpecularAaShader[] = R"(
cbuffer SpecularAaConstants : register(b0) {
    uint4 dims;    // x: width, y: height, z: normalEncoding (0..2), w: roughChannel (0..3)
    float4 params; // x: varianceScale (sigma^2), y: maxKernelVariance (kappa), z: hasDepth (0|1), w: reserved
};

Texture2D<float4> gNormals    : register(t0); // RTV1 Pass 10 snapshot
Texture2D<float4> gMaterialIn : register(t1); // RTV2 Pass 10 snapshot
Texture2D<float>  gDepth      : register(t2); // Optional DSV #2 reversed-Z depth

RWTexture2D<unorm float4> gMaterialOut : register(u0); // Filtered RTV2 scratch UAV

float safeSat(float x) {
    return (abs(x) <= 3.402823e38) ? saturate(x) : 0.0;
}

float3 decodeUnitNormal(float4 texel, uint enc) {
    float3 rawN;
    if (enc == 0u) {
        rawN = texel.rgb * 2.0 - 1.0;
    } else if (enc == 1u) {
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

float pickChannel(float4 v, uint ch) {
    if (ch == 0u) return v.r;
    if (ch == 1u) return v.g;
    if (ch == 2u) return v.b;
    return v.a;
}

float4 replaceChannel(float4 v, uint ch, float val) {
    if (ch == 0u) return float4(val, v.g, v.b, v.a);
    if (ch == 1u) return float4(v.r, val, v.b, v.a);
    if (ch == 2u) return float4(v.r, v.g, val, v.a);
    return float4(v.r, v.g, v.b, val);
}

[numthreads(8, 8, 1)]
void cs_main(uint3 tid : SV_DispatchThreadID) {
    if (tid.x >= dims.x || tid.y >= dims.y) return;

    int2 p = int2(tid.xy);
    int2 maxP = int2(int(dims.x) - 1, int(dims.y) - 1);
    float4 matIn = gMaterialIn.Load(int3(p, 0));

    bool hasDepth = (params.z > 0.5);
    float depthC = hasDepth ? gDepth.Load(int3(p, 0)) : 1.0;
    if (hasDepth && (!(abs(depthC) <= 3.402823e38) || depthC <= 1e-6)) {
        gMaterialOut[tid.xy] = matIn;
        return;
    }

    float3 nC = decodeUnitNormal(gNormals.Load(int3(p, 0)), dims.z);
    int2 pR = min(p + int2(1, 0), maxP);
    int2 pD = min(p + int2(0, 1), maxP);
    float3 nR = decodeUnitNormal(gNormals.Load(int3(pR, 0)), dims.z);
    float3 nD = decodeUnitNormal(gNormals.Load(int3(pD, 0)), dims.z);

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

    float rough = safeSat(pickChannel(matIn, dims.w));
    float sigma2 = safeSat(params.x);
    float kappa = safeSat(params.y);
    float kernelVar = min(2.0 * sigma2 * derivSq, kappa);
    float filtered = sqrt(saturate(rough * rough + kernelVar));
    filtered = max(rough, safeSat(filtered));

    gMaterialOut[tid.xy] = replaceChannel(matIn, dims.w, filtered);
}
)";

} // namespace edpe
