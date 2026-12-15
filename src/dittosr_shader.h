#pragma once
// Embedded HLSL SM 5.0 compute shaders for DittoSR 0.7.0 (native D3D11 backend).
// Upstream source: https://github.com/Vancete/DittoSR (MIT License; docs/third-party/DITTOSR-LICENSE.txt).
// Convert/upscale passes derive from Qualcomm Snapdragon GSR 2 (BSD 3-Clause; docs/third-party/SNAPDRAGON-GSR-LICENSE.txt).

namespace edpe {

inline constexpr char kDittoSrCommonHlsl[] =
R"DITTO_HLSL(// DittoSR (D3D12 and Vulkan) - shared constants and the HDR encoding.
// Every pass reads the same root constants (dittosr.cpp DittoConstants, same order).

cbuffer C : register(b0) {
    float2 rs;            // render size
    float2 os;            // output size
    float2 rsRcp;
    float2 osRcp;
    float2 jit;           // FSR's jitterOffset, render pixels (the sample at p + 0.5 stands for p + 0.5 - jit)
    float ratio;          // output / render width
    float width;          // the narrow Gaussian's width (1.4)
    float alphaRest;      // a stable pixel's share of each new frame at rest (0.1)
    float conf;           // the confidence the narrow estimate is taken alone from (0.3)
    float reset;          // 1: this frame alone
    float gammaRest;      // the history clip width at rest (3)
    float react;          // the reaction to changes (1)
    float reactiveScale;  // the game's reactive mask: how far it raises the new frame's share (1)
    float stabStep;       // the stability level's step up each frame a sample lands near the pixel (0.34)
    float depthInverted;  // 1: depth 1 = near (reversed-Z)
    float2 mvScale;       // FSR motion vector -> this frame's uv - the previous one's (sign and size folded in)
    float2 mvSize;        // the motion vectors' resolution (render, or output with display-resolution vectors)
    float2 jitCancel;     // removed from the motion (uv) when the vectors carry the jitter
    float preExposure;
    float hdr;            // 1: linear HDR colour (Reinhard + sqrt around the history); 0: [0, 1] colour
    float exposureScale;  // the encoding's exposure multiplier (ini)
    float hasExposure;    // 1: t5 holds the game's 1x1 exposure
    float hasReactive;    // 1: t6 holds the game's reactive mask
    float debugView;      // 1: the motion as colour; 2: the new frame's share; 3: the stability level; 4: r = the clip (t - 1), g = cut, b = confidence
    float indicator;      // 1: DittoSR's face in the corner (DittoSR is running; common.hlsli indicatorAt)
    float motionGamma;    // the history clip width while moving (0.9 originally)
    float motionShare;    // the new frame's base share while moving (0.3)
    float motionMinMax;   // how far the box is held within the samples' min / max while moving (1)
    float antiShimmer;    // the anti-shimmer's strength (0: off)
    float sharpness;      // 0 - 1: at rest soft below 0.6, sharpened above; moving, sharpened by it (sharpen.hlsl)
    float changeScale;    // how far the share of the image that changed drives the reaction (1)
    float shareFar;       // the new frame's share x this where no sample landed close (0.6 originally)
    float shareNear;      // ... x this where one did (1.4: ANEAR)
    float encodePower;    // the encoding's power after Reinhard (0.5: sqrt; 1: Reinhard alone - blends closer to linear)
    float motionNear;     // shareNear while moving (from 4 output pixels a frame; 0: shareNear throughout)
    float splitClip;      // 1: the history clipped by its low frequencies only, its detail kept unless it moved far
                          // (0: the whole history clipped)
    float history10;      // 1: the history is RGB10A2 - its stores dithered by half a step
    float frameWeight;    // x the new frame's share (1): lower - more persistence, smoother and blurrier in motion; higher - more responsive
    float splitX;         // > 0: the comparison - the sharpening writes the output left of this column only (the game's
                          // own upscaler's on the right), a line between
    float autoReactive;   // the reactive mask DittoSR derives when the game gives none: its strength (0: off)
    float autoExposure;   // 1: the convert pass measures the exposure (the game asked for it, giving none): t5 the last
                          // frame's, u2 this one's
    float historySharpen; // the history's detail made up for its resampling blur, in motion (upscale.hlsl; 0: off)
    float fusedSharpen;   // > 0: the upscale sharpens and writes the output itself, the sharpening pass skipped
    float upBits;         // upscale.hlsl: 1 the temporal clip box, 2 the linear blend (8 Reinhard's, 16 the blend alone),
                          // 128 the thin-feature lock
    float spare2;         // (free - the root constants' count kept: Relight's are as many)
    float depthStab;      // depth_stab (an experiment, 0: off): far content at rest or slow steadier - less of each new frame
    float farNear;        // the nearness (MotionDepthClip.w, ~ near / distance) below which a pixel counts as far
    float rampLo, rampHi; // the speed (output pixels a frame) from which, and at which in full, the base share is the moving one
    float spare5, spare6;
    float alphaSlow;      // > 0: the base share in slow motion (rampLo..rampHi), then on to the moving one by 8 px a frame
    float sharpenMode;    // 0: CAS; 1: RCAS (sharpen.hlsl); 2: off (the upscale writes the output, as it is)
};


// hf: the colour work's precision - half in the FP16 variant (DITTO_FP16, SM 6.2 with 16-bit types: twice the rate on
// RDNA and recent GPUs), float otherwise. Positions, weights and the moments stay float.
#if DITTO_FP16
typedef float16_t hf;
typedef float16_t3 hf3;
typedef float16_t4 hf4;
#else
typedef float hf;
typedef float3 hf3;
typedef float4 hf4;
#endif

// D3D11 (FXC, SM 5.0: DITTO_DX11): HLSL 2021's select is HLSL 2018's per-component ?:
#ifndef __HLSL_VERSION
#define select(c, a, b) ((c) ? (a) : (b))
#endif

SamplerState linearClamp : register(s0);

// Vulkan (DITTO_VK, SPIR-V): every storage image with its format spelled out - writing one without needs a device
// feature the game may not have enabled. The passes that write the game's output (the upscale, the sharpening) are
// compiled once per output format (OUTFMT), the upscale once more per history format (HISTFMT: RGB10A2 or RGBA16F);
// the stability levels R8, or R8G8 with the anti-shimmer's state (the Vulkan upscale always has it: 0 turns it off).
// R8, R8G8 and RGB10A2 as storage images are Vulkan's extended formats: dittosr_vk.cpp checks the device has them.
#if DITTO_VK
#define VKFMT(f) [[vk::image_format(f)]]
#else
#define VKFMT(f)
#endif
#ifndef OUTFMT
#define OUTFMT "rgba16f"
#endif
#ifndef HISTFMT
#define HISTFMT "rgba16f"
#endif

Texture2D<float> Exposure : register(t5);

float max3(float3 c) { return max(c.r, max(c.g, c.b)); }

float encExposure() {
    float e = hasExposure > 0.5 ? Exposure.Load(int3(0, 0, 0)) : 1.0;
    return max(e * exposureScale, 1e-8) / max(preExposure, 1e-8);
}

// The game's colour -> DittoSR's domain: [0, 1], roughly perceptual (it was tuned for LDR gamma colour: its 1/255 box
// margin, its 0.1 luma change). HDR: x pre-exposure removed and exposed, Reinhard by the largest channel (reversible),
// then sqrt. NaN and negatives -> 0.
float3 enc(float3 c, float e) {
    c = select(c > 0.0, c, 0.0);
    if (hdr > 0.5) {
        c = min(c * e, 65000.0);
        c = c / (1.0 + max3(c));
    }
    [branch] if (encodePower == 0.5) return sqrt(saturate(c));  // (the default: sqrt, cheaper than pow - a branch, as
    return pow(saturate(c), encodePower);                       // a ?: would compute both)
}

float3 dec(float3 g, float e) {
    float3 t = saturate(g);
    [branch] if (encodePower == 0.5) t = t * t;
    else t = pow(t, 1.0 / encodePower);
    if (hdr > 0.5) {
        t = t / max(1.0 - max3(t), 1.0 / 4096.0);
        t = t / e;
    }
    return t;
}

float3 ycc(float3 c) { return float3(0.25 * c.r + 0.5 * c.g + 0.25 * c.b, 0.5 * (c.r - c.b), 0.5 * c.g - 0.25 * (c.r + c.b)); }
float3 rgb(float3 y) { return float3(y.x + y.y - y.z, y.x + y.z, y.x - y.y - y.z); }
float mxc(float3 y) { return y.x + max(y.z, abs(y.y) - y.z); }  // (max(r, g, b) of a YCoCg colour)

// enc and ycc at hf precision: Reinhard in float (HDR values beyond half's range), the power and the rest in hf
#if DITTO_FP16
hf3 ench(float3 c, float e) {
    c = select(c > 0.0, c, 0.0);
    if (hdr > 0.5) {
        c = min(c * e, 65000.0);
        c = c / (1.0 + max3(c));
    }
    hf3 h = saturate((hf3)c);
    [branch] if (encodePower == 0.5) return sqrt(h);
    return pow(h, (hf)encodePower);
}
hf3 ycch(hf3 c) { return hf3(0.25 * c.r + 0.5 * c.g + 0.25 * c.b, 0.5 * (c.r - c.b), 0.5 * c.g - 0.25 * (c.r + c.b)); }
#else
#define ench enc
#define ycch ycc
#endif

// The indicator ([debug] indicator): DittoSR's icon in hard pixels - a pink rounded square, white eyes and smile - in
// the top-left corner, 12 x 12 cells of 1 pixel at 1080p, 2 at 1440p, 3 at 2160p. true: id is one of its pixels, c
// its colour in the game's output domain (linear when HDR, then / the exposure as the output is)
bool indicatorAt(uint2 id, float e, out float3 c) {
    c = 0.0;
    uint cell = max(1u, (uint)(os.y / 720.0));
    int2 p = int2(id / cell) - 1;  // (a cell's margin)
    if (any(p < 0) || any(p >= 12)) return false;
    static const uint shape[12] = {0x3FC, 0x7FE, 0xFFF, 0xFFF, 0xFFF, 0xFFF, 0xFFF, 0xFFF, 0xFFF, 0xFFF, 0x7FE, 0x3FC};
    static const uint white[12] = {0, 0, 0, 0, 0x090, 0, 0, 0x108, 0x0F0, 0, 0, 0};  // (the eyes one pixel, the smile within)
    uint bit = 1u << (uint)p.x;
    if (!(shape[p.y] & bit)) return false;
    // (the icon's gradient, F6BFE6 at the top to E89CD6 at the bottom)
    float3 pink = lerp(float3(0.965, 0.749, 0.902), float3(0.910, 0.612, 0.839), p.y / 11.0);
    c = (white[p.y] & bit) ? float3(1.0, 1.0, 1.0) : pink;
    if (hdr > 0.5) c = c * c * (0.3 + 0.7 * c);  // (about sRGB's decoding: linear)
    c /= e;
    return true;
}

// A history store: RGB10A2 rounds to 1/1023, and a stable pixel moves by 0.035 x the difference a frame - a difference
// under ~14 steps would never close. Half a step of noise (interleaved gradient noise, a new pattern each frame by the
// jitter) makes the rounding right on average.
float4 hstore(uint2 id, float3 g, float stab) {
    g = saturate(g);
    if (history10 > 0.5) {
        float2 p = float2(id) + jit * 97.0;
        float n = frac(52.9829189 * frac(dot(p, float2(0.06711056, 0.00583715))));
        g = saturate(g + (n - 0.5) / 1023.0);
    }
    return float4(g, stab);
}
)DITTO_HLSL";

