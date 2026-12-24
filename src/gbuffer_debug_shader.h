#pragma once

namespace edpe {

// HLSL shader for DEV=1 G-Buffer Audit Debug View (Phase 18.1).
// DXBC-verified Cobra 4.5.x layout:
//   t0 (RTV1, R8G8B8A8_UNORM)    = Diffuse Albedo (RGB) + Material Flags (A)
//   t1 (RTV0, R10G10B10A2_UNORM) = Perceptual Roughness (R) + Lambert Azimuthal View-Space Normal (GB)
//   t2 (RTV2, R8G8B8A8_UNORM)    = Specular Reflectance F0 (RGB) + AO/Cavity (A)
//   t3 (DSV #2, R32_FLOAT)       = Reversed-Z Depth
// Modes:
//   1 = G-Buffer Albedo (RTV1 RGB)
//   2 = G-Buffer Normals (RTV0 GB decoded -> 0.5*N + 0.5)
//   3 = G-Buffer Rough/F0/AO (R=RTV0.r roughness, G=max(RTV2.rgb) F0, B=RTV2.a AO)
//   4 = G-Buffer Normal |N| Error (Green if |N| in [0.99, 1.01], Red if out of bounds, Blue on sky)
// Linux/Proton (vkd3d-shader) compliant: no isfinite/isnan/isinf, no [unroll] on SV_GroupIndex, no TGSM.
inline constexpr char kGBufferDebugShader[] = R"(
cbuffer GBufferDebugConstants : register(b0) {
    float4 params;  // x: mode (1..4), y: normalEncoding (0=LambertAzimuthalGb, 1=BiasedRgb, 2=OctahedralRg, 3=StereographicRg), z: roughChannel, w: metalChannel
    float4 params2; // x: aoChannel, y: roughIsPerceptual (0|1), z: hasDepth (0|1), w: reserved
};

Texture2D<float4> gAlbedo   : register(t0); // RTV1 (R8G8B8A8_UNORM)
Texture2D<float4> gNormals  : register(t1); // RTV0 (R10G10B10A2_UNORM: R=Roughness, GB=Lambert Azimuthal Normal)
Texture2D<float4> gMaterial : register(t2); // RTV2 (R8G8B8A8_UNORM: RGB=Specular F0, A=AO)
Texture2D<float>  gDepth    : register(t3); // DSV #2 (R32_FLOAT reversed-Z)

SamplerState pointSampler : register(s0);

struct VSOutput {
    float4 pos : SV_Position;
    float2 uv  : TEXCOORD0;
};

VSOutput vs_main(uint id : SV_VertexID) {
    VSOutput o;
    float2 corner = float2((id << 1) & 2, id & 2);
    o.pos = float4(corner * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
    o.uv = corner;
    return o;
}

float3 decodeNormalRaw(float4 texel, int enc) {
    if (enc == 0) {
        // DXBC-verified Cobra 4.5.x Lambert Azimuthal Equal-Area (Spheremap) transform on RTV0.gb.
        float2 fenc = texel.gb * 4.0 - 2.0;
        float f = dot(fenc, fenc);
        float g = sqrt(max(1.0 - f * 0.25, 0.0));
        return float3(fenc * g, f * 0.5 - 1.0);
    } else if (enc == 1) {
        return texel.rgb * 2.0 - 1.0;
    } else if (enc == 2) {
        float2 e = texel.rg * 2.0 - 1.0;
        float3 n = float3(e.x, e.y, 1.0 - abs(e.x) - abs(e.y));
        if (n.z < 0.0) {
            float sx = (e.x >= 0.0) ? 1.0 : -1.0;
            float sy = (e.y >= 0.0) ? 1.0 : -1.0;
            n.xy = (1.0 - abs(e.yx)) * float2(sx, sy);
        }
        return n;
    } else {
        float2 p = (texel.rg * 2.0 - 1.0) * 1.7777;
        float denom = dot(p, p) + 1.0;
        float invD = 1.0 / max(denom, 1e-5);
        return float3(2.0 * p.x * invD, 2.0 * p.y * invD, (1.0 - dot(p, p)) * invD);
    }
}

float4 ps_main(VSOutput pin) : SV_Target {
    int mode = int(params.x + 0.5);
    int normalEnc = int(params.y + 0.5);
    bool hasDepth = (params2.z > 0.5);

    if (mode == 1) {
        float3 alb = saturate(gAlbedo.SampleLevel(pointSampler, pin.uv, 0).rgb);
        return float4(alb, 1.0);
    }

    if (mode == 2) {
        float4 nTex = gNormals.SampleLevel(pointSampler, pin.uv, 0);
        float3 rawN = decodeNormalRaw(nTex, normalEnc);
        float lenSq = dot(rawN, rawN);
        float3 unitN = (lenSq > 1e-8 && abs(lenSq) <= 3.402823e38) ? (rawN * rsqrt(lenSq)) : float3(0.0, 0.0, 1.0);
        return float4(saturate(unitN * 0.5 + 0.5), 1.0);
    }

    if (mode == 3) {
        float4 nTex = gNormals.SampleLevel(pointSampler, pin.uv, 0);
        float4 mTex = gMaterial.SampleLevel(pointSampler, pin.uv, 0);
        float rough = clamp(saturate(nTex.r), 0.05, 1.0);
        float f0 = saturate(max(mTex.r, max(mTex.g, mTex.b)));
        float ao = saturate(mTex.a);
        return float4(rough, f0, ao, 1.0);
    }

    // Mode 4: Normal length audit |N| in [0.99, 1.01] -> Green, out of range -> Red, Sky -> Dark Blue.
    if (hasDepth) {
        float d = gDepth.SampleLevel(pointSampler, pin.uv, 0);
        if (d <= 1e-6) {
            return float4(0.04, 0.08, 0.22, 1.0);
        }
    }
    float4 nTex = gNormals.SampleLevel(pointSampler, pin.uv, 0);
    float3 rawN = decodeNormalRaw(nTex, normalEnc);
    float lenSq = dot(rawN, rawN);
    float rawLen = (lenSq > 0.0 && abs(lenSq) <= 3.402823e38) ? sqrt(lenSq) : 0.0;
    if (rawLen >= 0.99 && rawLen <= 1.01) {
        return float4(0.10, 0.85, 0.25, 1.0);
    }
    float errMag = saturate(abs(rawLen - 1.0) * 4.0);
    return float4(lerp(0.55, 1.0, errMag), 0.08, 0.08, 1.0);
}
)";

} // namespace edpe
