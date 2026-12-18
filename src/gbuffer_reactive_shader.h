#pragma once

namespace edpe {

// Cross-vendor D3D11 Compute Shader for Phase 18.2a: G-Buffer Reactive & Specular Masking.
// Reads verified RTV1 (normals), RTV2 (roughness/metallic), DSV #2 (reversed-Z depth), and optional
// existing OutReactive (preserving HoloMotionMask / emissive flags via max()).
// Linux/Proton (vkd3d-shader) compliant: zero isfinite/isnan/isinf (uses abs(x) <= 3.402823e38),
// zero [unroll] on SV_GroupIndex, zero TGSM, single-pass [numthreads(8, 8, 1)].
inline constexpr char kGBufferReactiveMaskShader[] = R"(
cbuffer GBufferReactiveConstants : register(b0) {
    uint4 dims;      // x: width, y: height, z: normalEncoding (0..2), w: hasExistingReactive (0|1)
    float4 params;   // x: strength, y: maxContribution, z: roughnessThreshold, w: normalGradientThreshold
    uint4 matLayout; // x: roughCh, y: metalCh, z: roughIsPerceptual (0|1), w: hasDepth (0|1)
};

Texture2D<float4> gNormals          : register(t0); // RTV1 (R8G8B8A8_UNORM)
Texture2D<float4> gMaterial         : register(t1); // RTV2 (R8G8B8A8_UNORM)
Texture2D<float>  gDepth            : register(t2); // DSV #2 / OutDepth (R32_FLOAT reversed-Z)
Texture2D<float>  gExistingReactive : register(t3); // Optional MotionPass OutReactive (R8_UNORM)

RWTexture2D<unorm float> gOutReactive : register(u0); // Output R8_UNORM reactive mask

float safeSat(float x) {
    return (abs(x) <= 3.402823e38) ? saturate(x) : 0.0;
}

float pickChannel(float4 v, uint ch) {
    if (ch == 0u) return v.r;
    if (ch == 1u) return v.g;
    if (ch == 2u) return v.b;
    return v.a;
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

[numthreads(8, 8, 1)]
void cs_main(uint3 tid : SV_DispatchThreadID) {
    if (tid.x >= dims.x || tid.y >= dims.y) return;

    int2 p = int2(tid.xy);
    int2 maxP = int2(int(dims.x) - 1, int(dims.y) - 1);

    float baseReactive = (dims.w != 0u) ? safeSat(gExistingReactive.Load(int3(p, 0))) : 0.0;

    float depthC = (matLayout.w != 0u) ? gDepth.Load(int3(p, 0)) : 1.0;
    if (!(abs(depthC) <= 3.402823e38) || depthC <= 1e-6) {
        gOutReactive[tid.xy] = baseReactive;
        return;
    }

    float4 matTex = gMaterial.Load(int3(p, 0));
    float rawRough = safeSat(pickChannel(matTex, matLayout.x));
    float rough = (matLayout.z != 0u) ? rawRough : sqrt(rawRough);
    float metal = safeSat(pickChannel(matTex, matLayout.y));

    float roughThresh = clamp(params.z, 0.05, 0.95);
    float gloss = saturate((roughThresh - rough) / roughThresh);
    if (gloss <= 0.0) {
        gOutReactive[tid.xy] = baseReactive;
        return;
    }

    float3 nC = decodeUnitNormal(gNormals.Load(int3(p, 0)), dims.z);
    int2 pR = min(p + int2(1, 0), maxP);
    int2 pD = min(p + int2(0, 1), maxP);

    float3 nR = decodeUnitNormal(gNormals.Load(int3(pR, 0)), dims.z);
    float3 nD = decodeUnitNormal(gNormals.Load(int3(pD, 0)), dims.z);

    // Depth-discontinuity guard so silhouettes do not bleed normal gradients across depth jumps.
    float wR = 1.0;
    float wD = 1.0;
    if (matLayout.w != 0u) {
        float dR = gDepth.Load(int3(pR, 0));
        float dD = gDepth.Load(int3(pD, 0));
        float relR = abs(dR - depthC) / max(depthC, 1e-5);
        float relD = abs(dD - depthC) / max(depthC, 1e-5);
        wR = (dR > 1e-6 && relR < 0.08) ? 1.0 : 0.0;
        wD = (dD > 1e-6 && relD < 0.08) ? 1.0 : 0.0;
    }

    float gradX = length(nR - nC) * wR;
    float gradY = length(nD - nC) * wD;
    float nGrad = min(gradX + gradY, 4.0);

    float gradThresh = clamp(params.w, 0.01, 1.0);
    float edgeGrad = saturate((nGrad - gradThresh) / max(1.0 - gradThresh, 0.1));

    float specularBase = gloss * metal * 0.35;
    float specularEdge = gloss * edgeGrad * (0.65 + 0.35 * metal);
    float rawSignal = saturate(specularBase + specularEdge);

    float strength = safeSat(params.x);
    float maxContrib = safeSat(params.y);
    float gbufferReactive = min(saturate(rawSignal * strength), maxContrib);

    gOutReactive[tid.xy] = max(baseReactive, gbufferReactive);
}
)";

} // namespace edpe