inline constexpr char kDittoSrConvertHlsl[] =
R"DITTO_HLSL(// DittoSR's convert pass, from Snapdragon GSR 2's (BSD 3-Clause, licenses/LICENSE-snapdragon-gsr.txt): the motion of
// the nearest of the 3x3. Render size. u0 (RGBA16F): xy = the motion in NDC (2 x (uv - the previous uv)), z unused,
// w = the nearest of the 3x3's nearness (1 - depth: reversed-Z's own value, ~ 1 / distance, precise in half floats where
// it is small) - the next frame's disocclusion test reads it where the pixel went. (GSR 2's depth clip, which once took
// z, gave way to the motion pass's disocclusion test.)
//   One group more, below the image's (the dispatch's last row, its first group): the fast settling - how much of the
// image changed against the history. 16 x 16 points of a grid over the render image, in a 4 x 4 of cells; at each,
// whether this frame's colour differs from the history where the point was by over 0.1 in luma; each cell's share, then
// their mean into u1's one texel, the upscale's. A scene change, a menu closing, a fade: most of the image at once - the
// upscale's reaction then goes further. (Once two passes of their own, a dispatch and a barrier each.)
// t0 = depth (1: far once un-inverted), t1 = the game's motion vectors, t2 = the colour, t3 = the previous history.

Texture2D<float> InputDepth : register(t0);
Texture2D<float2> InputVelocity : register(t1);
Texture2D<float4> Color : register(t2);
Texture2D<float4> Hist : register(t3);
VKFMT("rgba16f") RWTexture2D<float4> Out : register(u0);
VKFMT("r32f") RWTexture2D<float> ChangeOut : register(u1);
VKFMT("r32f") RWTexture2D<float> ExposureOut : register(u2);  // (the auto exposure's 1 x 1)

float depthAt(int2 p, int2 ds) {
    float d = InputDepth.Load(int3(clamp(p, int2(0, 0), ds), 0));
    return depthInverted > 0.5 ? 1.0 - d : d;
}

// the motion at render pixel p, from the motion vectors' texel offset by best (in render pixels), in uv (uv - the
// previous uv)
float2 motionOf(int2 p, int2 best) {
    float2 texCoord = (float2(p) + 0.5) * rsRcp;
    int2 ms = int2(mvSize);
    int2 mp = clamp(int2(texCoord * mvSize), int2(0, 0), ms - 1);
    // (FSR: the previous uv = uv + mv x scale / size; ours: uv - the previous uv)
    // (the offset in the vectors' own texels: they may be at the output resolution)
    int2 mb = int2(round(float2(best) * mvSize * rsRcp));
    float2 mv = InputVelocity.Load(int3(clamp(mp + mb, int2(0, 0), ms - 1), 0));
    return -(mv * mvScale - jitCancel);
}

// the motion of the nearest of the 3x3 around render pixel p, in uv (uv - the previous uv); dmin: its depth
float2 motionAt(int2 p, out float dmin) {
    int2 ds = int2(rs) - 1, best = int2(0, 0);
    dmin = depthAt(p, ds);  // (the centre unless a neighbour is strictly nearer)
    for (int i = 0; i < 9; i++) {
        if (i == 4) continue;
        int2 q = int2(i % 3 - 1, i / 3 - 1);
        float dd = depthAt(p + q, ds);
        if (dd < dmin) { dmin = dd; best = q; }
    }
    return motionOf(p, best);
}

#if EDPE_NO_LDS
groupshared uint gsChangeSum;
#else
groupshared float gsHit[64], gsSeen[64];
#endif

void change(uint li) {
    float e = encExposure();
    int2 r = int2(rs);
#if EDPE_NO_LDS
    if (li == 0) gsChangeSum = 0u;
    GroupMemoryBarrierWithGroupSync();
    if (li < 16u) {
        int2 cp = int2(int(li) % 4, int(li) / 4);
        float c = 0.0, n = 0.0;
        [loop] for (int i = 0; i < 16; i++) {
            float2 g = (float2(cp * 4 + int2(i % 4, i / 4)) + 0.5) / 16.0;
            int2 q = int2(g * float2(r));
            float dmin;
            float2 puv = (float2(q) + 0.5) * rsRcp - motionAt(q, dmin);
            if (any(puv < 0.0) || any(puv > 1.0)) continue;
            float3 cur = enc(Color.Load(int3(q, 0)).rgb, e);
            float d = abs(dot(cur - Hist.SampleLevel(linearClamp, puv, 0.0).rgb, float3(0.25, 0.5, 0.25)));
            c += step(0.1, d); n += 1.0;
        }
        float cellRatio = n > 0.0 ? c / n : 0.0;
        InterlockedAdd(gsChangeSum, (uint)round(saturate(cellRatio) * 65536.0));
    }
    GroupMemoryBarrierWithGroupSync();
    if (li != 0) return;
    float s = float(gsChangeSum) * (1.0 / 65536.0);
    ChangeOut[uint2(0, 0)] = reset > 0.5 ? 0.0 : s / 16.0;
#else
    // (64 threads: 4 per cell, 4 points each)
    int cell = (int)li / 4, part = (int)li % 4;
    int2 cp = int2(cell % 4, cell / 4);
    float n = 0.0, c = 0.0;
    for (int i = part * 4; i < part * 4 + 4; i++) {
        float2 g = (float2(cp * 4 + int2(i % 4, i / 4)) + 0.5) / 16.0;
        int2 q = int2(g * float2(r));
        float dmin;
        float2 puv = (float2(q) + 0.5) * rsRcp - motionAt(q, dmin);
        if (any(puv < 0.0) || any(puv > 1.0)) continue;
        float3 cur = enc(Color.Load(int3(q, 0)).rgb, e);
        float d = abs(dot(cur - Hist.SampleLevel(linearClamp, puv, 0.0).rgb, float3(0.25, 0.5, 0.25)));
        c += step(0.1, d); n += 1.0;
    }
    gsHit[li] = c, gsSeen[li] = n;
    GroupMemoryBarrierWithGroupSync();
    if (li != 0) return;
    float s = 0.0;
    for (int k = 0; k < 16; k++) {
        float cc = gsHit[k * 4] + gsHit[k * 4 + 1] + gsHit[k * 4 + 2] + gsHit[k * 4 + 3];
        float nn = gsSeen[k * 4] + gsSeen[k * 4 + 1] + gsSeen[k * 4 + 2] + gsSeen[k * 4 + 3];
        s += nn > 0.0 ? cc / nn : 0.0;
    }
    ChangeOut[uint2(0, 0)] = reset > 0.5 ? 0.0 : s / 16.0;
#endif
}

#if EDPE_NO_LDS
groupshared uint gsLogSum;
#else
groupshared float gsLog[64];
groupshared float gsDepth[100];  // (the group's 8 x 8 and a pixel around: the depths, un-inverted)
#endif

void autoexp(uint li) {
    int2 r = int2(rs);
#if EDPE_NO_LDS
    if (li == 0) gsLogSum = 0u;
    GroupMemoryBarrierWithGroupSync();
    float s = 0.0;
    [loop] for (int i = 0; i < 16; i++) {
        int k = (int)li * 16 + i;
        int2 q = int2((float2(k % 32, k / 32) + 0.5) / 32.0 * float2(r));
        float3 c = max(Color.Load(int3(q, 0)).rgb, 0.0) / max(preExposure, 1e-8);
        s += log2(max(dot(c, float3(0.2126, 0.7152, 0.0722)), 1e-5));
    }
    uint qSum = (uint)clamp(round((s + 300.0) * 512.0), 0.0, 1048575.0);
    InterlockedAdd(gsLogSum, qSum);
    GroupMemoryBarrierWithGroupSync();
    if (li != 0) return;
    float t = float(gsLogSum) * (1.0 / 512.0) - 64.0 * 300.0;
#else
    float s = 0.0;
    for (int i = 0; i < 16; i++) {
        int k = (int)li * 16 + i;
        int2 q = int2((float2(k % 32, k / 32) + 0.5) / 32.0 * float2(r));
        float3 c = max(Color.Load(int3(q, 0)).rgb, 0.0) / max(preExposure, 1e-8);
        s += log2(max(dot(c, float3(0.2126, 0.7152, 0.0722)), 1e-5));
    }
    gsLog[li] = s;
    GroupMemoryBarrierWithGroupSync();
    if (li != 0) return;
    float t = 0.0;
    for (int j = 0; j < 64; j++) t += gsLog[j];
#endif
    float target = min(-log2(2.4) - t / 1024.0, 0.0);
    float prev = Exposure.Load(int3(0, 0, 0));
    bool fresh = reset > 0.5 || !(prev > 1e-12 && prev < 1e12);
    ExposureOut[uint2(0, 0)] = exp2(fresh ? target : lerp(log2(prev), target, 0.1));
}

