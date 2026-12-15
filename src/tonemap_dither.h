#pragma once

#include <cstdint>

namespace edpe {

// DXGI_FORMAT values for 8-bit UNORM / UNORM_SRGB render targets where smooth
// low-intensity bloom gradients quantize into visible contours without dithering.
inline constexpr uint32_t kDxgiFmtR8G8B8A8Unorm     = 28u;
inline constexpr uint32_t kDxgiFmtR8G8B8A8UnormSrgb = 29u;
inline constexpr uint32_t kDxgiFmtB8G8R8A8Unorm     = 87u;
inline constexpr uint32_t kDxgiFmtB8G8R8A8UnormSrgb = 91u;

constexpr bool isEightBitUnormLdrFormat(uint32_t dxgiFormat) noexcept {
    return dxgiFormat == kDxgiFmtR8G8B8A8Unorm ||
           dxgiFormat == kDxgiFmtR8G8B8A8UnormSrgb ||
           dxgiFormat == kDxgiFmtB8G8R8A8Unorm ||
           dxgiFormat == kDxgiFmtB8G8R8A8UnormSrgb;
}

constexpr bool isSrgbLdrFormat(uint32_t dxgiFormat) noexcept {
    return dxgiFormat == kDxgiFmtR8G8B8A8UnormSrgb ||
           dxgiFormat == kDxgiFmtB8G8R8A8UnormSrgb;
}

struct TonemapDitherCb {
    float    ditherScale = 0.0f;
    uint32_t frameIndex  = 0u;
    uint32_t isSrgbRtv   = 0u;
    float    pad         = 0.0f;
};
static_assert(sizeof(TonemapDitherCb) == 16, "TonemapDitherCb must match 16-byte cbuffer layout");

// Fullscreen pixel shader that resolves a higher-precision (FP16) render target
// into an 8-bit LDR target using temporal Interleaved Gradient Noise (IGN) with
// exact triangular PDF ([-1, +1] LSB) and a pure-black guard so true black stays
// bit-exact zero while dim bloom tails transition smoothly without 8-bit banding.
inline constexpr char kTonemapDitherResolvePsHlsl[] = R"hlsl(
Texture2D<float4> tSrc : register(t0);

cbuffer DitherParams : register(b0) {
    float ditherScale;
    uint  frameIndex;
    uint  isSrgbRtv;
    float pad;
};

float3 linearToSrgb(float3 c) {
    float3 x = saturate(c);
    float3 lo = x * 12.92;
    float3 hi = 1.055 * pow(max(x, 1e-12), 1.0 / 2.4) - 0.055;
    return (x <= 0.0031308) ? lo : hi;
}

float3 srgbToLinear(float3 c) {
    float3 x = saturate(c);
    float3 lo = x / 12.92;
    float3 hi = pow(max((x + 0.055) / 1.055, 0.0), 2.4);
    return (x <= 0.04045) ? lo : hi;
}

float ignTpdf(float2 pos, uint frameIdx) {
    float2 p = pos + 5.588238 * float(frameIdx & 63u);
    float u = frac(52.9829189 * frac(dot(p, float2(0.06711056, 0.00583715))));
    return (u < 0.5)
        ? (sqrt(max(2.0 * u, 0.0)) - 1.0)
        : (1.0 - sqrt(max(2.0 * (1.0 - u), 0.0)));
}

float4 ps_main(float4 pos : SV_Position) : SV_Target {
    float4 raw = tSrc.Load(int3(int2(pos.xy), 0));
    if (ditherScale <= 0.0) {
        return raw;
    }
    float tpdf = ignTpdf(pos.xy, frameIndex);
    if (isSrgbRtv != 0u) {
        float3 encoded = linearToSrgb(raw.rgb);
        float3 mask = step(1e-6, encoded);
        encoded = saturate(encoded + tpdf * ditherScale * mask);
        return float4(srgbToLinear(encoded), raw.a);
    }
    float3 encoded = saturate(raw.rgb);
    float3 mask = step(1e-6, encoded);
    return float4(saturate(encoded + tpdf * ditherScale * mask), raw.a);
}
)hlsl";

} // namespace edpe
