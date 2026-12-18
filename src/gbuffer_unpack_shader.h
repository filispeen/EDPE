#pragma once

namespace edpe {

// Cross-vendor D3D11 Compute Shader for Phase 18.3b: G-Buffer Unpack Pass.
// Unpacks DXBC-verified Cobra 4.5.x 4-MRT G-Buffer:
//   t0 (RTV0, R10G10B10A2_UNORM) = Perceptual Roughness (.r) + Lambert Azimuthal View-Space Normal (.gb)
//   t1 (RTV1, R8G8B8A8_UNORM)    = Diffuse Albedo (.rgb) + Flags (.a)
//   t2 (RTV2, R8G8B8A8_UNORM)    = Specular Reflectance F0 (.rgb) + AO (.a)
//   t3 (DSV #2, R32_FLOAT)       = Reversed-Z depth (clear = 0.0 on sky)
// Outputs:
//   u0 (R16G16B16A16_FLOAT)      = xyz: unit normal (world-space if flag bit0 set, else view-space), w: perceptual roughness
//   u1 (R8G8B8A8_UNORM)          = rgb: diffuse albedo, a: 1.0 on geometry / 0.0 on sky
//   u2 (R16G16B16A16_FLOAT)      = r: perceptual roughness, g: linear roughness (r^2), b: metallic proxy, a: AO
//
// Linux/Proton (vkd3d-shader) compliant:
// - Zero isfinite/isnan/isinf (uses abs(x) <= 3.402823e38)
// - Zero [unroll] on SV_GroupIndex, zero TGSM, single-pass [numthreads(8, 8, 1)]
inline constexpr char kGBufferUnpackShader[] = R"(
cbuffer GBufferUnpackConstants : register(b0) {
    uint4  dims;             // x: width, y: height, z: normalEncoding (0=LambertAzimuthalGb), w: flags (bit0=toWorld, bit1=hasAlbedo)
    float4 worldFromViewR0;  // Row 0 of upper-left 3x3 worldFromView basis
    float4 worldFromViewR1;  // Row 1 of upper-left 3x3 worldFromView basis
    float4 worldFromViewR2;  // Row 2 of upper-left 3x3 worldFromView basis
};

Texture2D<float4> gPackedNormals : register(t0); // RTV0 (R10G10B10A2_UNORM)
Texture2D<float4> gAlbedo        : register(t1); // RTV1 (R8G8B8A8_UNORM)
Texture2D<float4> gMaterial      : register(t2); // RTV2 (R8G8B8A8_UNORM)
Texture2D<float>  gDepth         : register(t3); // DSV #2 / OutDepth (R32_FLOAT reversed-Z)

RWTexture2D<float4>       gOutNormalRough : register(u0); // R16G16B16A16_FLOAT
RWTexture2D<unorm float4> gOutAlbedo      : register(u1); // R8G8B8A8_UNORM
RWTexture2D<float4>       gOutMaterial    : register(u2); // R16G16B16A16_FLOAT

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

    int3 coord = int3(int(tid.x), int(tid.y), 0);
    float depth = gDepth.Load(coord);

    // Sky / invalid depth: write neutral safe values with zero NaN/Inf.
    if (!(abs(depth) <= 3.402823e38) || depth <= 1e-6) {
        gOutNormalRough[tid.xy] = float4(0.0, 0.0, 1.0, 1.0);
        gOutAlbedo[tid.xy]      = float4(0.0, 0.0, 0.0, 0.0);
        gOutMaterial[tid.xy]    = float4(1.0, 1.0, 0.0, 1.0);
        return;
    }

    float4 nTex = gPackedNormals.Load(coord);
    float3 n = decodeUnitNormal(nTex, dims.z);

    if ((dims.w & 1u) != 0u) {
        float3 wn = float3(
            dot(worldFromViewR0.xyz, n),
            dot(worldFromViewR1.xyz, n),
            dot(worldFromViewR2.xyz, n)
        );
        float wLenSq = dot(wn, wn);
        if (wLenSq > 1e-8 && abs(wLenSq) <= 3.402823e38) {
            n = wn * rsqrt(wLenSq);
        }
    }

    float rough = clamp(safeSat(nTex.r), 0.05, 1.0);
    float linearRough = saturate(rough * rough);

    float4 matTex = gMaterial.Load(coord);
    float f0 = safeSat(max(matTex.r, max(matTex.g, matTex.b)));
    float metallic = saturate((f0 - 0.04) / 0.96);
    float ao = (abs(matTex.a) <= 3.402823e38) ? saturate(matTex.a) : 1.0;

    float3 alb = float3(0.0, 0.0, 0.0);
    if ((dims.w & 2u) != 0u) {
        float4 albTex = gAlbedo.Load(coord);
        alb = float3(safeSat(albTex.r), safeSat(albTex.g), safeSat(albTex.b));
    }

    gOutNormalRough[tid.xy] = float4(n, rough);
    gOutAlbedo[tid.xy]      = float4(alb, 1.0);
    gOutMaterial[tid.xy]    = float4(rough, linearRough, metallic, ao);
}
)";

} // namespace edpe