[numthreads(8, 8, 1)]
void main(uint2 id : SV_DispatchThreadID, uint2 gid : SV_GroupID, uint li : SV_GroupIndex) {
    if (gid.y == (uint(rs.y) + 7) / 8) {  // (the extra row: its first group the change, its second the exposure)
        if (gid.x == 0) change(li);
        else if (gid.x == 1 && autoExposure > 0.5) autoexp(li);
        return;
    }
#if EDPE_NO_LDS
    if (any(id >= (uint2)rs)) return;
    float dmin;
    float2 v = motionAt(int2(id), dmin);
    Out[id] = float4(2.0 * v, 0.0, 1.0 - dmin);
#else
    // (the nearest of the 3x3: a moving silhouette's own motion over the background around it - its depths from the
    // group's 10 x 10 tile, each loaded once (clamped to the render image, as motionAt): 1.56 loads a pixel, not the 4
    // gathers (16 texels for its 9) each pixel made until 0.5.0)
    int2 ds = int2(rs) - 1;
    for (int i = (int)li; i < 100; i += 64)
        gsDepth[i] = depthAt(int2(gid * 8) - 1 + int2(i % 10, i / 10), ds);
    GroupMemoryBarrierWithGroupSync();
    if (any(id >= (uint2)rs)) return;
    int2 o = int2(id) - int2(gid * 8);
    int2 best = int2(0, 0);
    float dmin = gsDepth[(o.y + 1) * 10 + o.x + 1];  // (the centre unless a neighbour is strictly nearer)
    [unroll] for (int i = 0; i < 9; i++) {
        float dd = gsDepth[(o.y + i / 3) * 10 + o.x + i % 3];
        if (dd < dmin) { dmin = dd; best = int2(i % 3 - 1, i / 3 - 1); }
    }
    float2 v = motionOf(int2(id), best);
    Out[id] = float4(2.0 * v, 0.0, 1.0 - dmin);
#endif
}
)DITTO_HLSL";

inline constexpr char kDittoSrMotionHlsl[] =
R"DITTO_HLSL(// DittoSR's motion pass: the motion checks and the derived reactive mask. Render size - once per render pixel, not per output pixel
// (the upscale did them per output pixel: 8 reads of the motion at each, ratio^2 times over the same render pixels).
// u0 (RGBA8): x = the motion's change against its neighbours' (rj), y = the disocclusion, z = the
// derived reactive mask, w = this pixel's encoded luma - the next frame's reactive test reads it where the pixel went.
// t0 = the previous frame's motion pass, t1 = the convert pass's (this frame), t2 = the colour, t3 = the previous convert pass's.

Texture2D<float4> PrevMotion : register(t0);
Texture2D<float4> Mda : register(t1);
Texture2D<float4> Color : register(t2);
Texture2D<float4> PrevMda : register(t3);
VKFMT("rgba8") RWTexture2D<float4> Out : register(u0);

#define MC_MDA Mda
#define MC_PREVMDA PrevMda
#define MC_PREVMOTION PrevMotion
// The motion pass' checks for one render pixel (motion.hlsl, and the upscale at 1x - FUSED_MOTION): its uv, its convert
// pass texel (mda4), its encoded luma and its 3x3's range (lc, lmn, lmx: 0, 1, 0 when the reactive test is off). ax = x
// the motion's change against its neighbours' (rj), y the disocclusion, z the derived reactive mask, w the luma. The
// includer names the textures: MC_MDA (this frame's convert pass), MC_PREVMDA (the last frame's), MC_PREVMOTION (the
// last frame's ax).
void motionCore(float2 uv, float4 mda4, float lc, float lmn, float lmx, out float4 ax) {
    float2 puv = uv - 0.5 * mda4.xy;
    bool off = any(puv < 0.0) || any(puv > 1.0);
    if (reset > 0.5 || off) {
        ax = float4(0.0, 0.0, 0.0, lc);
        return;
    }
    // (the previous frame's motion where this pixel was: changed by over half a pixel more than its neighbours' -
    // another object's - less history, a narrower box. Against the neighbours: the camera speeding up or slowing down,
    // a hand on the mouse, changes every pixel's motion alike and cut the whole history; another object's edge changes it
    // here and not a little way off. The neighbours as far as the change itself (in output pixels, as when the upscale
    // did it), so a revealed strip's lie outside it)
    float4 pm = MC_PREVMDA.SampleLevel(linearClamp, puv, 0.0);
    float2 dlt = 0.5 * (mda4.xy - pm.xy) * os;
    float rad = clamp(length(dlt), 2.0, 16.0), pdif = 0.0;
    [unroll] for (int n = 0; n < 4; n++) {
        float2 nuv = uv + float2(n == 0 ? rad : n == 1 ? -rad : 0.0, n == 2 ? rad : n == 3 ? -rad : 0.0) * osRcp;
        float2 nm = MC_MDA.SampleLevel(linearClamp, nuv, 0.0).xy;
        float2 npm = MC_PREVMDA.SampleLevel(linearClamp, nuv - 0.5 * nm, 0.0).xy;
        pdif = max(pdif, length(dlt - 0.5 * (nm - npm) * os));
    }
    float rj = smoothstep(0.5, 2.0, pdif);
    // (the disocclusion: where the pixel was, the previous frame's surfaces - even the farthest of the four
    // around it - nearer than this one, and moving otherwise than it (their motion: the previous frame's convert pass
    // took the nearest's): it was hidden behind something that moved away. A turn of the camera, a still scene, or a
    // thin blade the jitter hits one frame and misses the next keep the history - GSR 2's depth clip cut it at every
    // depth edge as soon as anything moved, the depth alone at every sub-pixel blade: the grass's noise)
    float4 pn = MC_PREVMDA.GatherAlpha(linearClamp, puv);
    float np = min(min(pn.x, pn.y), min(pn.z, pn.w)), nc = mda4.w;
    float nearer = np > 1e-7 ? smoothstep(0.03, 0.15, 1.0 - nc / np) : 0.0;
    float dz = nearer * smoothstep(0.25, 1.0, pdif);
    // (the derived reactive mask, where the game gives none: the luma here against the previous frame's where this pixel
    // was, beyond what the 3x3's own spread explains - the jitter's aliasing of an edge or a blade stays within it; a
    // particle, smoke, a transparency or a flash on a flat area does not. Its history then counts less: no trail behind
    // what moves without motion vectors of its own)
    float rv = 0.0;
    if (autoReactive > 0.0) {
        float lp = MC_PREVMOTION.SampleLevel(linearClamp, puv, 0.0).w;
        rv = autoReactive * saturate((abs(lc - lp) - 2.0 * (lmx - lmn) - 0.06) * 5.0);
    }
    ax = float4(rj, dz, rv, lc);
}


#if !EDPE_NO_LDS
groupshared float gsLuma[100];  // (the group's 8 x 8 and a sample around: each encoded once, not by its 9 neighbours)
#endif

[numthreads(8, 8, 1)]
void main(uint2 id : SV_DispatchThreadID, uint2 gid : SV_GroupID, uint li : SV_GroupIndex) {
    float e = encExposure();
    int2 p = int2(id), cs = int2(rs) - 1;
    // the colour's luma here and the 3x3's spread (the reactive test - only when it is on)
    bool lumas = autoReactive > 0.0;
#if EDPE_NO_LDS
    if (any(id >= (uint2)rs)) return;
    float lc = 0.0, lmn = 1.0, lmx = 0.0;
    if (lumas) {
        [unroll] for (int i = 0; i < 9; i++) {
            int2 q = clamp(p + int2(i % 3 - 1, i / 3 - 1), int2(0, 0), cs);
            float l = dot(enc(Color.Load(int3(q, 0)).rgb, e), float3(0.25, 0.5, 0.25));
            lmn = min(lmn, l), lmx = max(lmx, l);
            if (i == 4) lc = l;
        }
    }
#else
    if (lumas) {
        for (int i = (int)li; i < 100; i += 64) {
            int2 q = clamp(int2(gid * 8) - 1 + int2(i % 10, i / 10), int2(0, 0), cs);
            gsLuma[i] = dot(enc(Color.Load(int3(q, 0)).rgb, e), float3(0.25, 0.5, 0.25));
        }
    }
    GroupMemoryBarrierWithGroupSync();
    if (any(id >= (uint2)rs)) return;
    float lc = 0.0, lmn = 1.0, lmx = 0.0;
    if (lumas) {
        int2 o = p - int2(gid * 8);
        [unroll] for (int i = 0; i < 9; i++) {
            float l = gsLuma[(o.y + i / 3) * 10 + o.x + i % 3];
            lmn = min(lmn, l), lmx = max(lmx, l);
            if (i == 4) lc = l;
        }
    }
#endif
    float4 ax;
    motionCore((float2(id) + 0.5) * rsRcp, Mda.Load(int3(p, 0)), lc, lmn, lmx, ax);
    Out[id] = ax;
}
)DITTO_HLSL";

inline constexpr char kDittoSrUpscaleHlsl[] =
R"DITTO_HLSL(// DittoSR's upscale. Output size.
// t0 = the previous history, t1 = the convert pass's (xy motion in NDC), t2 = the colour, t3 = the motion
// pass's (the motion checks, the derived reactive mask), t4 = the change's 1 x 1, t6 = the game's reactive mask
// (optional), t7 = the previous stability levels.
// u0 = the history (rgb in DittoSR's encoded domain), u1 = the game's output (the colour decoded back to the game's
// domain; fused or a debug view - else the sharpening writes it), u2 = the stability levels (R8 - the RGB10A2 history's
// alpha has 2 bits -, R8G8 with the anti-shimmer's state).
//   The current frame: the 3x3 render samples around the pixel, each where its jitter put it, weighted by a round
//   Gaussian of its distance in output pixels (narrow) and by a wider one in render pixels (smooth). (Once the narrow one
//   was stretched along the samples' edges, and widened while moving, a thin line's lock besides: on the Ally no visible
//   difference without them, 3-5 % faster - the one upscale since 0.3.0.) The history: Catmull-Rom at the
//   previous position, clipped toward the samples' mean in YCoCg to mean +- gamma sigma. The blend: a share of the new
//   frame by the samples' nearness, more where something changed (another object there, the depth standing out, much
//   of the image changed, the history well outside the box); a stable pixel at rest takes less of each new frame.

Texture2D<float4> PrevOutput : register(t0);
Texture2D<float4> MotionDepthClip : register(t1);
Texture2D<float4> InputColor : register(t2);
Texture2D<float4> Motion : register(t3);
Texture2D<float> Change : register(t4);
Texture2D<float> Reactive : register(t6);
#if FUSED_MOTION
// (at 1x: the motion pass' inputs and outputs - its checks done here, one render pixel this output pixel)
Texture2D<float4> PrevMotion : register(t8);
Texture2D<float4> PrevMda : register(t9);
RWTexture2D<float4> AuxOut : register(u3);
#define MC_MDA MotionDepthClip
#define MC_PREVMDA PrevMda
#define MC_PREVMOTION PrevMotion
// The motion pass' checks for one render pixel (motion.hlsl, and the upscale at 1x - FUSED_MOTION): its uv, its convert
// pass texel (mda4), its encoded luma and its 3x3's range (lc, lmn, lmx: 0, 1, 0 when the reactive test is off). ax = x
// the motion's change against its neighbours' (rj), y the disocclusion, z the derived reactive mask, w the luma. The
// includer names the textures: MC_MDA (this frame's convert pass), MC_PREVMDA (the last frame's), MC_PREVMOTION (the
// last frame's ax).
void motionCore(float2 uv, float4 mda4, float lc, float lmn, float lmx, out float4 ax) {
    float2 puv = uv - 0.5 * mda4.xy;
    bool off = any(puv < 0.0) || any(puv > 1.0);
    if (reset > 0.5 || off) {
        ax = float4(0.0, 0.0, 0.0, lc);
        return;
    }
    // (the previous frame's motion where this pixel was: changed by over half a pixel more than its neighbours' -
    // another object's - less history, a narrower box. Against the neighbours: the camera speeding up or slowing down,
    // a hand on the mouse, changes every pixel's motion alike and cut the whole history; another object's edge changes it
    // here and not a little way off. The neighbours as far as the change itself (in output pixels, as when the upscale
    // did it), so a revealed strip's lie outside it)
    float4 pm = MC_PREVMDA.SampleLevel(linearClamp, puv, 0.0);
    float2 dlt = 0.5 * (mda4.xy - pm.xy) * os;
    float rad = clamp(length(dlt), 2.0, 16.0), pdif = 0.0;
    [unroll] for (int n = 0; n < 4; n++) {
        float2 nuv = uv + float2(n == 0 ? rad : n == 1 ? -rad : 0.0, n == 2 ? rad : n == 3 ? -rad : 0.0) * osRcp;
        float2 nm = MC_MDA.SampleLevel(linearClamp, nuv, 0.0).xy;
        float2 npm = MC_PREVMDA.SampleLevel(linearClamp, nuv - 0.5 * nm, 0.0).xy;
        pdif = max(pdif, length(dlt - 0.5 * (nm - npm) * os));
    }
    float rj = smoothstep(0.5, 2.0, pdif);
    // (the disocclusion: where the pixel was, the previous frame's surfaces - even the farthest of the four
    // around it - nearer than this one, and moving otherwise than it (their motion: the previous frame's convert pass
    // took the nearest's): it was hidden behind something that moved away. A turn of the camera, a still scene, or a
    // thin blade the jitter hits one frame and misses the next keep the history - GSR 2's depth clip cut it at every
    // depth edge as soon as anything moved, the depth alone at every sub-pixel blade: the grass's noise)
    float4 pn = MC_PREVMDA.GatherAlpha(linearClamp, puv);
    float np = min(min(pn.x, pn.y), min(pn.z, pn.w)), nc = mda4.w;
    float nearer = np > 1e-7 ? smoothstep(0.03, 0.15, 1.0 - nc / np) : 0.0;
    float dz = nearer * smoothstep(0.25, 1.0, pdif);
    // (the derived reactive mask, where the game gives none: the luma here against the previous frame's where this pixel
    // was, beyond what the 3x3's own spread explains - the jitter's aliasing of an edge or a blade stays within it; a
    // particle, smoke, a transparency or a flash on a flat area does not. Its history then counts less: no trail behind
    // what moves without motion vectors of its own)
    float rv = 0.0;
    if (autoReactive > 0.0) {
        float lp = MC_PREVMOTION.SampleLevel(linearClamp, puv, 0.0).w;
        rv = autoReactive * saturate((abs(lc - lp) - 2.0 * (lmx - lmn) - 0.06) * 5.0);
    }
    ax = float4(rj, dz, rv, lc);
}

#endif
VKFMT(HISTFMT) RWTexture2D<float4> History : register(u0);
#if ANTI_SHIMMER
Texture2D<float2> PrevStab : register(t7);  // (x the stability level, y the anti-shimmer's running sign)
#else
Texture2D<float> PrevStab : register(t7);
#endif
VKFMT(OUTFMT) RWTexture2D<float4> Output : register(u1);
// (the temporal clip box: the luma's moments over the frames - the last frame's and this one's (RG16F): x its mean, y
// its square's. D3D12 and D3D11 at t10 / u4 (the 1x upscale's - the luma envelope's once), Vulkan at t8 / u3)
#define UP_MOM 1
#if DITTO_VK
Texture2D<float2> PrevMom : register(t8);
VKFMT("rg16f") RWTexture2D<float2> MomOut : register(u3);
#else
Texture2D<float2> PrevMom : register(t10);
RWTexture2D<float2> MomOut : register(u4);
#endif
bool upOn(uint b) { return ((uint)upBits & b) != 0u; }
// (the linear blend's: the encoded colour - Reinhard by the brightest channel, then ^ encodePower - in linear light and
// back, the exposure cancelling out; upBits 8, Reinhard's: the power alone undone - a square and a square root, the HDR
// peaks still bounded by Reinhard: no flashes from one bright sample)
float3 toLin(float3 t) {
    t = saturate(t);
    t = encodePower == 0.5 ? t * t : pow(t, 1.0 / encodePower);
    if (hdr > 0.5 && !upOn(8u)) t = t / max(1.0 - max(t.r, max(t.g, t.b)), 1.0 / 4096.0);
    return t;
}
float3 fromLin(float3 c) {
    c = max(c, 0.0);
    if (hdr > 0.5 && !upOn(8u)) c = c / (1.0 + max(c.r, max(c.g, c.b)));
    return encodePower == 0.5 ? sqrt(c) : pow(c, encodePower);
}
#if ANTI_SHIMMER
VKFMT("rg8") RWTexture2D<float2> StabOut : register(u2);
#else
VKFMT("r8") RWTexture2D<float> StabOut : register(u2);
#endif

float3 hist(float2 uv, out float3 low) {  // (Catmull-Rom in 5 bilinear taps; low: their plain mean, ~3 pixels wide)
    float2 sz = os, p = uv * sz, c1 = floor(p - 0.5) + 0.5, f = p - c1;
    float2 w0 = f * (-0.5 + f * (1.0 - 0.5 * f)), w1 = 1.0 + f * f * (-2.5 + 1.5 * f);
    float2 w2 = f * (0.5 + f * (2.0 - 1.5 * f)), w3 = f * f * (-0.5 + 0.5 * f), w12 = w1 + w2;
    float2 q0 = (c1 - 1.0) / sz, q3 = (c1 + 2.0) / sz, q12 = (c1 + w2 / w12) / sz;
    float3 a = PrevOutput.SampleLevel(linearClamp, float2(q12.x, q0.y), 0.0).rgb;
    float3 b = PrevOutput.SampleLevel(linearClamp, float2(q0.x, q12.y), 0.0).rgb;
    float3 c = PrevOutput.SampleLevel(linearClamp, q12, 0.0).rgb;
    float3 d = PrevOutput.SampleLevel(linearClamp, float2(q3.x, q12.y), 0.0).rgb;
    float3 g = PrevOutput.SampleLevel(linearClamp, float2(q12.x, q3.y), 0.0).rgb;
    low = 0.2 * (a + b + c + d + g);
    float3 r = a * w12.x * w0.y + b * w0.x * w12.y + c * w12.x * w12.y + d * w3.x * w12.y + g * w12.x * w3.y;
    float ws = w12.x * w0.y + w0.x * w12.y + w12.x * w12.y + w3.x * w12.y + w12.x * w3.y;
    return saturate(r / ws);
}

void put(uint2 id, float3 g, float2 stab, float e, float3 shown) {
    g = saturate(g);
    float4 hs = hstore(id, g, stab.x);
    History[id] = hs;
    // (fused: the output from the history as stored - RGB10A2 rounds it to 1/1023, as the sharpening pass reads it -
    // plus the sharpening's own term: a still pixel's frame-to-frame wobble below a step stays hidden as it did; the
    // unrounded value showed it, the shimmer at rest up 10 %)
    if (history10 > 0.5) shown = round(hs.rgb * 1023.0) / 1023.0 + (shown - g);
#if ANTI_SHIMMER
    StabOut[id] = stab;
#else
    StabOut[id] = stab.x;
#endif
    // (sharpen.hlsl writes the output; a debug view, fused or the sharpening off - but in the comparison: here)
    if (debugView < 0.5 && fusedSharpen <= 0.0 && !(sharpenMode > 1.5 && splitX <= 0.0)) return;
    float3 o = dec(saturate(shown), e);
    float3 ic;
    if (indicator > 0.5 && indicatorAt(id, e, ic)) o = ic;
    Output[id] = float4(o, 1.0);
}
void put(uint2 id, float3 g, float2 stab, float e) { put(id, g, stab, e, g); }

// The group's render samples: an 8 x 8 output tile reads at most 10 x 10 of them (8 / ratio and its 3x3's margin, at
// ratio 1 and above), each loaded and encoded once into groupshared memory - not by each of the 9 x ratio^2 output
// pixels around it (~20 at 1.5x, ~80 at 3x). One sample more on each side: the tile's bounds and a pixel's own 3x3
// round the same floor apart and can land a sample apart (seen at 3x, where q + jitter falls on whole samples). A
// pixel whose 3x3 still falls outside, or below ratio 1, its own loads.
// (the group: 16 x 8 output pixels - dittosr.cpp kUpGX, kUpGY: on the ROG Ally 0.16 ms less at 2x than 8 x 8, fewer
// samples of the tile's margin loaded per pixel; 32 x 8 and 16 x 16 slower)
#define GX 16
#define GY 8
#define TILE (GX + 4)   // (the tile's row pitch: the group's width at ratio 1 and its margin)
#define TILEH (GY + 4)
#if !EDPE_NO_LDS
groupshared hf3 gsTile[TILE * TILEH];  // (the samples encoded, in YCoCg: converted once, not by each pixel's 3x3)
#endif

int2 sampleBase(uint2 p) {  // (the 3x3's centre sample, as main computes it)
    float2 uv = (float2(p) + 0.5) * osRcp, q = uv * rs;
    return int2(floor(q + jit));
}

hf3 sampleAt(int2 p, int2 cs, float e) {
    return ycch(ench(InputColor.Load(int3(clamp(p, int2(0, 0), cs), 0)).rgb, e));
}

// The disocclusion's fill: Catmull-Rom over the 4 x 4 jittered samples around q (from the tile), held within the
// nearest 2 x 2's range (no ringing) - where no history is left, an edge sharp from the first frame; the Gaussians'
// estimate is soft there, and blocky at 3x. false: the 4 x 4 not all in the tile.
bool spatial(float2 q, int2 t0, int2 tw, out float3 o) {
#if EDPE_NO_LDS
    o = 0.0;
    return false;
#else
    float2 g = q + jit - 0.5;  // (sample p stands for p + 0.5 - jit: in sample index space)
    int2 p1 = int2(floor(g));
    float2 f = g - float2(p1);
    int2 a = p1 - 1 - t0;
    o = 0.0;
    if (any(a < 0) || any(a + 3 > tw - 1)) return false;
    float4 wx = float4(f.x * (-0.5 + f.x * (1.0 - 0.5 * f.x)), 1.0 + f.x * f.x * (-2.5 + 1.5 * f.x),
                       f.x * (0.5 + f.x * (2.0 - 1.5 * f.x)), f.x * f.x * (-0.5 + 0.5 * f.x));
    float4 wy = float4(f.y * (-0.5 + f.y * (1.0 - 0.5 * f.y)), 1.0 + f.y * f.y * (-2.5 + 1.5 * f.y),
                       f.y * (0.5 + f.y * (2.0 - 1.5 * f.y)), f.y * f.y * (-0.5 + 0.5 * f.y));
    float3 s = 0.0, mn = 1e4, mx = -1e4;
    [unroll] for (int j = 0; j < 4; j++) {
        [unroll] for (int i = 0; i < 4; i++) {
            float3 c = (float3)gsTile[(a.y + j) * TILE + a.x + i];
            s += c * (wx[i] * wy[j]);
            if ((i == 1 || i == 2) && (j == 1 || j == 2)) { mn = min(mn, c); mx = max(mx, c); }
        }
    }
    o = clamp(s, mn, mx);
    return true;
#endif
}

[numthreads(GX, GY, 1)]
)DITTO_HLSL"
R"DITTO_HLSL(void main(uint2 id : SV_DispatchThreadID, uint2 gid : SV_GroupID, uint li : SV_GroupIndex) {
    float e = encExposure();
    int2 cs = int2(rs) - 1;
    uint2 g0 = gid * uint2(GX, GY);
    int2 t0 = sampleBase(g0) - 2, tw = sampleBase(min(g0 + uint2(GX - 1, GY - 1), (uint2)os - 1)) + 3 - t0;
#if EDPE_NO_LDS
    const bool tiled = false;
#else
    bool tiled = tw.x <= TILE && tw.y <= TILEH;
    if (tiled) {
        // (the row by a float reciprocal: an integer division by tw.x costs more than the loads)
        float rw = 1.0 / float(tw.x);
        for (int i = (int)li; i < tw.x * tw.y; i += GX * GY) {
            int y = int((float(i) + 0.5) * rw);
            int2 o = int2(i - y * tw.x, y);
            gsTile[o.y * TILE + o.x] = sampleAt(t0 + o, cs, e);
        }
    }
    GroupMemoryBarrierWithGroupSync();
#endif
    if (any(id >= (uint2)os)) return;
    float2 uv = (float2(id) + 0.5) * osRcp, q = uv * rs;
    float4 mda4 = MotionDepthClip.SampleLevel(linearClamp, uv, 0.0);
    float mlen = length(0.5 * mda4.xy * os);
    float mf = saturate((mlen - 0.5) / 3.5), wd = width > 0.0 ? width : 1.0;
    float ks = max(ratio, 1.0) / wd;
    int2 b0 = sampleBase(id);
    bool inTile = tiled && all(b0 - t0 >= 1) && all(b0 - t0 <= tw - 2);
    // (the samples' colour work at hf precision - half in the FP16 variant; positions and weights in float, the
    // moments in hf about the centre sample - no cancellation; the whole estimate in YCoCg, back to RGB once at the end)
    hf3 cc[9];
#if !EDPE_NO_LDS
    [branch] if (inTile) {  // (one branch around the 9 reads, not one in each: 0.5 ms of 6 on a 2 CU RDNA 2)
        int o0 = (b0.y - t0.y - 1) * TILE + b0.x - t0.x - 1;
        [unroll] for (int i = 0; i < 9; i++) cc[i] = gsTile[o0 + (i / 3) * TILE + i % 3];
    } else
#endif
    {
        [unroll] for (int i = 0; i < 9; i++) cc[i] = sampleAt(b0 + int2(i % 3 - 1, i / 3 - 1), cs, e);
    }
    hf3 sg = 0.0, ymn = 1e4, ymx = -1e4, m1h = 0.0, m2h = 0.0;
    float wg = 0.0;
    const float L2E = 1.44269504;
    float2 d0 = float2(b0) + 0.5 - jit - q;
    float3 dx = d0.x + float3(-1.0, 0.0, 1.0), dy = d0.y + float3(-1.0, 0.0, 1.0);
    // the edge: the samples' luma gradient (Sobel); the narrow Gaussian stretched along it, narrow across it (r2 =
    // |d|^2 - 0.75 es dt^2, dt by steps from the centre's). 0.2.4 had it, 0.3.0 dropped it for speed; back with the
    // anti-shimmer at 0.8 it beat 0.3.1 on every 3x scene, PSNR and shimmer alike, +0.58 ms on a 2 CU RDNA 2)
    // (the samples' range and moments first: the edge's luma range is theirs)
    [unroll] for (int i = 0; i < 9; i++) {
        ymn = min(ymn, cc[i]); ymx = max(ymx, cc[i]);
        if (i != 4) { hf3 dc = cc[i] - cc[4]; m1h += dc; m2h += dc * dc; }
    }
    hf lmnh = ymn.x, lmxh = ymx.x;
    // (upBits 128, the thin-feature lock (on by default): a line one sample thin - the centre above or below both its
    // neighbours on an axis or a diagonal, by a real step and against the 3 x 3's range. Found here, while the 3 x 3 is
    // in registers - one float kept for the clip and the blend below, not the 9 samples until then)
    float lockF = 0.0;
    [branch] if (upOn(128u) && mlen < 1.0) {  // (at rest alone - the motion's known here, the stability later)
        hf lc0 = cc[4].x;
        hf4 la = hf4(cc[3].x, cc[1].x, cc[0].x, cc[2].x), lb = hf4(cc[5].x, cc[7].x, cc[8].x, cc[6].x);
        hf4 rg = max(min(lc0 - la, lc0 - lb), min(la - lc0, lb - lc0));
        float ridge = (float)max(max(rg.x, rg.y), max(rg.z, rg.w));
        lockF = saturate(ridge / max((float)(lmxh - lmnh), 0.02) * 2.0) * saturate(ridge * 25.0);
    }
#if FUSED_MOTION
    // (1x: the motion pass' checks here - the 3x3 the tile's around this pixel (b0 = id), its luma the YCoCg's Y; written
    // for the next frame's, every pixel, before any return)
    float4 axF;
    motionCore(uv, mda4, (float)cc[4].x, (float)lmnh, (float)lmxh, axF);
    AuxOut[id] = axF;
#endif
    float gx = (float)((cc[2].x + (hf)2.0 * cc[5].x + cc[8].x) - (cc[0].x + (hf)2.0 * cc[3].x + cc[6].x));
    float gy = (float)((cc[6].x + (hf)2.0 * cc[7].x + cc[8].x) - (cc[0].x + (hf)2.0 * cc[1].x + cc[2].x));
    float g2 = gx * gx + gy * gy, rg = rsqrt(max(g2, 1e-10));
    float es = saturate(g2 * rg / (4.0 * (float)(lmxh - lmnh) + 1e-3));
    float2 tng = g2 > 1e-10 ? float2(-gy, gx) * rg : float2(0.0, 1.0);
    float kn = -2.26 * L2E * ks * ks, ke = 0.75 * es;
    float dt0 = dot(d0, tng);
    float3 m1 = (float3)m1h / 9.0, sig = sqrt(max((float3)m2h / 9.0 - m1 * m1, 0.0));
    m1 += (float3)cc[4];
    // (the smooth estimate - where no sample landed close, and with no history: the bilinear of the 4 samples around
    // the pixel (its 2 x 2 corner b0 or b0 - 1 on each axis). Once a round Gaussian over the 3 x 3: the same PSNR and
    // shimmer on the harness, 0.09 ms less on the ROG Ally at 1.5x and 2x)
    float2 gq = q + jit - 0.5, fb = gq - floor(gq);
    bool hx = floor(gq.x) >= float(b0.x), hy0 = floor(gq.y) >= float(b0.y);
    hf3 c00 = hy0 ? (hx ? cc[4] : cc[3]) : (hx ? cc[1] : cc[0]), c10 = hy0 ? (hx ? cc[5] : cc[4]) : (hx ? cc[2] : cc[1]);
    hf3 c01 = hy0 ? (hx ? cc[7] : cc[6]) : (hx ? cc[4] : cc[3]), c11 = hy0 ? (hx ? cc[8] : cc[7]) : (hx ? cc[5] : cc[4]);
    float3 cs2 = lerp(lerp((float3)c00, (float3)c10, fb.x), lerp((float3)c01, (float3)c11, fb.x), fb.y);
    // (the narrow Gaussian over those same 4 samples - the pixel's cell: the 3 x 3's other 5 are a render pixel or more
    // from the pixel, their weights under 3 % at 2x along an edge and ~0 at 3x. Over all 9 until 0.4.2: the harness'
    // battery the same at 2x and 3x, +- 0.01 dB at 1.5x; on the ROG Ally 0.125 ms less at 1080p 1.5x, none at 2x)
    {
        float ix = hx ? 0.0 : -1.0, iy = hy0 ? 0.0 : -1.0;
        float2 ddx = hx ? dx.yz : dx.xy, ddy = hy0 ? dy.yz : dy.xy;
        float2 tx = dt0 + tng.x * float2(ix, ix + 1.0), ty = tng.y * float2(iy, iy + 1.0);
        float4 dt4 = float4(tx.x + ty.x, tx.y + ty.x, tx.x + ty.y, tx.y + ty.y);
        float4 r2 = float4(ddx.x * ddx.x + ddy.x * ddy.x, ddx.y * ddx.y + ddy.x * ddy.x, ddx.x * ddx.x + ddy.y * ddy.y, ddx.y * ddx.y + ddy.y * ddy.y);
        float4 w4 = exp2(kn * (r2 - ke * dt4 * dt4));
        sg = c00 * (hf)w4.x + c10 * (hf)w4.y + c01 * (hf)w4.z + c11 * (hf)w4.w;
        wg = w4.x + w4.y + w4.z + w4.w;
        // (upBits 2, the linear blend: the 4 samples averaged in linear light - a highlight smaller than a pixel keeps
        // its share of the light; averaged encoded (Reinhard, square root) it all but vanished)
        // (glints: the same where one of the 4 is bright (encoded luma above 0.7 - about 1 in linear light): a spark
        // smaller than a pixel keeps its light, the rest of the image as it was - and its cost there alone. Harness, 1x:
        // the glints 31.85 -> 34.72 dB, the wires against the sky +1.5 dB)
        bool lin4 = (upOn(2u) && !upOn(16u)) || max(max((float)c00.x, (float)c10.x), max((float)c01.x, (float)c11.x)) > 0.7;
        [branch] if (lin4) {  // (16: the blend alone)
            float3 lsum = toLin(rgb((float3)c00)) * w4.x + toLin(rgb((float3)c10)) * w4.y + toLin(rgb((float3)c01)) * w4.z + toLin(rgb((float3)c11)) * w4.w;
            sg = (hf3)(ycc(fromLin(lsum / max(wg, 1e-6))) * max(wg, 1e-6));
        }
    }
    float3 cg = (float3)sg / max(wg, 1e-6);
    float cf = saturate(wg);
    float3 cur = lerp(cs2, cg, smoothstep(0.05, conf > 0.0 ? conf : 0.6, cf));
    float dcur = cur.x - cs2.x;  // (fused sharpening: the new frame's detail - its narrow estimate over its smooth one)
    float2 puv = uv - 0.5 * mda4.xy;
    if (debugView > 0.5 && debugView < 1.5) { put(id, float3(saturate(abs(0.5 * mda4.xy * os) * 64.0), 0.0), float2(0.0, 0.5), 1.0); return; }
    bool off = any(puv < 0.0) || any(puv > 1.0);
    if (reset > 0.5 || off) {  // (no history: the disocclusion's fill, else the smooth estimate)
        float3 fill;
#if UP_MOM
        MomOut[id] = float2(cs2.x, cs2.x * cs2.x);
#endif
        put(id, rgb(inTile && spatial(q, t0, tw, fill) ? fill : cs2), float2(0.0, 0.5), e);
        return;
    }
    // the motion pass's, at render size: x = the motion's change against its neighbours' (rj), y = the disocclusion
    // (dz), z = the derived reactive mask
#if FUSED_MOTION
    float4 ax = axF;
#else
    float4 ax = Motion.SampleLevel(linearClamp, uv, 0.0);
#endif
    float rj = ax.x, dz = ax.y;
    // (where the history is lost - something revealed, another object's edge - the fill takes the place of the
    // Gaussians' estimate: sharp from the first frame)
    float lost = saturate(max(rj, dz) * 1.5 - 0.25);
    [branch] if (lost > 0.0 && inTile) {
        float3 fill;
        if (spatial(q, t0, tw, fill)) cur = lerp(cur, fill, lost);
    }
    float3 hl, hy = ycc(hist(puv, hl));
    hl = ycc(hl);
    // (the stability level where the pixel was)
#if ANTI_SHIMMER
    float2 sp2 = PrevStab.SampleLevel(linearClamp, puv, 0.0);
    float sp = sp2.x, up = sp2.y * 2.0 - 1.0;
#else
    float sp = PrevStab.SampleLevel(linearClamp, puv, 0.0);
#endif
    // (the share of the image that changed against its history - the change pass's one pixel)
    float gch = changeScale * smoothstep(0.2, 0.5, Change.Load(int3(0, 0, 0)));
    float rest = gammaRest > 0.0 ? gammaRest : 1.5;
    float gam = lerp(rest, motionGamma, saturate(mlen * 0.25)) * (1.0 - 0.5 * dz);
    gam *= 1.0 - 0.6 * rj;
    // (the thin-feature lock, at rest and stable: the line's box twice as wide and less of each new frame - the jittered
    // samples that miss it no longer clip and pull it away in turn - FSR's locks)
    // (moving: the box mean +- gamma sigma within the samples' own range - min / max, as far as the pixel moves)
#if UP_MOM
    // (the temporal clip box: at rest and stable, the box's luma about its mean over the frames and as wide as the
    // frames' spread at least - each frame's jittered 3 x 3 no longer moves the box, the history's thin detail no longer
    // clipped in turn; the running mean 0.1 of each frame then, the frame alone where moving or cut. Harness, still
    // grass: 3x 33.40 -> 34.84 dB, its shimmer 1.56 -> 1.28; 1x 39.32 -> 39.56 dB, 1.74 -> 1.59)
    // (the last moments read only at rest and stable - where the box uses them)
    float2 pm = 0.0;
    [branch] if (upOn(1u) && sp > 0.0 && mlen < 1.0) pm = PrevMom.SampleLevel(linearClamp, puv, 0.0);
    // (the particles' response - a texture swapped under the pixel, a flipbook fire or smoke at its own rate: the 3 x 3's
    // mean against the history's low frequencies (hl, ~3 pixels), by the samples' spread - with the jitter alone both
    // low-passed, they agree; a new texture moves them apart. There the box narrows toward 1 sigma - no lock, no temporal
    // box - and the old texture is clipped, not blended in. The threshold up x 3 by 2x: below the render's sampling the
    // 3 x 3's mean wobbles with the jitter itself. Harness, the fire at rest, 1x: 39.1 -> 43.5 dB, FSR 45.5; the
    // still grass's shimmer 1.16 -> 1.47 - at x 2 (0.5); x 1.2 (0.3) now, softer: the fire 42.5 dB, the grass 1.32)
    float chg = saturate((abs(m1.x - hl.x) / (sig.x + 0.03) - 0.5 * (1.0 + 2.0 * saturate(ratio - 1.5))) * 1.2);
    if (upOn(256u)) {
        // Stability preset: keep 1-2px architectural lines locked across missed jitter phases
        // instead of misclassifying subpixel jitter misses as animated fire/particles.
        chg = saturate((abs(m1.x - hl.x) / (sig.x + 0.05) - (1.5 + 1.5 * saturate(ratio - 1.0))) * 0.8);
    }
    float lockK = lockF * sp * (1.0 - saturate(mlen)) * (upOn(256u) ? 1.0 : (1.0 - chg));
    gam *= 1.0 + lockK * (upOn(256u) ? 1.5 : 1.0);
    gam = lerp(gam, min(gam, upOn(256u) ? 1.75 : 1.0), chg);
    float tmY = m1.x, tm2 = m1.x * m1.x + sig.x * sig.x;
    {
        float rf = sp * (1.0 - saturate(mlen)) * (pm.y > 0.0 ? 1.0 : 0.0) * (upOn(1u) ? 1.0 : 0.0) * (1.0 - chg);  // (upBits 1 off: the frame's box alone)
        float wM = lerp(1.0, 0.1, rf);
        tmY = lerp(pm.x, tmY, wM), tm2 = lerp(pm.y, tm2, wM);
        float tsg = sqrt(max(tm2 - tmY * tmY, 0.0));
        m1.x = lerp(m1.x, tmY, rf), sig.x = lerp(sig.x, max(sig.x, tsg), rf);
    }
#endif
    float3 blo = m1 - gam * sig, bhi = m1 + gam * sig;
    float mm = motionMinMax * saturate(mlen * 0.5);
    blo = lerp(blo, max(blo, (float3)ymn), mm); bhi = lerp(bhi, min(bhi, (float3)ymx), mm);
)DITTO_HLSL"
R"DITTO_HLSL(    float3 bc = 0.5 * (blo + bhi), ext3 = 0.5 * (bhi - blo) + 1.0 / 255.0;
    // (splitClip: the box against the history's low frequencies - the jittered samples' aliasing of fine detail no
    // longer counts as a change - the clip moving those alone; the detail above them kept, fading as the low ones fall
    // far out: a real change, the detail stale as well. Else the whole history clipped, in motion toward one aliased frame)
    float3 hc = splitClip > 0.5 ? hl : hy;
    float3 dir = hc - bc;
    float3 ad = abs(dir) / ext3;
    float t = max(ad.x, max(ad.y, ad.z));
    float3 hcc = t > 1.0 ? bc + dir / t : hc;
    // (historySharpen: that detail a little stronger as far as the history was resampled off whole pixels, 4 f (1 - f) -
    // the axes' mean, nothing at rest or on whole-pixel pans. Catmull-Rom there softens it a little (half a pixel off:
    // detail 4 pixels wide x 0.88), and in motion that compounds frame after frame: moving detail went soft however
    // steady. x 1.03 up to 2x, 1.05 from 3x (constants.h), the extra bounded: beyond, the tiles' zone plate drifted; the
    // taps' own detail sharpened in hist(), bounded by their range, did as well but cost 0.3 ms on a 2 CU RDNA 2 - its
    // registers)
    float2 rf = frac(puv * os - 0.5), rl = 4.0 * rf * (1.0 - rf);
    float dk = 1.0 + historySharpen * 0.5 * (rl.x + rl.y);
    // (the extra held within the samples' range - past it, it grew into the tiles' zone plate over the frames)
    float3 dtl = (hy - hl) * (1.0 - smoothstep(1.0, 2.5, t)), bse = hcc + dtl;
    float3 lo = min(bse, min(hcc, (float3)ymn)), hi = max(bse, max(hcc, (float3)ymx));
    hy = splitClip > 0.5 ? clamp(bse + (dk - 1.0) * dtl, lo, hi) : hcc;
    float dhis = hy.x - hcc.x;  // (fused sharpening: the history's detail over its low frequencies)
    // (above 2x - hr 0 to 1 at 3x - moving, more of the new frame: its jittered samples are what carries a moving
    // object's detail, the history resampled every frame softening it - at 3x a moving object matched FSR's at 2.3x,
    // and the grass still shimmered half as much as FSR's)
    float hr = saturate(ratio - 2.0);
    float bRest = lerp(0.2, alphaRest > 0.0 ? alphaRest : 0.035, sp), bMove = motionShare * (1.0 + 0.67 * hr);
    float rmp = saturate((mlen - rampLo) / max(rampHi - rampLo, 1e-3));
    float base = alphaSlow > 0.0 ? lerp(lerp(bRest, max(bRest, alphaSlow), rmp), bMove, saturate((mlen - rampHi) / max(8.0 - rampHi, 1e-3)))
                                 : lerp(bRest, bMove, rmp);
    // (moving, less contrast between the pixels a sample landed near and the rest: each frame's own pattern of them
    // shimmers - at rest it is what resolves the detail)
    float near = motionNear > 0.0 ? lerp(shareNear, motionNear, mf) : shareNear;
    // (below 1.5x, still and stable, less of each near sample: x 0.67 at 1x, easing back by 1.5x - at 1x one lands near
    // every pixel each frame, and the still grass shimmered 2.52 -> 1.64 with it (frame weight halved). Not moving:
    // there it trailed the tiles' moving square, -0.4 dB)
    near *= 1.0 - 0.33 * (1.0 - saturate((ratio - 1.0) * 2.0)) * sp * (1.0 - saturate(mlen));
    float landw = smoothstep(0.05, 0.8, cf);
    float a = base * lerp(shareFar, near, landw);
    // (frame_weight: the user's persistence - the reactions below still take over where something changed. Above 1, in
    // full moving and a quarter of its excess at rest: there the jittered samples it lets in showed as a grain - a
    // sharpening at rest with the sharpening off)
    float fwRest = frameWeight > 1.0 ? 1.0 + 0.25 * (frameWeight - 1.0) : frameWeight;
    a = saturate(a * lerp(fwRest, frameWeight, mf));
    // (anti_shimmer: the sign of the new frame's difference from the history, its running mean where the pixel was
    // (updated as samples land near it). Alternating - the samples scattered around the history: aliasing - less of the
    // new frame; consistent - the history lagging behind a change - as it is; none with the history outside the box
    // (a change, not aliasing: a moving shadow's edge keeps up))
#if ANTI_SHIMMER
    float sIn = clamp((cur.x - hy.x) * 250.0, -1.0, 1.0);
    float un = lerp(up, sIn, 0.5 * landw);
    a *= 1.0 - antiShimmer * (1.0 - abs(un)) * sp * saturate(2.0 - 2.0 * t);
#endif
    a *= 1.0 - 0.6 * lockK;  // (the thin-feature lock: less of each new frame)
    // (depth_stab, an experiment: far content - many features a pixel, aliasing as the jitter samples it - at rest or
    // slow (off by 2 output pixels a frame: a turn moves it as much as near content) and stable, less of each new
    // frame; the reactions below still take over where something changed)
    [branch] if (depthStab > 0.0) {
        float far = saturate((farNear - mda4.w) / max(0.5 * farNear, 1e-8)) * (1.0 - saturate(mlen * 0.5)) * sp;
        a *= 1.0 - 0.6 * depthStab * far;
    }
    a = lerp(a, 0.6, dz);
    // the reaction: the history outside the samples' range by t - something changed - the new frame by it
    // (with much of the image changed the reaction goes further: the new frame up to 0.95)
    a = lerp(a, lerp(0.5, 0.95, gch), saturate((t - 1.0) * react));
    a = lerp(a, max(a, 0.5), gch);
    a = lerp(a, max(a, 0.6), rj);
    // (the game's reactive mask: particles, transparencies without motion of their own - more of the new frame)
    // (none from the game: the motion pass's derived one - the luma changed beyond what the jitter explains)
    float rv = 0.0;
    if (hasReactive > 0.5) rv = max(saturate(Reactive.SampleLevel(linearClamp, uv, 0.0) * reactiveScale), ax.z);  // (ax.z: the derived one)
    else rv = ax.z;
    a = max(a, rv);
    // (the stability for the next frame: 0 where the history was cut, else one step up. Above 2x at rest, a step only
    // when a sample landed near the pixel: at 3x one does every ~9 frames, and a step each frame had the pixel stable -
    // taking little of each new sample - before its first ones came; 30.8 to 31.9 dB on still grass at 3x, as a pixel
    // after a cut converges)
    bool cut = t > 1.25 || rj > 0.5 || dz > 0.5 || gch > 0.5 || rv > 0.5;
    float3 res = rgb(lerp(hy, cur, saturate(a)));
    // (upBits 2: the blend in linear light - the box, the clip and the reactions encoded as before)
    if (upOn(2u)) res = fromLin(lerp(toLin(rgb(hy)), toLin(rgb(cur)), saturate(a)));
    // (very bright: the box, the clip and the fill are per YCoCg component - a saturated bright colour (an orange
    // light strip) at their corners came out with a channel above every sample's, near 1 encoded: decoded many times the
    // light, a flash the bloom spreads (Cyberpunk's club light bars flashed in bursts, the camera swaying). Each channel
    // no higher than the brightest sample's brightest one - the samples read again from the tile, not kept in registers
    // (kept from the 3 x 3's first pass, one float more live: 4 - 6 % slower on a 2 CU Radeon iGPU).
    // It replaces 0.3.0's flash fix - the detail held within the samples' range where bright - and history_sharpen off
    // there: without them the harness' bright sky sparkled less (25.5 -> 21.2 at 2x), 0.08 ms less on a 2 CU RDNA 2)
    float rb = max(res.r, max(res.g, res.b));
#if !EDPE_NO_LDS
    [branch] if (rb > 0.8 && inTile) {
        int o0 = (b0.y - t0.y - 1) * TILE + b0.x - t0.x - 1;
        float smx = 0.0;
        [unroll] for (int i = 0; i < 9; i++) smx = max(smx, mxc((float3)gsTile[o0 + (i / 3) * TILE + i % 3]));
        res = lerp(res, min(res, smx), smoothstep(0.8, 0.9, rb));
    }
#endif
#if UP_MOM
    MomOut[id] = float2(tmY, tm2);  // (the moments for the next frame)
#endif
    bool landed = hr <= 0.0 || cf > 0.15 * hr || mlen > 1.0;
    float stab = cut ? 0.0 : min(sp + (landed ? stabStep : 0.0), 1.0);
#if ANTI_SHIMMER
    float2 stab2 = float2(stab, 0.5 + 0.5 * (cut ? sIn : un));
#else
    float2 stab2 = float2(stab, 0.5);
#endif
    if (debugView > 1.5) {  // (the history as usual, the output a view of the decision)
        float3 v = debugView < 2.5 ? saturate(a).xxx : debugView < 3.5 ? sp.xxx : float3(saturate(t - 1.0), cut ? 1.0 : 0.0, cf);
        History[id] = hstore(id, res, stab);
#if ANTI_SHIMMER
        StabOut[id] = stab2;
#else
        StabOut[id] = stab2.x;
#endif
        Output[id] = float4(v, 1.0);
        return;
    }
    // the fused sharpening (fusedSharpen > 0): the output, not the history - the blend's detail (the history's over
    // its low frequencies, the new frame's narrow estimate over its smooth one, by the frame's share) added to the luma
    // by sharpen.hlsl's strength (at rest by the sharpness and the stability, moving 0.1 x sharpness), within the
    // samples' luma range and a quarter beyond moving; not on very bright pixels (the decoding blows a little up)
    float3 shown = res;
    if (fusedSharpen > 0.0) {
        float sh = saturate(sharpness);
        float boost = 1.0 + 0.3 * saturate((ratio - 1.5) / 1.5) + 0.3 * saturate((2160.0 - os.y) / 1080.0);
        float kr = sh < 0.6 ? 0.25 * (sh - 0.6) : min(0.125 * boost, 0.2) * (sh - 0.6) / 0.4;
        float km = 0.1 * sh * (1.0 + 1.25 * hr);
        float mv = saturate(mlen * 0.5);
        float kk = min(lerp(kr > 0.0 ? kr * (0.5 + 0.5 * stab) : kr, km, mv), 0.2);
        // (as CAS: by the room the samples' luma range leaves before black or white over its peak, square-rooted - a
        // dark pixel by a bright light hardly lifted: at sharpness 1 such pixels were pushed up to the light's luma, its
        // decoding a flash - the harness' glints at 1.5x, sparkle 14.7)
        if (kk > 0.0) kk *= sqrt(saturate(min((float)ymn.x, 1.0 - (float)ymx.x) / max((float)ymx.x, 1e-4)));
        float g = fusedSharpen * (0.8 - 0.5 * hr) * 4.0 * kk / (1.0 - 4.0 * kk);  // (0.8 up to 2x, 0.3 at 3x: the pass's sharpness)
        float yb = 0.25 * res.r + 0.5 * res.g + 0.25 * res.b;
        float mrg = 0.25 * (1.0 - hr) * (ymx.x - ymn.x) * mv;
        float yt = clamp(yb + g * lerp(dhis, dcur, saturate(a)), min(yb, ymn.x - mrg), max(yb, ymx.x + mrg));
        shown = res + (yt - yb) * (1.0 - smoothstep(0.8, 0.9, max(res.r, max(res.g, res.b))));
    }
    put(id, res, stab2, e, shown);
}
)DITTO_HLSL";

inline constexpr char kDittoSrSharpenHlsl[] =
R"DITTO_HLSL(// DittoSR's sharpening (output size): a contrast-adaptive sharpen of the history just written - in its perceptual
// domain - into the game's output. Each channel: the centre against its 4 neighbours, by as much as the neighbourhood
// leaves room before black or white (the room to the clip over the peak, square-rooted, as AMD's CAS): flat areas and
// strong edges are left almost alone, fine detail gains contrast without halos. The scale: at rest below 0.6 a soft
// blur, 0.25 x (sharpness - 0.6) (the reconstruction alone looked oversharpened: 0 soft, 0.6 as it is); above it a
// sharpening up to 0.125 at 1, more at higher ratios and lower output resolutions (below), x 0.5 - 1 by the stability
// level (a pixel just cut still holds the jittered samples' noise it would amplify); moving - from 2 output pixels a
// frame - 0.1 x sharpness: the wider reconstruction there softens the image (0.2 doubled the shimmer of an uneven pan).
// Above 2x the moving term grows with the ratio (x 2.25 at 3x): a moving object's detail is softer there - at 3x it was
// 12 % below 2x's against the reference, now level.
//   RCAS (sharpenMode 1, AMD FSR 1's robust CAS) in place of CAS: one weight for the 3 channels - the most the 4
// neighbours allow before the result leaves [0, 1], at most 0.1875 (no square root, no colour shifts) - x k / 0.2, the
// same scale; half of it where the centre stands out of its neighbours as noise does; the result held within the 5
// pixels' range (edges steeper, no overshoot: a glint or a thin line not pushed further out). Below 0.6 the same soft
// blur. Harness, sharpness 1 against CAS: the still image 33.4 -> 36.0 dB at 1.5x, 30.7 -> 33.0 at 3x, its shimmer
// 4.7 -> 2.8 and 3.4 -> 2.3, the glints' sparkle gone; a 1.5x pan 34.5 -> 35.4 dB, its shimmer 4.8 -> 4.1 (at 3x
// 3.4 -> 3.6, sharper); at sharpness 0.6 the moving tiles -0.3 dB at 1.5x and 2x (the separate pass).
//   The comparison (splitX > 0): the game's own upscaler wrote the output first; this pass writes the left of splitX
// alone, a line between.
// t0 = the history (u0 of the upscale), t1 = the convert pass's (motion), t7 = the stability levels, u1 = the game's
// output.

Texture2D<float4> History : register(t0);
Texture2D<float4> MotionDepthClip : register(t1);
Texture2D<float> Stab : register(t7);
VKFMT(OUTFMT) RWTexture2D<float4> Output : register(u1);

[numthreads(8, 8, 1)]
void main(uint2 id : SV_DispatchThreadID) {
    if (any(id >= (uint2)os)) return;
    if (splitX > 0.0 && float(id.x) >= splitX) {
        if (float(id.x) < splitX + 2.0) Output[id] = float4(dec((float3)0.85, encExposure()), 1.0);
        return;
    }
    float e = encExposure();
    int2 p = int2(id), m = int2(os) - 1;
    float4 c4 = History.Load(int3(p, 0));
    c4.a = Stab.Load(int3(p, 0));
    float3 c = c4.rgb;
    float2 uv = (float2(id) + 0.5) * osRcp;
    float mlen = length(0.5 * MotionDepthClip.SampleLevel(linearClamp, uv, 0.0).xy * os);
    // (above 0.6 at rest, up to 0.125 - CAS's weakest - at 1, x up to 1.6 from 1.5x to 3x and from a 2160 to a 1080
    // line output: there each output pixel covers more of the scene and the reconstruction's softness shows more; 0.2
    // at most - CAS's strongest)
    float sh = saturate(sharpness);
    float boost = 1.0 + 0.3 * saturate((ratio - 1.5) / 1.5) + 0.3 * saturate((2160.0 - os.y) / 1080.0);
    float kr = sh < 0.6 ? 0.25 * (sh - 0.6) : min(0.125 * boost, 0.2) * (sh - 0.6) / 0.4;
    float km = 0.1 * sh * (1.0 + 1.25 * saturate(ratio - 2.0));
    float mv = saturate(mlen * 0.5);
    float k = min(lerp(kr > 0.0 ? kr * (0.5 + 0.5 * c4.a) : kr, km, mv), 0.2);  // (0.2: CAS's strongest)
    if (sharpenMode > 1.5) k = 0.0;  // (off: the comparison's left half as reconstructed)
    // (the filter at hf precision - half in the FP16 variant)
    hf3 ch = (hf3)c;
    hf3 n = (hf3)History.Load(int3(clamp(p + int2(0, -1), int2(0, 0), m), 0)).rgb;
    hf3 s = (hf3)History.Load(int3(clamp(p + int2(0, 1), int2(0, 0), m), 0)).rgb;
    hf3 w = (hf3)History.Load(int3(clamp(p + int2(-1, 0), int2(0, 0), m), 0)).rgb;
    hf3 ea = (hf3)History.Load(int3(clamp(p + int2(1, 0), int2(0, 0), m), 0)).rgb;
    hf3 mn4 = min(min(n, s), min(w, ea)), mx4 = max(max(n, s), max(w, ea));
    hf3 mn = min(ch, mn4), mx = max(ch, mx4);
    hf3 wgt;
    if (k < 0.0) wgt = (hf3)(hf)(-k);
    else if (sharpenMode > 0.5) {
        hf3 hmin = mn4 / ((hf)4.0 * max(mx4, (hf)1e-3));
        hf3 hmax = ((hf)1.0 - mx4) / min((hf)4.0 * mn4 - (hf)4.0, (hf)-1e-3);
        hf3 lb = max(-hmin, hmax);
        hf lobe = max((hf)-0.1875, min(max(lb.x, max(lb.y, lb.z)), (hf)0.0)) * (hf)(k * 5.0);
        hf3 lk = hf3(0.25, 0.5, 0.25);
        hf lc = dot(ch, lk), ln = dot(n, lk), ls = dot(s, lk), lw = dot(w, lk), le = dot(ea, lk);
        hf lmn = min(lc, min(min(ln, ls), min(lw, le))), lmx = max(lc, max(max(ln, ls), max(lw, le)));
        hf nz = saturate(abs((hf)0.25 * (ln + ls + lw + le) - lc) / max(lmx - lmn, (hf)1e-3));
        wgt = (hf3)(lobe * ((hf)1.0 - (hf)0.5 * nz));
    } else wgt = -sqrt(saturate(min(mn, (hf)1.0 - mx) / max(mx, (hf)1e-4))) * (hf)k;
    hf3 r = saturate((ch + wgt * (n + s + w + ea)) / ((hf)1.0 + (hf)4.0 * wgt));
    // (moving, within its neighbourhood's range: a pixel the reconstruction left a little brighter or darker than its
    // neighbours - the new frame's jittered samples, more of them above 2x - is not pushed further out, a sparkle that
    // moves with the image; detail between its neighbours still gains contrast. A quarter of the range beyond it up to
    // 2x - its moving sharpness as before - none at 3x: there, at sharpness 1, the shimmer of a pan 7.9 -> 3.3)
    hf3 mrg = (hf)(0.25 * (1.0 - saturate(ratio - 2.0))) * (mx - mn);
    r = lerp(r, clamp(r, mn - mrg, mx + mrg), (hf)mv);
    if (sharpenMode > 0.5) r = clamp(r, mn, mx);  // (RCAS: within the 5 pixels' range at every speed - no halo)
    float3 o = dec((float3)r, e);
    float3 ic;
    if (indicator > 0.5 && indicatorAt(id, e, ic)) o = ic;
    Output[id] = float4(o, 1.0);
}
)DITTO_HLSL";

} // namespace edpe
