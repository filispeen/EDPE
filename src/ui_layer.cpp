#include "ui_layer.h"
#include "config.h"
#include "transient_surface_pool.h"
#include "edhm_hud_compat.h"
#include "context_census.h"
#include "guarded_call.h"
#include "log.h"
#include "dxbc_fanout.h"
#include "renderdoc_support.h"
#include "shader_probe.h"
#include "tonemap_dither.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include "d3d_compile_flags.h"
#include <d3dcompiler.h>
#include "shader_cache.h"
#include <vector>

namespace edpe {

namespace {

edpe::FaultBudget g_uiLayerFaultBudget("ui_layer", 4u);

void logUiLayerFault(const char* site, const edpe::FaultLocation& loc, bool nowTripped) {
    wchar_t msg[256]{};
    edpe::formatFaultBudgetMessage(
        msg, 256u, site, loc,
        g_uiLayerFaultBudget.faultCount(), g_uiLayerFaultBudget.maxFaults(), nowTripped);
    EdpeLog(msg);
}

} // namespace

uint32_t UiLayer::faultCountForTests() noexcept {
    return g_uiLayerFaultBudget.faultCount();
}

bool UiLayer::isFaultBudgetTrippedForTests() noexcept {
    return g_uiLayerFaultBudget.isTripped();
}

void UiLayer::resetFaultBudgetForTests() noexcept {
    g_uiLayerFaultBudget.reset();
}

namespace {

inline constexpr char kUiLayerCompositeCsHlsl[] = R"hlsl(
Texture2D<float4>   tWorld      : register(t0); // Апскейлений 3D світ (після DLSS/FSR/TAA)
Texture2D<float4>   tUi         : register(t1); // Тонемаплений колір UI (LdrLayer.rgb = T(H))
Texture2D<float4>   tMult       : register(t2); // Шар мультиплікативного затемнення (vignette / drop shadow)
Texture2D<float4>   tHdrUi      : register(t3); // Лінійний HDR-шар UI (RGB = емісія, A = Transmittance T = prod(1 - alpha))
Texture2D<float4>   tVisorLdr   : register(t4); // Тонемаплена сцена + наекранний шолом (для дельта-композиту)
Texture2D<float4>   tCleanLdr   : register(t5); // Тонемаплена сцена без шолома
Texture2D<float4>   tWeaponsLdr : register(t6); // Тонемаплений адитивний шар спалахів зброї та щитів
SamplerState        sLinear     : register(s0);
RWTexture2D<float4> uOut        : register(u0); // Вихідний буфер

cbuffer CompositeParams : register(b0) {
    uint2  outputSize;
    uint   hasMultiply;
    uint   debugView;
    uint   hasVisorDelta;
    float  bgBrightness;
    float  bgGamma;
    float  uiBrightness;
    float  uiGamma;
    float  bgAttenGamma;
    float  sharpenStrength;
    uint   skipBlackFloor;
    float  ditherScale;
    uint   ditherFrame;
    uint   ditherIsSrgb;
    uint   hasHdrUi;
    uint   hasWeaponsLayer;
    uint3  padWeapons;
    uint2  dirtyOrigin;
    uint2  dirtyLimit;
};

float3 ditherLinearToSrgb(float3 c) {
    float3 x = saturate(c);
    float3 lo = x * 12.92;
    float3 hi = 1.055 * pow(max(x, 1e-12), 1.0 / 2.4) - 0.055;
    return (x <= 0.0031308) ? lo : hi;
}

float3 ditherSrgbToLinear(float3 c) {
    float3 x = saturate(c);
    float3 lo = x / 12.92;
    float3 hi = pow(max((x + 0.055) / 1.055, 0.0), 2.4);
    return (x <= 0.04045) ? lo : hi;
}

float3 applyOutputDither(float3 rgb, float2 pos) {
    float3 saturated = saturate(rgb);
    if (ditherScale <= 0.0) {
        return saturated;
    }
    float2 dp = pos + 5.588238 * float(ditherFrame & 63u);
    float u = frac(52.9829189 * frac(dot(dp, float2(0.06711056, 0.00583715))));
    float tpdf = (u < 0.5)
        ? (sqrt(max(2.0 * u, 0.0)) - 1.0)
        : (1.0 - sqrt(max(2.0 * (1.0 - u), 0.0)));
    if (ditherIsSrgb != 0u) {
        float3 encoded = ditherLinearToSrgb(saturated);
        float3 mask = step(1e-6, encoded);
        return ditherSrgbToLinear(saturate(encoded + tpdf * ditherScale * mask));
    }
    float3 mask = step(1e-6, saturated);
    return saturate(saturated + tpdf * ditherScale * mask);
}

bool checkBlackFloorCorner(int2 coord, inout float3 blackFloor) {
    int3 cp = int3(coord, 0);
    float4 hc = tHdrUi.Load(cp);
    float4 uc = tUi.Load(cp);
    if (hc.a >= 0.999 && all(hc.rgb <= 1e-5) && all(uc.rgb < 0.08)) {
        blackFloor = uc.rgb;
        return true;
    }
    return false;
}

float3 sampleUiBlackFloor() {
    if (skipBlackFloor != 0) return float3(0.0, 0.0, 0.0);
    int2 maxCoord = max(int2(outputSize) - int2(1, 1), int2(0, 0));
    float3 blackFloor = float3(0.0, 0.0, 0.0);
    if (checkBlackFloorCorner(int2(0, 0), blackFloor)) return blackFloor;
    if (checkBlackFloorCorner(int2(maxCoord.x, 0), blackFloor)) return blackFloor;
    if (checkBlackFloorCorner(int2(0, maxCoord.y), blackFloor)) return blackFloor;
    checkBlackFloorCorner(int2(maxCoord.x, maxCoord.y), blackFloor);
    return blackFloor;
}

#ifndef EDPE_NO_LDS
groupshared float4 gsUiWorld[340];
groupshared float3 gsUiBlackFloor;
#endif

float4 loadWorldSharpenedLds(int2 p, int2 gtid) {
    if (sharpenStrength <= 1e-4) {
        return tWorld.Load(int3(p, 0));
    }
#ifndef EDPE_NO_LDS
    int lx = gtid.x + 1;
    int ly = gtid.y + 1;
    float4 center = gsUiWorld[ly * 34 + lx];
    float3 a = gsUiWorld[(ly - 1) * 34 + (lx - 1)].rgb;
    float3 b = gsUiWorld[(ly - 1) * 34 +  lx     ].rgb;
    float3 c = gsUiWorld[(ly - 1) * 34 + (lx + 1)].rgb;
    float3 d = gsUiWorld[ ly      * 34 + (lx - 1)].rgb;
    float3 e = center.rgb;
    float3 f = gsUiWorld[ ly      * 34 + (lx + 1)].rgb;
    float3 g = gsUiWorld[(ly + 1) * 34 + (lx - 1)].rgb;
    float3 h = gsUiWorld[(ly + 1) * 34 +  lx     ].rgb;
    float3 k = gsUiWorld[(ly + 1) * 34 + (lx + 1)].rgb;
#else
    int2 hi = max(int2(outputSize) - int2(1, 1), int2(0, 0));
    float4 center = tWorld.Load(int3(clamp(p, int2(0, 0), hi), 0));
    float3 a = saturate(tWorld.Load(int3(clamp(p + int2(-1, -1), int2(0, 0), hi), 0)).rgb);
    float3 b = saturate(tWorld.Load(int3(clamp(p + int2( 0, -1), int2(0, 0), hi), 0)).rgb);
    float3 c = saturate(tWorld.Load(int3(clamp(p + int2( 1, -1), int2(0, 0), hi), 0)).rgb);
    float3 d = saturate(tWorld.Load(int3(clamp(p + int2(-1,  0), int2(0, 0), hi), 0)).rgb);
    float3 e = saturate(center.rgb);
    float3 f = saturate(tWorld.Load(int3(clamp(p + int2( 1,  0), int2(0, 0), hi), 0)).rgb);
    float3 g = saturate(tWorld.Load(int3(clamp(p + int2(-1,  1), int2(0, 0), hi), 0)).rgb);
    float3 h = saturate(tWorld.Load(int3(clamp(p + int2( 0,  1), int2(0, 0), hi), 0)).rgb);
    float3 k = saturate(tWorld.Load(int3(clamp(p + int2( 1,  1), int2(0, 0), hi), 0)).rgb);
#endif

    float3 mn = min(min(min(d, e), min(f, b)), h);
    float3 mn2 = min(min(a, c), min(g, k));
    mn += min(mn, mn2);

    float3 mx = max(max(max(d, e), max(f, b)), h);
    float3 mx2 = max(max(a, c), max(g, k));
    mx += max(mx, mx2);

    float3 amp = sqrt(saturate(min(mn, 2.0 - mx) / max(mx, 1e-4)));
    float3 w = amp * (-0.2 * saturate(sharpenStrength));
    float3 rcpW = 1.0 / (1.0 + 4.0 * w);
    float3 res = saturate(max(((b + d + f + h) * w + e) * rcpW, 0.0));
    return float4(res, center.a);
}

[numthreads(32, 8, 1)]
void cs_main(uint3 id : SV_DispatchThreadID, uint3 gtid : SV_GroupThreadID, uint3 gid : SV_GroupID, uint gi : SV_GroupIndex) {
    bool hasDirtyRect = (dirtyLimit.x > dirtyOrigin.x && dirtyLimit.y > dirtyOrigin.y);
    uint2 rectOrigin = hasDirtyRect ? min(dirtyOrigin, outputSize) : uint2(0u, 0u);
    uint2 rectLimit  = hasDirtyRect ? min(dirtyLimit, outputSize) : outputSize;
#ifndef EDPE_NO_LDS
    if (gi == 0u) {
        gsUiBlackFloor = sampleUiBlackFloor();
    }
    if (sharpenStrength > 1e-4 && debugView == 0) {
        int2 hi = max(int2(outputSize) - int2(1, 1), int2(0, 0));
        int2 tileOrigin = int2(rectOrigin.x + gid.x * 32u, rectOrigin.y + gid.y * 8u) - int2(1, 1);
        // Explicit 2-step LDS load avoids [unroll] on runtime SV_GroupIndex bounds (Issue #33).
        {
            int2 lp0 = clamp(tileOrigin + int2(gi % 34u, gi / 34u), int2(0, 0), hi);
            float4 s0 = tWorld.Load(int3(lp0, 0));
            gsUiWorld[gi] = float4(saturate(s0.rgb), s0.a);
            uint li1 = gi + 256u;
            if (li1 < 340u) {
                int2 lp1 = clamp(tileOrigin + int2(li1 % 34u, li1 / 34u), int2(0, 0), hi);
                float4 s1 = tWorld.Load(int3(lp1, 0));
                gsUiWorld[li1] = float4(saturate(s1.rgb), s1.a);
            }
        }
    }
    GroupMemoryBarrierWithGroupSync();
#endif

    uint2 px = rectOrigin + id.xy;
    if (px.x >= rectLimit.x || px.y >= rectLimit.y) return;
    int3 p = int3(px, 0);

    // Fast path for visor-only frames (no HDR HUD draws and no multiply layer): skip tHdrUi.Load.
    if (debugView == 0 && hasHdrUi == 0 && hasMultiply == 0) {
        float4 worldOnly = loadWorldSharpenedLds(p.xy, int2(gtid.xy));
        if (hasWeaponsLayer != 0u) {
            worldOnly.rgb = saturate(worldOnly.rgb + tWeaponsLdr.Load(p).rgb);
        }
        if (hasVisorDelta == 2u) {
            worldOnly.rgb = saturate(worldOnly.rgb + (tVisorLdr.Load(p).rgb - tCleanLdr.Load(p).rgb));
        } else if (hasVisorDelta != 0u) {
            float2 uv = (float2(p.xy) + 0.5) / float2(outputSize);
            worldOnly.rgb = saturate(worldOnly.rgb + (tVisorLdr.SampleLevel(sLinear, uv, 0).rgb - tCleanLdr.SampleLevel(sLinear, uv, 0).rgb));
        }
        uOut[px] = float4(applyOutputDither(worldOnly.rgb, float2(px) + 0.5), worldOnly.a);
        return;
    }

    float4 hdrUi = tHdrUi.Load(p);
    float transmittance = saturate(hdrUi.a);
    float3 mult = (hasMultiply != 0) ? tMult.Load(p).rgb : float3(1.0, 1.0, 1.0);

    float3 visorDelta = float3(0.0, 0.0, 0.0);
    if (debugView == 0 && hasVisorDelta == 2u) {
        visorDelta = tVisorLdr.Load(p).rgb - tCleanLdr.Load(p).rgb;
    } else if (debugView == 0 && hasVisorDelta != 0u) {
        float2 uv = (float2(p.xy) + 0.5) / float2(outputSize);
        visorDelta = tVisorLdr.SampleLevel(sLinear, uv, 0).rgb - tCleanLdr.SampleLevel(sLinear, uv, 0).rgb;
    }

    // Якщо піксель не містить ні емісійного UI, ні напівпрозорої підкладки (transmittance == 1),
    // повертаємо піксель 3D-світу (плюс дельта шолома, якщо активна) без читання tUi:
    if (debugView == 0 && all(hdrUi.rgb <= 1e-5) && transmittance >= 0.999 && all(mult >= 0.999)) {
        float4 worldOnly = loadWorldSharpenedLds(p.xy, int2(gtid.xy));
        if (hasWeaponsLayer != 0u) {
            worldOnly.rgb = saturate(worldOnly.rgb + tWeaponsLdr.Load(p).rgb);
        }
        if (hasVisorDelta != 0u) {
            worldOnly.rgb = saturate(worldOnly.rgb + visorDelta);
        }
        uOut[px] = float4(applyOutputDither(worldOnly.rgb, float2(px) + 0.5), worldOnly.a);
        return;
    }

    float4 ui = tUi.Load(p);
#ifndef EDPE_NO_LDS
    float3 blackFloor = gsUiBlackFloor;
#else
    float3 blackFloor = sampleUiBlackFloor();
#endif
    float3 uiRaw = max(ui.rgb - blackFloor * transmittance, 0.0);

    float effUiBrightness = (uiBrightness > 0.0) ? uiBrightness : 1.0;
    float effUiGamma      = (uiGamma > 0.0) ? uiGamma : 1.0;
    float effBgBrightness = (bgBrightness > 0.0) ? bgBrightness : 1.0;
    float effBgGamma      = (bgGamma > 0.0) ? bgGamma : 1.0;
    float g               = (bgAttenGamma > 0.0) ? max(bgAttenGamma, 0.1) : 2.2;

    float3 uiPos = max(uiRaw, 0.0);
    float3 uiPart = (abs(effUiGamma - 1.0) > 1e-4)
        ? pow(uiPos, max(effUiGamma, 0.1)) * effUiBrightness
        : uiPos * effUiBrightness;

    if (debugView != 0) {
        // Режим діагностики: UI поверх темно-синього фону
        float3 dbg = uiPart + float3(0.0, 0.05, 0.2) * (1.0 - transmittance);
        uOut[px] = float4(saturate(dbg), 1.0);
        return;
    }

    float4 world = loadWorldSharpenedLds(p.xy, int2(gtid.xy));
    if (hasWeaponsLayer != 0u) {
        world.rgb = saturate(world.rgb + tWeaponsLdr.Load(p).rgb);
    }
    float3 cleanMult = all(mult >= 0.999) ? float3(1.0, 1.0, 1.0) : mult;
    float3 atten = transmittance * cleanMult;
    float  minAtten = min(atten.r, min(atten.g, atten.b));
    float  backdropWeight = (minAtten < 0.999) ? saturate((1.0 - minAtten) * 4.0) : 0.0;

    float3 worldAndBackdropLin;
    if (abs(g - 2.2) <= 1e-4 && abs(effBgGamma - 1.0) <= 1e-4) {
        float3 attenWorldLin = pow(max(world.rgb, 0.0), 2.2) * atten;
        if (backdropWeight > 1e-4 && abs(effBgBrightness - 1.0) > 1e-4) {
            float bgScale = lerp(1.0, effBgBrightness, backdropWeight);
            worldAndBackdropLin = attenWorldLin * pow(max(bgScale, 0.0), 2.2);
        } else {
            worldAndBackdropLin = attenWorldLin;
        }
    } else {
        float3 attenWorld = all(atten >= 0.999)
            ? world.rgb
            : pow(max(pow(max(world.rgb, 0.0), g) * atten, 0.0), 1.0 / g);
        float3 worldAndBackdrop = attenWorld;
        if (backdropWeight > 1e-4) {
            float3 backdropPos = max(attenWorld, 0.0);
            float3 backdropBase = (abs(effBgGamma - 1.0) > 1e-4)
                ? pow(backdropPos, max(effBgGamma, 0.1))
                : backdropPos;
            float3 backdropTuned = backdropBase * effBgBrightness;
            worldAndBackdrop = lerp(attenWorld, backdropTuned, backdropWeight);
        }
        worldAndBackdropLin = pow(max(worldAndBackdrop, 0.0), 2.2);
    }

    float3 uiLin = pow(max(uiPart, 0.0), 2.2);
    float3 hdrPos = max(hdrUi.rgb, 0.0);
    float  hPeak  = max(hdrPos.r, max(hdrPos.g, hdrPos.b));
    float  uPeak  = max(uiLin.r, max(uiLin.g, uiLin.b));
    if (hPeak > 1e-5 && uPeak > 1e-5) {
        float3 uiChromaLin = hdrPos * (uPeak / hPeak);
        float  uiRawPeak   = max(uiRaw.r, max(uiRaw.g, uiRaw.b));
        float  toeMix      = 1.0 - smoothstep(0.15, 0.32, uiRawPeak);
        uiLin = lerp(uiLin, uiChromaLin, toeMix);
    }
    float3 sumLin = uiLin + worldAndBackdropLin;
    float  sumPeak = max(sumLin.r, max(sumLin.g, sumLin.b));
    if (sumPeak > 1.0) {
        float excess = sumPeak - 1.0;
        sumLin = lerp(sumLin / sumPeak, float3(1.0, 1.0, 1.0), saturate(excess / (1.0 + excess)));
    }
    float3 finalSrgb = pow(max(sumLin, 0.0), 1.0 / 2.2);
    float3 finalRgb = finalSrgb + visorDelta * atten;
    uOut[px] = float4(applyOutputDither(finalRgb, float2(px) + 0.5), world.a);
}
)hlsl";

inline constexpr char kUiLayerCompositePsHlsl[] = R"hlsl(
Texture2D<float4> tWorld      : register(t0);
Texture2D<float4> tUi         : register(t1);
Texture2D<float4> tMult       : register(t2);
Texture2D<float4> tHdrUi      : register(t3);
Texture2D<float4> tVisorLdr   : register(t4);
Texture2D<float4> tCleanLdr   : register(t5);
Texture2D<float4> tWeaponsLdr : register(t6);
SamplerState      sLinear     : register(s0);

cbuffer CompositeParams : register(b0) {
    uint2  outputSize;
    uint   hasMultiply;
    uint   debugView;
    uint   hasVisorDelta;
    float  bgBrightness;
    float  bgGamma;
    float  uiBrightness;
    float  uiGamma;
    float  bgAttenGamma;
    float  sharpenStrength;
    uint   skipBlackFloor;
    float  ditherScale;
    uint   ditherFrame;
    uint   ditherIsSrgb;
    uint   hasHdrUi;
    uint   hasWeaponsLayer;
    uint3  padWeapons;
    uint2  dirtyOrigin;
    uint2  dirtyLimit;
};

float3 ditherLinearToSrgb(float3 c) {
    float3 x = saturate(c);
    float3 lo = x * 12.92;
    float3 hi = 1.055 * pow(max(x, 1e-12), 1.0 / 2.4) - 0.055;
    return (x <= 0.0031308) ? lo : hi;
}

float3 ditherSrgbToLinear(float3 c) {
    float3 x = saturate(c);
    float3 lo = x / 12.92;
    float3 hi = pow(max((x + 0.055) / 1.055, 0.0), 2.4);
    return (x <= 0.04045) ? lo : hi;
}

float3 applyOutputDither(float3 rgb, float2 pos) {
    float3 saturated = saturate(rgb);
    if (ditherScale <= 0.0) {
        return saturated;
    }
    float2 dp = pos + 5.588238 * float(ditherFrame & 63u);
    float u = frac(52.9829189 * frac(dot(dp, float2(0.06711056, 0.00583715))));
    float tpdf = (u < 0.5)
        ? (sqrt(max(2.0 * u, 0.0)) - 1.0)
        : (1.0 - sqrt(max(2.0 * (1.0 - u), 0.0)));
    if (ditherIsSrgb != 0u) {
        float3 encoded = ditherLinearToSrgb(saturated);
        float3 mask = step(1e-6, encoded);
        return ditherSrgbToLinear(saturate(encoded + tpdf * ditherScale * mask));
    }
    float3 mask = step(1e-6, saturated);
    return saturate(saturated + tpdf * ditherScale * mask);
}

bool checkBlackFloorCorner(int2 coord, inout float3 blackFloor) {
    int3 cp = int3(coord, 0);
    float4 hc = tHdrUi.Load(cp);
    float4 uc = tUi.Load(cp);
    if (hc.a >= 0.999 && all(hc.rgb <= 1e-5) && all(uc.rgb < 0.08)) {
        blackFloor = uc.rgb;
        return true;
    }
    return false;
}

float3 sampleUiBlackFloor() {
    if (skipBlackFloor != 0) return float3(0.0, 0.0, 0.0);
    int2 maxCoord = max(int2(outputSize) - int2(1, 1), int2(0, 0));
    float3 blackFloor = float3(0.0, 0.0, 0.0);
    if (checkBlackFloorCorner(int2(0, 0), blackFloor)) return blackFloor;
    if (checkBlackFloorCorner(int2(maxCoord.x, 0), blackFloor)) return blackFloor;
    if (checkBlackFloorCorner(int2(0, maxCoord.y), blackFloor)) return blackFloor;
    checkBlackFloorCorner(int2(maxCoord.x, maxCoord.y), blackFloor);
    return blackFloor;
}

struct VSOut {
    float4 pos : SV_Position;
};

VSOut vs_main(uint id : SV_VertexID) {
    VSOut o;
    float2 uv = float2((id << 1) & 2, id & 2);
    o.pos = float4(uv * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
    return o;
}

float4 loadWorldSharpened(int2 p) {
    if (sharpenStrength <= 1e-4) {
        return tWorld.Load(int3(p, 0));
    }
    int2 hi = max(int2(outputSize) - int2(1, 1), int2(0, 0));
    float4 center = tWorld.Load(int3(clamp(p, int2(0, 0), hi), 0));
    float3 a = saturate(tWorld.Load(int3(clamp(p + int2(-1, -1), int2(0, 0), hi), 0)).rgb);
    float3 b = saturate(tWorld.Load(int3(clamp(p + int2( 0, -1), int2(0, 0), hi), 0)).rgb);
    float3 c = saturate(tWorld.Load(int3(clamp(p + int2( 1, -1), int2(0, 0), hi), 0)).rgb);
    float3 d = saturate(tWorld.Load(int3(clamp(p + int2(-1,  0), int2(0, 0), hi), 0)).rgb);
    float3 e = saturate(center.rgb);
    float3 f = saturate(tWorld.Load(int3(clamp(p + int2( 1,  0), int2(0, 0), hi), 0)).rgb);
    float3 g = saturate(tWorld.Load(int3(clamp(p + int2(-1,  1), int2(0, 0), hi), 0)).rgb);
    float3 h = saturate(tWorld.Load(int3(clamp(p + int2( 0,  1), int2(0, 0), hi), 0)).rgb);
    float3 k = saturate(tWorld.Load(int3(clamp(p + int2( 1,  1), int2(0, 0), hi), 0)).rgb);

    float3 mn = min(min(min(d, e), min(f, b)), h);
    float3 mn2 = min(min(a, c), min(g, k));
    mn += min(mn, mn2);

    float3 mx = max(max(max(d, e), max(f, b)), h);
    float3 mx2 = max(max(a, c), max(g, k));
    mx += max(mx, mx2);

    float3 amp = sqrt(saturate(min(mn, 2.0 - mx) / max(mx, 1e-4)));
    float3 w = amp * (-0.2 * saturate(sharpenStrength));
    float3 rcpW = 1.0 / (1.0 + 4.0 * w);
    float3 res = saturate(max(((b + d + f + h) * w + e) * rcpW, 0.0));
    return float4(res, center.a);
}

float4 ps_main(VSOut pin) : SV_Target {
    int3 p = int3(pin.pos.xy, 0);

    // Fast path for visor-only frames (no HDR HUD draws and no multiply layer): skip tHdrUi.Load.
    if (debugView == 0 && hasHdrUi == 0 && hasMultiply == 0) {
        float4 worldOnly = loadWorldSharpened(p.xy);
        if (hasWeaponsLayer != 0u) {
            worldOnly.rgb = saturate(worldOnly.rgb + tWeaponsLdr.Load(p).rgb);
        }
        if (hasVisorDelta == 2u) {
            worldOnly.rgb = saturate(worldOnly.rgb + (tVisorLdr.Load(p).rgb - tCleanLdr.Load(p).rgb));
        } else if (hasVisorDelta != 0u) {
            float2 uv = (float2(p.xy) + 0.5) / float2(outputSize);
            worldOnly.rgb = saturate(worldOnly.rgb + (tVisorLdr.SampleLevel(sLinear, uv, 0).rgb - tCleanLdr.SampleLevel(sLinear, uv, 0).rgb));
        }
        return float4(applyOutputDither(worldOnly.rgb, pin.pos.xy), worldOnly.a);
    }

    float4 hdrUi = tHdrUi.Load(p);
    float transmittance = saturate(hdrUi.a);
    float3 mult = (hasMultiply != 0) ? tMult.Load(p).rgb : float3(1.0, 1.0, 1.0);

    float3 visorDelta = float3(0.0, 0.0, 0.0);
    if (debugView == 0 && hasVisorDelta == 2u) {
        visorDelta = tVisorLdr.Load(p).rgb - tCleanLdr.Load(p).rgb;
    } else if (debugView == 0 && hasVisorDelta != 0u) {
        float2 uv = (float2(p.xy) + 0.5) / float2(outputSize);
        visorDelta = tVisorLdr.SampleLevel(sLinear, uv, 0).rgb - tCleanLdr.SampleLevel(sLinear, uv, 0).rgb;
    }

    if (debugView == 0 && all(hdrUi.rgb <= 1e-5) && transmittance >= 0.999 && all(mult >= 0.999)) {
        float4 worldOnly = loadWorldSharpened(p.xy);
        if (hasWeaponsLayer != 0u) {
            worldOnly.rgb = saturate(worldOnly.rgb + tWeaponsLdr.Load(p).rgb);
        }
        if (hasVisorDelta != 0u) {
            worldOnly.rgb = saturate(worldOnly.rgb + visorDelta);
        }
        return float4(applyOutputDither(worldOnly.rgb, pin.pos.xy), worldOnly.a);
    }

    float4 ui = tUi.Load(p);
    float3 blackFloor = sampleUiBlackFloor();
    float3 uiRaw = max(ui.rgb - blackFloor * transmittance, 0.0);

    float effUiBrightness = (uiBrightness > 0.0) ? uiBrightness : 1.0;
    float effUiGamma      = (uiGamma > 0.0) ? uiGamma : 1.0;
    float effBgBrightness = (bgBrightness > 0.0) ? bgBrightness : 1.0;
    float effBgGamma      = (bgGamma > 0.0) ? bgGamma : 1.0;
    float g               = (bgAttenGamma > 0.0) ? max(bgAttenGamma, 0.1) : 2.2;

    float3 uiPos = max(uiRaw, 0.0);
    float3 uiPart = (abs(effUiGamma - 1.0) > 1e-4)
        ? pow(uiPos, max(effUiGamma, 0.1)) * effUiBrightness
        : uiPos * effUiBrightness;

    if (debugView != 0) {
        float3 dbg = uiPart + float3(0.0, 0.05, 0.2) * (1.0 - transmittance);
        return float4(saturate(dbg), 1.0);
    }

    float4 world = loadWorldSharpened(p.xy);
    if (hasWeaponsLayer != 0u) {
        world.rgb = saturate(world.rgb + tWeaponsLdr.Load(p).rgb);
    }
    float3 cleanMult = all(mult >= 0.999) ? float3(1.0, 1.0, 1.0) : mult;
    float3 atten = transmittance * cleanMult;
    float  minAtten = min(atten.r, min(atten.g, atten.b));
    float  backdropWeight = (minAtten < 0.999) ? saturate((1.0 - minAtten) * 4.0) : 0.0;

    float3 worldAndBackdropLin;
    if (abs(g - 2.2) <= 1e-4 && abs(effBgGamma - 1.0) <= 1e-4) {
        float3 attenWorldLin = pow(max(world.rgb, 0.0), 2.2) * atten;
        if (backdropWeight > 1e-4 && abs(effBgBrightness - 1.0) > 1e-4) {
            float bgScale = lerp(1.0, effBgBrightness, backdropWeight);
            worldAndBackdropLin = attenWorldLin * pow(max(bgScale, 0.0), 2.2);
        } else {
            worldAndBackdropLin = attenWorldLin;
        }
    } else {
        float3 attenWorld = all(atten >= 0.999)
            ? world.rgb
            : pow(max(pow(max(world.rgb, 0.0), g) * atten, 0.0), 1.0 / g);
        float3 worldAndBackdrop = attenWorld;
        if (backdropWeight > 1e-4) {
            float3 backdropPos = max(attenWorld, 0.0);
            float3 backdropBase = (abs(effBgGamma - 1.0) > 1e-4)
                ? pow(backdropPos, max(effBgGamma, 0.1))
                : backdropPos;
            float3 backdropTuned = backdropBase * effBgBrightness;
            worldAndBackdrop = lerp(attenWorld, backdropTuned, backdropWeight);
        }
        worldAndBackdropLin = pow(max(worldAndBackdrop, 0.0), 2.2);
    }

    float3 uiLin = pow(max(uiPart, 0.0), 2.2);
    float3 hdrPos = max(hdrUi.rgb, 0.0);
    float  hPeak  = max(hdrPos.r, max(hdrPos.g, hdrPos.b));
    float  uPeak  = max(uiLin.r, max(uiLin.g, uiLin.b));
    if (hPeak > 1e-5 && uPeak > 1e-5) {
        float3 uiChromaLin = hdrPos * (uPeak / hPeak);
        float  uiRawPeak   = max(uiRaw.r, max(uiRaw.g, uiRaw.b));
        float  toeMix      = 1.0 - smoothstep(0.15, 0.32, uiRawPeak);
        uiLin = lerp(uiLin, uiChromaLin, toeMix);
    }
    float3 sumLin = uiLin + worldAndBackdropLin;
    float  sumPeak = max(sumLin.r, max(sumLin.g, sumLin.b));
    if (sumPeak > 1.0) {
        float excess = sumPeak - 1.0;
        sumLin = lerp(sumLin / sumPeak, float3(1.0, 1.0, 1.0), saturate(excess / (1.0 + excess)));
    }
    float3 finalSrgb = pow(max(sumLin, 0.0), 1.0 / 2.2);
    float3 finalRgb = finalSrgb + visorDelta * atten;
    return float4(applyOutputDither(finalRgb, pin.pos.xy), world.a);
}
)hlsl";

inline constexpr char kSupercruiseBarsGsHlsl[] = R"hlsl(
cbuffer StripParams : register(b0) {
    float2 viewport;
    float  halfWidth;
    float  clipW;
};
struct Vertex {
    float4 colour : TEXCOORD1;
    float4 pos    : SV_Position;
};
static const int kPieces = 8;
[maxvertexcount(36)]
void gs_main(line Vertex v[2], inout TriangleStream<Vertex> stream) {
    float4 p0 = v[0].pos, p1 = v[1].pos;
    float4 c0 = v[0].colour, c1 = v[1].colour;
    const bool in0 = p0.w >= clipW;
    const bool in1 = p1.w >= clipW;
    if (!in0 && !in1) return;
    if (!in0) {
        const float t = (clipW - p0.w) / (p1.w - p0.w);
        p0 = lerp(p0, p1, t);
        c0 = lerp(c0, c1, t);
    } else if (!in1) {
        const float t = (clipW - p1.w) / (p0.w - p1.w);
        p1 = lerp(p1, p0, t);
        c1 = lerp(c1, c0, t);
    }
    const float2 pixelsPerNdc = 0.5 * viewport;
    const float2 n0 = p0.xy / p0.w;
    const float2 n1 = p1.xy / p1.w;
    const float2 d = (n1 - n0) * pixelsPerNdc;
    const float len = length(d);
    if (!(len > 0.001)) return;
    const float2 side = float2(-d.y, d.x) / len * halfWidth / pixelsPerNdc;
    float2 centre[kPieces + 1];
    float4 colour[kPieces + 1];
    [unroll] for (int j = 0; j <= kPieces; ++j) {
        const float u = (float)j / (float)kPieces;
        const float wa = (1.0 - u) / p0.w;
        const float wb = u / p1.w;
        centre[j] = lerp(n0, n1, u);
        colour[j] = (wa * c0 + wb * c1) / (wa + wb);
    }
    Vertex o;
    o.pos.zw = float2(0.0, 1.0);
    [unroll] for (int a = 0; a <= kPieces; ++a) {
        o.colour = float4(colour[a].rgb, 0.0); o.pos.xy = centre[a] - side; stream.Append(o);
        o.colour = colour[a];                  o.pos.xy = centre[a];        stream.Append(o);
    }
    stream.RestartStrip();
    [unroll] for (int b = 0; b <= kPieces; ++b) {
        o.colour = colour[b];                  o.pos.xy = centre[b];        stream.Append(o);
        o.colour = float4(colour[b].rgb, 0.0); o.pos.xy = centre[b] + side; stream.Append(o);
    }
}
)hlsl";

} // namespace

UiLayer& UiLayer::instance() {
    static UiLayer s_instance;
    return s_instance;
}

bool UiLayer::initialize(ID3D11Device* device) {
    if (!device) return false;
    if (device_.Get() == device && compositeCs_ && compositePs_ && coverageVs_ && constantBuffer_) {
        return true;
    }
    if (device_ && device_.Get() != device) {
        shutdown();
    }
    device_ = device;

    // Компіляція вбудованого обчислювального шейдера композитингу
    const UINT compileFlags = d3dCompileOptFlags();
    // vkd3d-shader 1.19 lacks indexed TGSM (groupshared) stores (E5017); disable LDS under Wine (Issue #33).
    const D3D_SHADER_MACRO wineMacros[] = {
        {"EDPE_NO_LDS", "1"},
        {nullptr, nullptr}
    };
    const D3D_SHADER_MACRO* csMacros = isWineShaderRuntime() ? wineMacros : nullptr;
    Microsoft::WRL::ComPtr<ID3DBlob> csBlob;
    if (FAILED(edpe::compileShaderCached(kUiLayerCompositeCsHlsl, sizeof(kUiLayerCompositeCsHlsl) - 1,
            nullptr, csMacros, nullptr, "cs_main", "cs_5_0", compileFlags, 0, &csBlob, nullptr)) ||
        FAILED(device_->CreateComputeShader(
            csBlob->GetBufferPointer(), csBlob->GetBufferSize(), nullptr, &compositeCs_))) {
        return false;
    }

    // Компіляція вершинного та піксельного шейдерів прямого RTV-композитингу
    Microsoft::WRL::ComPtr<ID3DBlob> compVsBlob, compPsBlob;
    if (FAILED(edpe::compileShaderCached(kUiLayerCompositePsHlsl, sizeof(kUiLayerCompositePsHlsl) - 1,
            nullptr, nullptr, nullptr, "vs_main", "vs_5_0", compileFlags, 0, &compVsBlob, nullptr)) ||
        FAILED(edpe::compileShaderCached(kUiLayerCompositePsHlsl, sizeof(kUiLayerCompositePsHlsl) - 1,
            nullptr, nullptr, nullptr, "ps_main", "ps_5_0", compileFlags, 0, &compPsBlob, nullptr)) ||
        FAILED(device_->CreateVertexShader(
            compVsBlob->GetBufferPointer(), compVsBlob->GetBufferSize(), nullptr, &coverageVs_)) ||
        FAILED(device_->CreatePixelShader(
            compPsBlob->GetBufferPointer(), compPsBlob->GetBufferSize(), nullptr, &compositePs_))) {
        return false;
    }

    // Компіляція Geometry Shader для смуг суперкруїзу (A47A3315 / 869FFF43)
    Microsoft::WRL::ComPtr<ID3DBlob> barsGsBlob;
    if (SUCCEEDED(edpe::compileShaderCached(kSupercruiseBarsGsHlsl, sizeof(kSupercruiseBarsGsHlsl) - 1,
            nullptr, nullptr, nullptr, "gs_main", "gs_5_0", compileFlags, 0, &barsGsBlob, nullptr))) {
        device_->CreateGeometryShader(
            barsGsBlob->GetBufferPointer(), barsGsBlob->GetBufferSize(), nullptr, &supercruiseBarsGs_);
    }
    {
        D3D11_BUFFER_DESC gsCbd{};
        gsCbd.ByteWidth = 16;
        gsCbd.Usage = D3D11_USAGE_DYNAMIC;
        gsCbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        gsCbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        device_->CreateBuffer(&gsCbd, nullptr, &supercruiseBarsCb_);

        D3D11_RASTERIZER_DESC rd{};
        rd.FillMode = D3D11_FILL_SOLID;
        rd.CullMode = D3D11_CULL_NONE;
        rd.DepthClipEnable = TRUE;
        rd.ScissorEnable = FALSE;
        device_->CreateRasterizerState(&rd, &barsRasterNoScissor_);
        rd.ScissorEnable = TRUE;
        device_->CreateRasterizerState(&rd, &barsRasterScissor_);
    }

    // Константний буфер для ремапінгу 3D-голограм (PS b13, 32 байти)
    {
        D3D11_BUFFER_DESC hbd{};
        hbd.ByteWidth = sizeof(HoloRemapParams);
        hbd.Usage = D3D11_USAGE_DYNAMIC;
        hbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        hbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        device_->CreateBuffer(&hbd, nullptr, &holoRemapCb_);
    }

    // Чорна 1x1 текстура для обнулення Bloom під час Tonemap Re-issue
    {
        D3D11_TEXTURE2D_DESC zDesc{};
        zDesc.Width = 1;
        zDesc.Height = 1;
        zDesc.MipLevels = 1;
        zDesc.ArraySize = 1;
        zDesc.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
        zDesc.SampleDesc.Count = 1;
        zDesc.Usage = D3D11_USAGE_IMMUTABLE;
        zDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        const uint16_t zeroHalf[4] = {0, 0, 0, 0};
        D3D11_SUBRESOURCE_DATA zInit{zeroHalf, sizeof(zeroHalf), 0};
        if (SUCCEEDED(device_->CreateTexture2D(&zDesc, &zInit, &zeroBloomTex_))) {
            device_->CreateShaderResourceView(zeroBloomTex_.Get(), nullptr, &zeroBloomSrv_);
        }
    }

    // Створення лінійного семплера та константного буфера композитингу
    {
        D3D11_SAMPLER_DESC sd{};
        sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
        sd.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
        sd.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
        sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        sd.MaxLOD = D3D11_FLOAT32_MAX;
        if (FAILED(device_->CreateSamplerState(&sd, &visorSampler_))) {
            return false;
        }
    }
    D3D11_BUFFER_DESC cbd{};
    cbd.ByteWidth = sizeof(CompositeCbData);
    cbd.Usage = D3D11_USAGE_DYNAMIC;
    cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    cbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    if (FAILED(device_->CreateBuffer(&cbd, nullptr, &constantBuffer_))) {
        return false;
    }

    // Blend-state для Tonemap Re-issue: повний перезапис LdrLayer без змішування
    {
        D3D11_BLEND_DESC bd{};
        bd.RenderTarget[0].BlendEnable = FALSE;
        bd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
        if (FAILED(device_->CreateBlendState(&bd, &toneRgbOnlyBlend_))) {
            return false;
        }
    }

    // Blend-state для перехоплення UI у позаекранні шари:
    {
        D3D11_BLEND_DESC bd{};
        bd.RenderTarget[0].BlendEnable = TRUE;
        bd.RenderTarget[0].SrcBlend = D3D11_BLEND_SRC_ALPHA;
        bd.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
        bd.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
        bd.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ZERO;
        bd.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
        bd.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
        bd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
        device_->CreateBlendState(&bd, &alphaBlend_);
    }
    {
        D3D11_BLEND_DESC bd{};
        bd.RenderTarget[0].BlendEnable = TRUE;
        bd.RenderTarget[0].SrcBlend = D3D11_BLEND_ONE;
        bd.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
        bd.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
        bd.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ZERO;
        bd.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
        bd.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
        bd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
        device_->CreateBlendState(&bd, &premulBlend_);
    }
    {
        D3D11_BLEND_DESC bd{};
        bd.RenderTarget[0].BlendEnable = TRUE;
        bd.RenderTarget[0].SrcBlend = D3D11_BLEND_ONE;
        bd.RenderTarget[0].DestBlend = D3D11_BLEND_ONE;
        bd.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
        bd.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ZERO;
        bd.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ONE;
        bd.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
        bd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
        device_->CreateBlendState(&bd, &addBlend_);
    }
    {
        D3D11_BLEND_DESC bd{};
        bd.RenderTarget[0].BlendEnable = TRUE;
        bd.RenderTarget[0].SrcBlend = D3D11_BLEND_SRC_ALPHA;
        bd.RenderTarget[0].DestBlend = D3D11_BLEND_ONE;
        bd.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
        bd.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ZERO;
        bd.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ONE;
        bd.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
        bd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
        device_->CreateBlendState(&bd, &scaledAddBlend_);
    }
    {
        D3D11_BLEND_DESC bd{};
        bd.RenderTarget[0].BlendEnable = TRUE;
        bd.RenderTarget[0].SrcBlend = D3D11_BLEND_ONE;
        bd.RenderTarget[0].DestBlend = D3D11_BLEND_ZERO;
        bd.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
        bd.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ZERO;
        bd.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ZERO;
        bd.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
        bd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
        device_->CreateBlendState(&bd, &opaqueBlend_);
    }
    {
        D3D11_BLEND_DESC bd{};
        bd.RenderTarget[0].BlendEnable = TRUE;
        bd.RenderTarget[0].SrcBlend = D3D11_BLEND_ZERO;
        bd.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
        bd.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
        bd.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ZERO;
        bd.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
        bd.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
        bd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
        device_->CreateBlendState(&bd, &darkenBlend_);
    }
    {
        D3D11_BLEND_DESC bd{};
        bd.RenderTarget[0].BlendEnable = TRUE;
        bd.RenderTarget[0].SrcBlend = D3D11_BLEND_ZERO;
        bd.RenderTarget[0].DestBlend = D3D11_BLEND_SRC_COLOR;
        bd.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
        bd.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ZERO;
        bd.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ONE;
        bd.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
        bd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
        device_->CreateBlendState(&bd, &multBlend_);
    }
    {
        D3D11_DEPTH_STENCIL_DESC dsd{};
        dsd.DepthEnable = FALSE;
        dsd.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
        dsd.DepthFunc = D3D11_COMPARISON_ALWAYS;
        dsd.StencilEnable = FALSE;
        device_->CreateDepthStencilState(&dsd, &noDepthState_);
    }

    return true;
}

void UiLayer::shutdown() {
    savedRtv_.Reset();
    savedDsv_.Reset();
    savedBlend_.Reset();
    savedDsState_.Reset();
    savedToneRtv_.Reset();
    savedToneDsv_.Reset();
    for (auto& s : savedToneSrvs_) s.Reset();
    savedToneExposureCb_.Reset();
    savedToneBlend_.Reset();

    savedHoloPs_.Reset();
    savedHoloCb13_.Reset();
    for (auto& p : holoPatchedPs_) p.Reset();
    for (auto& a : holoPatchAttempted_) a = false;
    holoRemapCb_.Reset();
    isHoloRemapped_ = false;
    holoRemapCbCache_.invalidate();
    hdrIdleReleased_ = false;
    ldrIdleReleased_ = false;
    multIdleReleased_ = false;
    weaponsHdrIdleReleased_ = false;
    weaponsLdrIdleReleased_ = false;
    mem04IdleReleases_ = 0u;
    mem04IdleReallocs_ = 0u;
    mem04FreedBytes_ = 0u;

    savedBarsGs_.Reset();
    savedBarsGsCb0_.Reset();
    savedBarsRs_.Reset();
    supercruiseBarsGs_.Reset();
    supercruiseBarsCb_.Reset();
    barsRasterNoScissor_.Reset();
    barsRasterScissor_.Reset();
    isBarsActive_ = false;
    supercruiseBarsCbCache_.invalidate();

    zeroBloomTex_.Reset();
    zeroBloomSrv_.Reset();


    releaseHdrLayer();
    releaseLdrLayer();
    releaseMultLayer();
    releaseWeaponsHdrLayer();
    releaseWeaponsLdrLayer();
    weaponsState_.beginFrame();
    isWeaponsTonemapReissuing_ = false;

    toneRgbOnlyBlend_.Reset();
    coverageAlphaOnlyBlend_.Reset();
    alphaBlend_.Reset();
    premulBlend_.Reset();
    addBlend_.Reset();
    scaledAddBlend_.Reset();
    opaqueBlend_.Reset();
    darkenBlend_.Reset();
    multBlend_.Reset();
    noDepthState_.Reset();
    coverageVs_.Reset();
    coveragePs_.Reset();
    compositePs_.Reset();
    constantBuffer_.Reset();
    compositeCs_.Reset();
    visorSampler_.Reset();
    visorLdrSrv_.Reset();
    cleanLdrSrv_.Reset();
    compositeCbCache_.invalidate();
    device_.Reset();

    isIntercepting_ = false;
    isTonemapReissuing_ = false;
    hasHdrDraws_ = false;
    hdrLayerCleared_ = false;
    hasMultiplyDraws_ = false;
    multLayerCleared_ = false;
    resizedOnce_ = false;
    visorW_ = 0;
    visorH_ = 0;
    viewportModified_ = false;
    width_ = 0;
    height_ = 0;
    dirtyRect_.reset();
    lastCompositeUsedLocalizedScissor_ = false;
    TransientSurfacePool::instance().reset();
}

HRESULT UiLayer::createTexture2D(const D3D11_TEXTURE2D_DESC* desc,
                                 const D3D11_SUBRESOURCE_DATA* init,
                                 ID3D11Texture2D** out) {
    if (!device_ || !desc || !out) return E_INVALIDARG;
    if (createTex2DHook_) {
        return createTex2DHook_(device_.Get(), desc, init, out);
    }
    return device_->CreateTexture2D(desc, init, out);
}

void UiLayer::recordAllocationFault(const char* layerName, HRESULT hr) {
    FaultLocation loc{};
    loc.exceptionCode = static_cast<uint32_t>(hr);
    const bool nowTripped = g_uiLayerFaultBudget.recordFault(loc, GetTickCount64());
    if (g_uiLayerFaultBudget.consumeFirstLogFlag() || (nowTripped && g_uiLayerFaultBudget.consumeTrippedLogFlag())) {
        wchar_t msg[256]{};
        std::swprintf(
            msg, 256,
            L"EDPE: UiLayer CreateTexture2D failed for %hs hr=0x%08X (count=%u/%u, tripped=%d) — fail-open",
            layerName ? layerName : "unknown",
            static_cast<unsigned>(hr),
            g_uiLayerFaultBudget.faultCount(),
            g_uiLayerFaultBudget.maxFaults(),
            nowTripped ? 1 : 0);
        EdpeLog(msg);
    }
}

void UiLayer::releaseHdrLayer() {
    hdrLayerTex_.Reset();
    hdrLayerRtv_.Reset();
    hdrLayerSrv_.Reset();
    hdrLayerCleared_ = false;
    hdrLayerIdleSlot_.reset();
    compositeCbCache_.invalidate();
}

void UiLayer::releaseLdrLayer() {
    ldrLayerTex_.Reset();
    ldrLayerRtv_.Reset();
    ldrLayerSrv_.Reset();
    ldrLayerIdleSlot_.reset();
    compositeCbCache_.invalidate();
}

void UiLayer::releaseMultLayer() {
    multLayerTex_.Reset();
    multLayerRtv_.Reset();
    multLayerSrv_.Reset();
    multLayerCleared_ = false;
    multLayerIdleSlot_.reset();
    compositeCbCache_.invalidate();
}

void UiLayer::releaseWeaponsHdrLayer() {
    weaponsHdrTex_.Reset();
    weaponsHdrRtv_.Reset();
    weaponsHdrSrv_.Reset();
    weaponsHdrIdleSlot_.reset();
    compositeCbCache_.invalidate();
}

void UiLayer::releaseWeaponsLdrLayer() {
    weaponsLdrTex_.Reset();
    weaponsLdrRtv_.Reset();
    weaponsLdrSrv_.Reset();
    weaponsLdrIdleSlot_.reset();
    compositeCbCache_.invalidate();
}

bool UiLayer::ensureHdrLayer(ID3D11DeviceContext* context) {
    if (hdrLayerTex_ && hdrLayerRtv_ && hdrLayerSrv_) return true;
    if (!device_ || width_ == 0 || height_ == 0) return false;
    releaseHdrLayer();

    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = width_;
    desc.Height = height_;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    HRESULT hr = createTexture2D(&desc, nullptr, &hdrLayerTex_);
    if (FAILED(hr) || !hdrLayerTex_) {
        releaseHdrLayer();
        recordAllocationFault("hdrLayer", FAILED(hr) ? hr : E_FAIL);
        return false;
    }
    SetD3D11DebugName(hdrLayerTex_.Get(), "EDPE_UiLayer_HDR");
    hr = device_->CreateRenderTargetView(hdrLayerTex_.Get(), nullptr, &hdrLayerRtv_);
    if (FAILED(hr) || !hdrLayerRtv_) {
        releaseHdrLayer();
        recordAllocationFault("hdrLayer_rtv", FAILED(hr) ? hr : E_FAIL);
        return false;
    }
    hr = device_->CreateShaderResourceView(hdrLayerTex_.Get(), nullptr, &hdrLayerSrv_);
    if (FAILED(hr) || !hdrLayerSrv_) {
        releaseHdrLayer();
        recordAllocationFault("hdrLayer_srv", FAILED(hr) ? hr : E_FAIL);
        return false;
    }
    if (context && context->GetType() == D3D11_DEVICE_CONTEXT_IMMEDIATE) {
        EvaluatingUpscalerGuard guard;
        const float clearTransparent[4] = {0.0f, 0.0f, 0.0f, 1.0f};
        context->ClearRenderTargetView(hdrLayerRtv_.Get(), clearTransparent);
        hdrLayerCleared_ = true;
    }
    hdrLayerIdleSlot_.reset();
    if (hdrIdleReleased_) {
        hdrIdleReleased_ = false;
        ++mem04IdleReallocs_;
    }
    compositeCbCache_.invalidate();
    return true;
}

bool UiLayer::ensureLdrLayer(ID3D11DeviceContext* context) {
    if (ldrLayerTex_ && ldrLayerRtv_ && ldrLayerSrv_) return true;
    if (!device_ || width_ == 0 || height_ == 0) return false;
    releaseLdrLayer();

    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = width_;
    desc.Height = height_;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    HRESULT hr = createTexture2D(&desc, nullptr, &ldrLayerTex_);
    if (FAILED(hr) || !ldrLayerTex_) {
        releaseLdrLayer();
        recordAllocationFault("ldrLayer", FAILED(hr) ? hr : E_FAIL);
        return false;
    }
    SetD3D11DebugName(ldrLayerTex_.Get(), "EDPE_UiLayer_LDR");
    hr = device_->CreateRenderTargetView(ldrLayerTex_.Get(), nullptr, &ldrLayerRtv_);
    if (FAILED(hr) || !ldrLayerRtv_) {
        releaseLdrLayer();
        recordAllocationFault("ldrLayer_rtv", FAILED(hr) ? hr : E_FAIL);
        return false;
    }
    hr = device_->CreateShaderResourceView(ldrLayerTex_.Get(), nullptr, &ldrLayerSrv_);
    if (FAILED(hr) || !ldrLayerSrv_) {
        releaseLdrLayer();
        recordAllocationFault("ldrLayer_srv", FAILED(hr) ? hr : E_FAIL);
        return false;
    }
    if (context && context->GetType() == D3D11_DEVICE_CONTEXT_IMMEDIATE) {
        EvaluatingUpscalerGuard guard;
        const float clearTransparent[4] = {0.0f, 0.0f, 0.0f, 1.0f};
        context->ClearRenderTargetView(ldrLayerRtv_.Get(), clearTransparent);
    }
    ldrLayerIdleSlot_.reset();
    if (ldrIdleReleased_) {
        ldrIdleReleased_ = false;
        ++mem04IdleReallocs_;
    }
    compositeCbCache_.invalidate();
    return true;
}

bool UiLayer::ensureMultLayer(ID3D11DeviceContext* context) {
    if (multLayerTex_ && multLayerRtv_ && multLayerSrv_) return true;
    if (!device_ || width_ == 0 || height_ == 0) return false;
    releaseMultLayer();

    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = width_;
    desc.Height = height_;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    HRESULT hr = createTexture2D(&desc, nullptr, &multLayerTex_);
    if (FAILED(hr) || !multLayerTex_) {
        releaseMultLayer();
        recordAllocationFault("multLayer", FAILED(hr) ? hr : E_FAIL);
        return false;
    }
    SetD3D11DebugName(multLayerTex_.Get(), "EDPE_UiLayer_Mult");
    hr = device_->CreateRenderTargetView(multLayerTex_.Get(), nullptr, &multLayerRtv_);
    if (FAILED(hr) || !multLayerRtv_) {
        releaseMultLayer();
        recordAllocationFault("multLayer_rtv", FAILED(hr) ? hr : E_FAIL);
        return false;
    }
    hr = device_->CreateShaderResourceView(multLayerTex_.Get(), nullptr, &multLayerSrv_);
    if (FAILED(hr) || !multLayerSrv_) {
        releaseMultLayer();
        recordAllocationFault("multLayer_srv", FAILED(hr) ? hr : E_FAIL);
        return false;
    }
    if (context && context->GetType() == D3D11_DEVICE_CONTEXT_IMMEDIATE) {
        EvaluatingUpscalerGuard guard;
        const float clearMult[4] = {1.0f, 1.0f, 1.0f, 1.0f};
        context->ClearRenderTargetView(multLayerRtv_.Get(), clearMult);
        multLayerCleared_ = true;
    }
    multLayerIdleSlot_.reset();
    if (multIdleReleased_) {
        multIdleReleased_ = false;
        ++mem04IdleReallocs_;
    }
    compositeCbCache_.invalidate();
    return true;
}

bool UiLayer::ensureWeaponsHdrLayer() {
    if (weaponsHdrTex_ && weaponsHdrRtv_ && weaponsHdrSrv_) return true;
    if (!device_ || width_ == 0 || height_ == 0) return false;
    releaseWeaponsHdrLayer();

    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = width_;
    desc.Height = height_;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    HRESULT hr = createTexture2D(&desc, nullptr, &weaponsHdrTex_);
    if (FAILED(hr) || !weaponsHdrTex_) {
        releaseWeaponsHdrLayer();
        recordAllocationFault("weaponsHdr", FAILED(hr) ? hr : E_FAIL);
        return false;
    }
    SetD3D11DebugName(weaponsHdrTex_.Get(), "EDPE_UiLayer_WeaponsHDR");
    hr = device_->CreateRenderTargetView(weaponsHdrTex_.Get(), nullptr, &weaponsHdrRtv_);
    if (FAILED(hr) || !weaponsHdrRtv_) {
        releaseWeaponsHdrLayer();
        recordAllocationFault("weaponsHdr_rtv", FAILED(hr) ? hr : E_FAIL);
        return false;
    }
    hr = device_->CreateShaderResourceView(weaponsHdrTex_.Get(), nullptr, &weaponsHdrSrv_);
    if (FAILED(hr) || !weaponsHdrSrv_) {
        releaseWeaponsHdrLayer();
        recordAllocationFault("weaponsHdr_srv", FAILED(hr) ? hr : E_FAIL);
        return false;
    }
    weaponsHdrIdleSlot_.reset();
    if (weaponsHdrIdleReleased_) {
        weaponsHdrIdleReleased_ = false;
        ++mem04IdleReallocs_;
    }
    compositeCbCache_.invalidate();
    return true;
}

bool UiLayer::ensureWeaponsLdrLayer() {
    if (weaponsLdrTex_ && weaponsLdrRtv_ && weaponsLdrSrv_) return true;
    if (!device_ || width_ == 0 || height_ == 0) return false;
    releaseWeaponsLdrLayer();

    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = width_;
    desc.Height = height_;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    HRESULT hr = createTexture2D(&desc, nullptr, &weaponsLdrTex_);
    if (FAILED(hr) || !weaponsLdrTex_) {
        releaseWeaponsLdrLayer();
        recordAllocationFault("weaponsLdr", FAILED(hr) ? hr : E_FAIL);
        return false;
    }
    SetD3D11DebugName(weaponsLdrTex_.Get(), "EDPE_UiLayer_WeaponsLDR");
    hr = device_->CreateRenderTargetView(weaponsLdrTex_.Get(), nullptr, &weaponsLdrRtv_);
    if (FAILED(hr) || !weaponsLdrRtv_) {
        releaseWeaponsLdrLayer();
        recordAllocationFault("weaponsLdr_rtv", FAILED(hr) ? hr : E_FAIL);
        return false;
    }
    hr = device_->CreateShaderResourceView(weaponsLdrTex_.Get(), nullptr, &weaponsLdrSrv_);
    if (FAILED(hr) || !weaponsLdrSrv_) {
        releaseWeaponsLdrLayer();
        recordAllocationFault("weaponsLdr_srv", FAILED(hr) ? hr : E_FAIL);
        return false;
    }
    weaponsLdrIdleSlot_.reset();
    if (weaponsLdrIdleReleased_) {
        weaponsLdrIdleReleased_ = false;
        ++mem04IdleReallocs_;
    }
    compositeCbCache_.invalidate();
    return true;
}

void UiLayer::resize(ID3D11Device* device, UINT width, UINT height) {
    if (!device || width == 0 || height == 0) return;
    if (!compositeCs_ || !compositePs_ || device_.Get() != device) {
        initialize(device);
    }
    // Do not re-allocate layers that were legitimately idle-released when size is unchanged.
    if (resizedOnce_ && width == width_ && height == height_ && device_.Get() == device) return;
    width_ = width;
    height_ = height;
    resizedOnce_ = true;

    releaseHdrLayer();
    releaseLdrLayer();
    releaseMultLayer();
    releaseWeaponsHdrLayer();
    releaseWeaponsLdrLayer();
    hdrIdleReleased_ = false;
    ldrIdleReleased_ = false;
    multIdleReleased_ = false;
    weaponsHdrIdleReleased_ = false;
    weaponsLdrIdleReleased_ = false;
    compositeCbCache_.invalidate();
    holoRemapCbCache_.invalidate();
    supercruiseBarsCbCache_.invalidate();
    weaponsState_.beginFrame();
    dirtyRect_.reset();
    lastCompositeUsedLocalizedScissor_ = false;
    hasHdrDraws_ = false;
    hasMultiplyDraws_ = false;

    Microsoft::WRL::ComPtr<ID3D11DeviceContext> immCtx;
    device->GetImmediateContext(&immCtx);
    // Primary HDR/LDR layers are allocated on resize; mult/weapons layers allocate lazily on first draw.
    ensureHdrLayer(immCtx.Get());
    ensureLdrLayer(immCtx.Get());
}

void UiLayer::setVisorDeltaSrvs(ID3D11ShaderResourceView* visorLdr, ID3D11ShaderResourceView* cleanLdr,
                                UINT visorW, UINT visorH) {
    if (visorLdr && cleanLdr) {
        visorLdrSrv_ = visorLdr;
        cleanLdrSrv_ = cleanLdr;
        visorW_ = visorW;
        visorH_ = visorH;
        dirtyRect_.markFullScreen();
    } else {
        visorLdrSrv_.Reset();
        cleanLdrSrv_.Reset();
        visorW_ = 0;
        visorH_ = 0;
    }
}

void UiLayer::resetVisorDelta() {
    visorLdrSrv_.Reset();
    cleanLdrSrv_.Reset();
    visorW_ = 0;
    visorH_ = 0;
}

void UiLayer::beginFrame(ID3D11DeviceContext* context) {
    resetVisorDelta();
    weaponsState_.beginFrame();
    dirtyRect_.reset();
    lastCompositeUsedLocalizedScissor_ = false;
    if (!context || context->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE) return;

    TransientSurfacePool::instance().tickFrame();

    // MEM-04: release idle auxiliary UI surfaces strictly on the immediate D3D11 context thread.
    const uint64_t pxCount = static_cast<uint64_t>(width_) * static_cast<uint64_t>(height_);
    if (hdrLayerIdleSlot_.tickAndShouldRelease(hdrLayerTex_ != nullptr)) {
        releaseHdrLayer();
        hdrIdleReleased_ = true;
        ++mem04IdleReleases_;
        mem04FreedBytes_ += pxCount * 8u; // R16G16B16A16_FLOAT
    }
    if (ldrLayerIdleSlot_.tickAndShouldRelease(ldrLayerTex_ != nullptr)) {
        releaseLdrLayer();
        ldrIdleReleased_ = true;
        ++mem04IdleReleases_;
        mem04FreedBytes_ += pxCount * 4u; // R8G8B8A8_UNORM
    }
    if (multLayerIdleSlot_.tickAndShouldRelease(multLayerTex_ != nullptr)) {
        releaseMultLayer();
        multIdleReleased_ = true;
        ++mem04IdleReleases_;
        mem04FreedBytes_ += pxCount * 4u; // R8G8B8A8_UNORM
    }
    if (weaponsHdrIdleSlot_.tickAndShouldRelease(weaponsHdrTex_ != nullptr)) {
        releaseWeaponsHdrLayer();
        weaponsHdrIdleReleased_ = true;
        ++mem04IdleReleases_;
        mem04FreedBytes_ += pxCount * 8u; // R16G16B16A16_FLOAT
    }
    if (weaponsLdrIdleSlot_.tickAndShouldRelease(weaponsLdrTex_ != nullptr)) {
        releaseWeaponsLdrLayer();
        weaponsLdrIdleReleased_ = true;
        ++mem04IdleReleases_;
        mem04FreedBytes_ += pxCount * 4u; // R8G8B8A8_UNORM
    }

    EvaluatingUpscalerGuard guard;

    // Очищуємо HdrLayer лише якщо він резидентний і у попередньому кадрі були HDR-виклики (або після resize).
    // LdrLayer повністю перезаписується під час Tonemap Re-issue (BlendEnable=FALSE),
    // а MultLayer очищується лише якщо він резидентний і в попередньому кадрі були мультиплікативні виклики.
    if (hdrLayerRtv_ && (hasHdrDraws_ || !hdrLayerCleared_)) {
        const float clearTransparent[4] = {0.0f, 0.0f, 0.0f, 1.0f};
        context->ClearRenderTargetView(hdrLayerRtv_.Get(), clearTransparent);
        hdrLayerCleared_ = true;
    }

    if (multLayerRtv_ && (hasMultiplyDraws_ || !multLayerCleared_)) {
        const float clearMult[4] = {1.0f, 1.0f, 1.0f, 1.0f};
        context->ClearRenderTargetView(multLayerRtv_.Get(), clearMult);
        multLayerCleared_ = true;
    }
    hasHdrDraws_ = false;
    hasMultiplyDraws_ = false;
}

bool UiLayer::shouldInterceptDraw(uint64_t vsHash, uint64_t psHash, bool isHdrTarget) {
    if (!isHdrTarget || isWeaponsFireDraw(vsHash, psHash)) {
        return false;
    }
    return edpe::edhm_hud::isHudShaderPairExact(vsHash, psHash);
}

void UiLayer::beginIntercept(ID3D11DeviceContext* context, float jitterX, float jitterY,
                             UINT renderW, UINT renderH, bool isHdr,
                             ID3D11DepthStencilView* overrideDsv,
                             ID3D11DepthStencilState* overrideDsState,
                             UINT overrideStencilRef,
                             ID3D11BlendState* overrideBlend,
                             ID3D11RenderTargetView* knownOrigRtv,
                             ID3D11DepthStencilView* knownOrigDsv,
                             ID3D11BlendState* knownOrigBlend,
                             const FLOAT* knownOrigBlendFactor,
                             UINT knownOrigSampleMask,
                             ID3D11DepthStencilState* knownOrigDsState,
                             UINT knownOrigStencilRef) {
    if (!context || isIntercepting_ || width_ == 0 || height_ == 0 || g_uiLayerFaultBudget.isTripped()) return;
    struct BeginInterceptCtx {
        UiLayer* self;
        ID3D11DeviceContext* context;
        float jitterX;
        float jitterY;
        UINT renderW;
        UINT renderH;
        bool isHdr;
        ID3D11DepthStencilView* overrideDsv;
        ID3D11DepthStencilState* overrideDsState;
        UINT overrideStencilRef;
        ID3D11BlendState* overrideBlend;
        ID3D11RenderTargetView* knownOrigRtv;
        ID3D11DepthStencilView* knownOrigDsv;
        ID3D11BlendState* knownOrigBlend;
        const FLOAT* knownOrigBlendFactor;
        UINT knownOrigSampleMask;
        ID3D11DepthStencilState* knownOrigDsState;
        UINT knownOrigStencilRef;
    } callCtx{
        this, context, jitterX, jitterY, renderW, renderH, isHdr,
        overrideDsv, overrideDsState, overrideStencilRef, overrideBlend,
        knownOrigRtv, knownOrigDsv, knownOrigBlend, knownOrigBlendFactor,
        knownOrigSampleMask, knownOrigDsState, knownOrigStencilRef
    };
    const bool ok = edpe::runWithSehBudget(
        g_uiLayerFaultBudget,
        [](void* raw) {
            auto* c = static_cast<BeginInterceptCtx*>(raw);
            c->self->beginInterceptImpl(
                c->context, c->jitterX, c->jitterY, c->renderW, c->renderH, c->isHdr,
                c->overrideDsv, c->overrideDsState, c->overrideStencilRef, c->overrideBlend,
                c->knownOrigRtv, c->knownOrigDsv, c->knownOrigBlend, c->knownOrigBlendFactor,
                c->knownOrigSampleMask, c->knownOrigDsState, c->knownOrigStencilRef);
        },
        &callCtx,
        &logUiLayerFault);
    if (!ok) {
        isIntercepting_ = false;
    }
}

void UiLayer::beginInterceptImpl(ID3D11DeviceContext* context, float jitterX, float jitterY,
                                 UINT renderW, UINT renderH, bool isHdr,
                                 ID3D11DepthStencilView* overrideDsv,
                                 ID3D11DepthStencilState* overrideDsState,
                                 UINT overrideStencilRef,
                                 ID3D11BlendState* overrideBlend,
                                 ID3D11RenderTargetView* knownOrigRtv,
                                 ID3D11DepthStencilView* knownOrigDsv,
                                 ID3D11BlendState* knownOrigBlend,
                                 const FLOAT* knownOrigBlendFactor,
                                 UINT knownOrigSampleMask,
                                 ID3D11DepthStencilState* knownOrigDsState,
                                 UINT knownOrigStencilRef) {
    if (renderW == 0) renderW = width_;
    if (renderH == 0) renderH = height_;
    EvaluatingUpscalerGuard guard;

    Microsoft::WRL::ComPtr<ID3D11BlendState> peekBlend;
    FLOAT peekBlendFactor[4]{};
    UINT peekSampleMask = 0xFFFFFFFF;
    if (knownOrigBlendFactor) {
        peekBlend = knownOrigBlend;
        peekBlendFactor[0] = knownOrigBlendFactor[0];
        peekBlendFactor[1] = knownOrigBlendFactor[1];
        peekBlendFactor[2] = knownOrigBlendFactor[2];
        peekBlendFactor[3] = knownOrigBlendFactor[3];
        peekSampleMask = knownOrigSampleMask;
    } else {
        context->OMGetBlendState(peekBlend.GetAddressOf(), peekBlendFactor, &peekSampleMask);
    }

    bool wantsMultLayer = false;
    if (!isHdr && !overrideBlend && peekBlend) {
        D3D11_BLEND_DESC bd{};
        peekBlend->GetDesc(&bd);
        const auto& rt0 = bd.RenderTarget[0];
        wantsMultLayer = (rt0.BlendEnable && rt0.DestBlend == D3D11_BLEND_SRC_COLOR);
    }

    // Lazily re-allocate target layer BEFORE mutating context state (clean fail-open on OOM).
    if (isHdr) {
        if (!ensureHdrLayer(context)) return;
        hdrLayerIdleSlot_.markUsed();
    } else if (wantsMultLayer) {
        if (!ensureMultLayer(context)) return;
        multLayerIdleSlot_.markUsed();
    } else {
        if (!ensureLdrLayer(context)) return;
        ldrLayerIdleSlot_.markUsed();
    }

    isIntercepting_ = true;

    if (knownOrigRtv) {
        savedRtv_ = knownOrigRtv;
        savedDsv_ = knownOrigDsv;
    } else {
        context->OMGetRenderTargets(1, savedRtv_.GetAddressOf(), savedDsv_.GetAddressOf());
    }

    savedBlend_ = peekBlend;
    savedBlendFactor_[0] = peekBlendFactor[0];
    savedBlendFactor_[1] = peekBlendFactor[1];
    savedBlendFactor_[2] = peekBlendFactor[2];
    savedBlendFactor_[3] = peekBlendFactor[3];
    savedSampleMask_ = peekSampleMask;

    if (knownOrigDsState || knownOrigRtv) {
        savedDsState_ = knownOrigDsState;
        savedStencilRef_ = knownOrigStencilRef;
    } else {
        context->OMGetDepthStencilState(savedDsState_.GetAddressOf(), &savedStencilRef_);
    }

    // Оновлюємо в'юпорти та scissor-прямокутники лише якщо потрібен масштаб або зсув джиттера:
    const bool guardrailsOn = Config::instance().renderScaleGuardrailsEnabled;
    bool scaleRatioSafe = true;
    if (guardrailsOn) {
        const auto gr = evaluateSupersamplingRatioFromSizes(renderW, renderH, width_, height_, true);
        if (gr.reason == SupersamplingGuardrailReason::kInvalidInput ||
            gr.reason == SupersamplingGuardrailReason::kAnisotropicRatio) {
            scaleRatioSafe = false;
        }
    }
    const bool needViewportTransform =
        scaleRatioSafe &&
        (renderW != width_ || renderH != height_ ||
         std::fabs(jitterX) > 1e-4f || std::fabs(jitterY) > 1e-4f);
    viewportModified_ = needViewportTransform;
    if (needViewportTransform) {
        savedViewportCount_ = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
        context->RSGetViewports(&savedViewportCount_, savedViewports_);
        savedScissorCount_ = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
        context->RSGetScissorRects(&savedScissorCount_, savedScissors_);

        const float ax = static_cast<float>(width_) / static_cast<float>(renderW);
        const float ay = static_cast<float>(height_) / static_cast<float>(renderH);
        const float cancelX = -jitterX * ax;
        const float cancelY = -jitterY * ay;

        D3D11_VIEWPORT layerVps[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE]{};
        if (savedViewportCount_ > 0) {
            for (UINT i = 0; i < savedViewportCount_; ++i) {
                layerVps[i].TopLeftX = savedViewports_[i].TopLeftX * ax + cancelX;
                layerVps[i].TopLeftY = savedViewports_[i].TopLeftY * ay + cancelY;
                layerVps[i].Width    = savedViewports_[i].Width * ax;
                layerVps[i].Height   = savedViewports_[i].Height * ay;
                layerVps[i].MinDepth = savedViewports_[i].MinDepth;
                layerVps[i].MaxDepth = savedViewports_[i].MaxDepth;
            }
            context->RSSetViewports(savedViewportCount_, layerVps);
        } else {
            const D3D11_VIEWPORT layerVp{cancelX, cancelY, static_cast<float>(width_), static_cast<float>(height_), 0.0f, 1.0f};
            context->RSSetViewports(1, &layerVp);
        }

        D3D11_RECT layerScissors[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE]{};
        if (savedScissorCount_ > 0) {
            const LONG maxW = static_cast<LONG>(width_);
            const LONG maxH = static_cast<LONG>(height_);
            for (UINT i = 0; i < savedScissorCount_; ++i) {
                const double l = static_cast<double>(savedScissors_[i].left) * ax + cancelX;
                const double t = static_cast<double>(savedScissors_[i].top) * ay + cancelY;
                const double r = static_cast<double>(savedScissors_[i].right) * ax + cancelX;
                const double b = static_cast<double>(savedScissors_[i].bottom) * ay + cancelY;
                LONG L = std::clamp(static_cast<LONG>(std::floor(l + 1e-3)), 0L, maxW);
                LONG T = std::clamp(static_cast<LONG>(std::floor(t + 1e-3)), 0L, maxH);
                LONG R = std::clamp(static_cast<LONG>(std::ceil(r - 1e-3)), L, maxW);
                LONG B = std::clamp(static_cast<LONG>(std::ceil(b - 1e-3)), T, maxH);
                layerScissors[i] = {L, T, R, B};
            }
            context->RSSetScissorRects(savedScissorCount_, layerScissors);
        }

        if (Config::instance().localizedUiScissorEnabled && !dirtyRect_.fullScreen) {
            Microsoft::WRL::ComPtr<ID3D11RasterizerState> rs;
            context->RSGetState(rs.GetAddressOf());
            bool scissorOn = false;
            if (rs) {
                D3D11_RASTERIZER_DESC rd{};
                rs->GetDesc(&rd);
                scissorOn = (rd.ScissorEnable != FALSE);
            }
            if (scissorOn && savedScissorCount_ > 0) {
                for (UINT i = 0; i < savedScissorCount_; ++i) {
                    dirtyRect_.addRect(layerScissors[i].left, layerScissors[i].top,
                                       layerScissors[i].right, layerScissors[i].bottom,
                                       width_, height_);
                }
            } else if (savedViewportCount_ > 0) {
                for (UINT i = 0; i < savedViewportCount_; ++i) {
                    const int32_t l = static_cast<int32_t>(std::floor(layerVps[i].TopLeftX));
                    const int32_t t = static_cast<int32_t>(std::floor(layerVps[i].TopLeftY));
                    const int32_t r = static_cast<int32_t>(std::ceil(layerVps[i].TopLeftX + layerVps[i].Width));
                    const int32_t b = static_cast<int32_t>(std::ceil(layerVps[i].TopLeftY + layerVps[i].Height));
                    dirtyRect_.addRect(l, t, r, b, width_, height_);
                }
            } else {
                dirtyRect_.markFullScreen();
            }
        } else {
            dirtyRect_.markFullScreen();
        }
    } else if (Config::instance().localizedUiScissorEnabled && !dirtyRect_.fullScreen) {
        Microsoft::WRL::ComPtr<ID3D11RasterizerState> rs;
        context->RSGetState(rs.GetAddressOf());
        bool scissorOn = false;
        if (rs) {
            D3D11_RASTERIZER_DESC rd{};
            rs->GetDesc(&rd);
            scissorOn = (rd.ScissorEnable != FALSE);
        }
        if (scissorOn) {
            D3D11_RECT curScissors[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE]{};
            UINT curScissorCount = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
            context->RSGetScissorRects(&curScissorCount, curScissors);
            if (curScissorCount > 0) {
                for (UINT i = 0; i < curScissorCount; ++i) {
                    dirtyRect_.addRect(curScissors[i].left, curScissors[i].top,
                                       curScissors[i].right, curScissors[i].bottom,
                                       width_, height_);
                }
            } else {
                dirtyRect_.markFullScreen();
            }
        } else {
            D3D11_VIEWPORT curVps[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE]{};
            UINT curVpCount = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
            context->RSGetViewports(&curVpCount, curVps);
            if (curVpCount > 0) {
                for (UINT i = 0; i < curVpCount; ++i) {
                    const int32_t l = static_cast<int32_t>(std::floor(curVps[i].TopLeftX));
                    const int32_t t = static_cast<int32_t>(std::floor(curVps[i].TopLeftY));
                    const int32_t r = static_cast<int32_t>(std::ceil(curVps[i].TopLeftX + curVps[i].Width));
                    const int32_t b = static_cast<int32_t>(std::ceil(curVps[i].TopLeftY + curVps[i].Height));
                    dirtyRect_.addRect(l, t, r, b, width_, height_);
                }
            } else {
                dirtyRect_.markFullScreen();
            }
        }
    } else {
        dirtyRect_.markFullScreen();
    }

    if (isHdr) {
        hasHdrDraws_ = true;
        hdrLayerCleared_ = false;
    }
    ID3D11RenderTargetView* targetRtv = isHdr ? hdrLayerRtv_.Get() : ldrLayerRtv_.Get();
    ID3D11BlendState* layerBlend = overrideBlend;
    if (!layerBlend) {
        layerBlend = alphaBlend_.Get();
        if (!savedBlend_) {
            layerBlend = opaqueBlend_.Get();
        } else {
            D3D11_BLEND_DESC bd{};
            savedBlend_->GetDesc(&bd);
            const auto& rt0 = bd.RenderTarget[0];
            if (!rt0.BlendEnable) {
                layerBlend = opaqueBlend_.Get();
            } else if (!isHdr && rt0.DestBlend == D3D11_BLEND_SRC_COLOR && multLayerRtv_) {
                targetRtv = multLayerRtv_.Get();
                layerBlend = multBlend_.Get();
                hasMultiplyDraws_ = true;
            } else if (rt0.SrcBlend == D3D11_BLEND_ZERO) {
                layerBlend = darkenBlend_.Get();
            } else if (rt0.SrcBlend == D3D11_BLEND_ONE && rt0.DestBlend == D3D11_BLEND_INV_SRC_ALPHA) {
                layerBlend = premulBlend_.Get();
            } else if ((rt0.SrcBlend == D3D11_BLEND_SRC_ALPHA || rt0.SrcBlend == D3D11_BLEND_SRC_ALPHA_SAT) &&
                       rt0.DestBlend == D3D11_BLEND_ONE) {
                layerBlend = scaledAddBlend_.Get();
            } else if (rt0.DestBlend == D3D11_BLEND_ONE) {
                layerBlend = addBlend_.Get();
            } else {
                layerBlend = alphaBlend_.Get();
            }
        }
    }

    ID3D11DepthStencilView* dsvToBind = overrideDsv;
    if (!dsvToBind && savedDsv_ && renderW == width_ && renderH == height_) {
        dsvToBind = savedDsv_.Get();
    }

    if (overrideDsState) {
        if (overrideDsState != savedDsState_.Get() || overrideStencilRef != savedStencilRef_) {
            context->OMSetDepthStencilState(overrideDsState, overrideStencilRef);
        }
    } else if (!dsvToBind && noDepthState_) {
        context->OMSetDepthStencilState(noDepthState_.Get(), 0);
    }

    const FLOAT blendFactor[4] = {1.0f, 1.0f, 1.0f, 1.0f};
    if (layerBlend) {
        context->OMSetBlendState(layerBlend, blendFactor, 0xFFFFFFFF);
    }

    context->OMSetRenderTargets(1, &targetRtv, dsvToBind);
}

void UiLayer::endIntercept(ID3D11DeviceContext* context) {
    if (!context || !isIntercepting_) return;
    EvaluatingUpscalerGuard guard;
    isIntercepting_ = false;

    if (isBarsActive_) {
        endSupercruiseBars(context);
    }
    if (isHoloRemapped_) {
        endHoloRemap(context);
    }

    if (viewportModified_) {
        if (savedViewportCount_ > 0) {
            context->RSSetViewports(savedViewportCount_, savedViewports_);
        }
        if (savedScissorCount_ > 0) {
            context->RSSetScissorRects(savedScissorCount_, savedScissors_);
        }
        viewportModified_ = false;
    }
    context->OMSetBlendState(savedBlend_.Get(), savedBlendFactor_, savedSampleMask_);
    context->OMSetDepthStencilState(savedDsState_.Get(), savedStencilRef_);
    context->OMSetRenderTargets(1, savedRtv_.GetAddressOf(), savedDsv_.Get());
    savedRtv_.Reset();
    savedDsv_.Reset();
    savedBlend_.Reset();
    savedDsState_.Reset();
}

void UiLayer::beginWeaponsIntercept(ID3D11DeviceContext* context, float jitterX, float jitterY,
                                    UINT renderW, UINT renderH,
                                    ID3D11DepthStencilView* overrideDsv,
                                    ID3D11DepthStencilState* overrideDsState,
                                    UINT overrideStencilRef,
                                    ID3D11RenderTargetView* knownOrigRtv,
                                    ID3D11DepthStencilView* knownOrigDsv,
                                    ID3D11BlendState* knownOrigBlend,
                                    const FLOAT* knownOrigBlendFactor,
                                    UINT knownOrigSampleMask,
                                    ID3D11DepthStencilState* knownOrigDsState,
                                    UINT knownOrigStencilRef) {
    if (!context || isIntercepting_ || width_ == 0 || height_ == 0 || g_uiLayerFaultBudget.isTripped()) return;
    if (!ensureWeaponsHdrLayer()) return;
    weaponsHdrIdleSlot_.markUsed();
    dirtyRect_.markFullScreen();
    if (renderW == 0) renderW = width_;
    if (renderH == 0) renderH = height_;
    EvaluatingUpscalerGuard guard;
    isIntercepting_ = true;

    if (knownOrigRtv) {
        savedRtv_ = knownOrigRtv;
        savedDsv_ = knownOrigDsv;
    } else {
        context->OMGetRenderTargets(1, savedRtv_.GetAddressOf(), savedDsv_.GetAddressOf());
    }

    if (knownOrigBlendFactor) {
        savedBlend_ = knownOrigBlend;
        savedBlendFactor_[0] = knownOrigBlendFactor[0];
        savedBlendFactor_[1] = knownOrigBlendFactor[1];
        savedBlendFactor_[2] = knownOrigBlendFactor[2];
        savedBlendFactor_[3] = knownOrigBlendFactor[3];
        savedSampleMask_ = knownOrigSampleMask;
    } else {
        context->OMGetBlendState(savedBlend_.GetAddressOf(), savedBlendFactor_, &savedSampleMask_);
    }

    if (knownOrigDsState || knownOrigRtv) {
        savedDsState_ = knownOrigDsState;
        savedStencilRef_ = knownOrigStencilRef;
    } else {
        context->OMGetDepthStencilState(savedDsState_.GetAddressOf(), &savedStencilRef_);
    }

    // Ліниве очищення HDR-шару зброї лише при першому перехопленому виклику в кадрі:
    if (weaponsState_.markDrawAndNeedsClear()) {
        const float clearBlack[4] = {0.0f, 0.0f, 0.0f, 1.0f};
        context->ClearRenderTargetView(weaponsHdrRtv_.Get(), clearBlack);
    }

    const bool weapScaleSafe = !Config::instance().renderScaleGuardrailsEnabled ||
        [&]() {
            const auto gr = evaluateSupersamplingRatioFromSizes(renderW, renderH, width_, height_, true);
            return gr.reason != SupersamplingGuardrailReason::kInvalidInput &&
                   gr.reason != SupersamplingGuardrailReason::kAnisotropicRatio;
        }();
    const bool needViewportTransform =
        weapScaleSafe &&
        (renderW != width_ || renderH != height_ ||
         std::fabs(jitterX) > 1e-4f || std::fabs(jitterY) > 1e-4f);
    viewportModified_ = needViewportTransform;
    if (needViewportTransform) {
        savedViewportCount_ = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
        context->RSGetViewports(&savedViewportCount_, savedViewports_);
        savedScissorCount_ = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
        context->RSGetScissorRects(&savedScissorCount_, savedScissors_);

        const float ax = static_cast<float>(width_) / static_cast<float>(renderW);
        const float ay = static_cast<float>(height_) / static_cast<float>(renderH);
        const float cancelX = -jitterX * ax;
        const float cancelY = -jitterY * ay;

        if (savedViewportCount_ > 0) {
            D3D11_VIEWPORT layerVps[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE]{};
            for (UINT i = 0; i < savedViewportCount_; ++i) {
                layerVps[i].TopLeftX = savedViewports_[i].TopLeftX * ax + cancelX;
                layerVps[i].TopLeftY = savedViewports_[i].TopLeftY * ay + cancelY;
                layerVps[i].Width    = savedViewports_[i].Width * ax;
                layerVps[i].Height   = savedViewports_[i].Height * ay;
                layerVps[i].MinDepth = savedViewports_[i].MinDepth;
                layerVps[i].MaxDepth = savedViewports_[i].MaxDepth;
            }
            context->RSSetViewports(savedViewportCount_, layerVps);
        } else {
            const D3D11_VIEWPORT layerVp{cancelX, cancelY, static_cast<float>(width_), static_cast<float>(height_), 0.0f, 1.0f};
            context->RSSetViewports(1, &layerVp);
        }

        if (savedScissorCount_ > 0) {
            D3D11_RECT layerScissors[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE]{};
            const LONG maxW = static_cast<LONG>(width_);
            const LONG maxH = static_cast<LONG>(height_);
            for (UINT i = 0; i < savedScissorCount_; ++i) {
                const double l = static_cast<double>(savedScissors_[i].left) * ax + cancelX;
                const double t = static_cast<double>(savedScissors_[i].top) * ay + cancelY;
                const double r = static_cast<double>(savedScissors_[i].right) * ax + cancelX;
                const double b = static_cast<double>(savedScissors_[i].bottom) * ay + cancelY;
                LONG L = std::clamp(static_cast<LONG>(std::floor(l + 1e-3)), 0L, maxW);
                LONG T = std::clamp(static_cast<LONG>(std::floor(t + 1e-3)), 0L, maxH);
                LONG R = std::clamp(static_cast<LONG>(std::ceil(r - 1e-3)), L, maxW);
                LONG B = std::clamp(static_cast<LONG>(std::ceil(b - 1e-3)), T, maxH);
                layerScissors[i] = {L, T, R, B};
            }
            context->RSSetScissorRects(savedScissorCount_, layerScissors);
        }
    }

    ID3D11DepthStencilView* dsvToBind = overrideDsv;
    if (!dsvToBind && savedDsv_ && renderW == width_ && renderH == height_) {
        dsvToBind = savedDsv_.Get();
    }

    if (overrideDsState) {
        if (overrideDsState != savedDsState_.Get() || overrideStencilRef != savedStencilRef_) {
            context->OMSetDepthStencilState(overrideDsState, overrideStencilRef);
        }
    } else if (!dsvToBind && noDepthState_) {
        context->OMSetDepthStencilState(noDepthState_.Get(), 0);
    }

    const FLOAT blendFactor[4] = {1.0f, 1.0f, 1.0f, 1.0f};
    if (addBlend_) {
        context->OMSetBlendState(addBlend_.Get(), blendFactor, 0xFFFFFFFF);
    }

    ID3D11RenderTargetView* targetRtv = weaponsHdrRtv_.Get();
    context->OMSetRenderTargets(1, &targetRtv, dsvToBind);
}

void UiLayer::endWeaponsIntercept(ID3D11DeviceContext* context) {
    endIntercept(context);
}

bool UiLayer::beginHoloRemap(ID3D11DeviceContext* context, uint64_t psHash,
                             UINT renderW, UINT renderH, float jitterX, float jitterY,
                             float sceneCb1Row120Z) {
    if (!context || !device_ || !holoRemapCb_ || isHoloRemapped_ ||
        renderW == 0 || renderH == 0 || width_ == 0 || height_ == 0) {
        return false;
    }
    const int slot = findHoloProgramSlot(psHash);
    if (slot < 0 || slot >= 3) return false;

    EvaluatingUpscalerGuard guard;
    Microsoft::WRL::ComPtr<ID3D11PixelShader> origPs;
    UINT numClasses = 0;
    context->PSGetShader(origPs.GetAddressOf(), nullptr, &numClasses);
    if (!origPs || numClasses != 0) return false;

    if (!holoPatchAttempted_[slot]) {
        holoPatchAttempted_[slot] = true;
        UINT bytes = 0;
        if (SUCCEEDED(origPs->GetPrivateData(kEdpePixelBytecodeGuid, &bytes, nullptr)) &&
            bytes > 0 && bytes <= 65536) {
            std::vector<BYTE> srcBytes(bytes), patchedBytes;
            if (SUCCEEDED(origPs->GetPrivateData(kEdpePixelBytecodeGuid, &bytes, srcBytes.data()))) {
                std::string reason;
                if (patchHoloPixelShader(srcBytes.data(), bytes, psHash, patchedBytes, reason)) {
                    device_->CreatePixelShader(
                        patchedBytes.data(), patchedBytes.size(), nullptr, &holoPatchedPs_[slot]);
                }
            }
        }
    }
    if (!holoPatchedPs_[slot]) return false;

    if (Config::instance().renderScaleGuardrailsEnabled) {
        const auto gr = evaluateSupersamplingRatioFromSizes(renderW, renderH, width_, height_, true);
        if (gr.reason == SupersamplingGuardrailReason::kInvalidInput ||
            gr.reason == SupersamplingGuardrailReason::kAnisotropicRatio) {
            return false;
        }
    }

    const float invScaleX = static_cast<float>(renderW) / static_cast<float>(width_);
    const float invScaleY = static_cast<float>(renderH) / static_cast<float>(height_);
    const float kScale = std::sqrt((static_cast<float>(width_) / static_cast<float>(renderW)) *
                                   (static_cast<float>(height_) / static_cast<float>(renderH)));
    const float baseZ = (std::isfinite(sceneCb1Row120Z) && sceneCb1Row120Z > 1.0f) ? sceneCb1Row120Z : 1.0f;

    HoloRemapParams params{};
    params.scaleX = invScaleX;
    params.scaleY = invScaleY;
    params.biasX  = jitterX;
    params.biasY  = jitterY;
    params.relief = kScale * baseZ;

    savedHoloPs_ = origPs;
    context->PSGetConstantBuffers(13, 1, savedHoloCb13_.GetAddressOf());
    HoloRemapCbData holoCbData{};
    std::memcpy(holoCbData.words, &params, sizeof(params));
    holoRemapCbCache_.upload(context, holoRemapCb_.Get(), holoCbData,
                             Config::instance().cbUploadCacheEnabled);
    ID3D11Buffer* cb13 = holoRemapCb_.Get();
    context->PSSetConstantBuffers(13, 1, &cb13);
    context->PSSetShader(holoPatchedPs_[slot].Get(), nullptr, 0);
    isHoloRemapped_ = true;
    return true;
}

void UiLayer::endHoloRemap(ID3D11DeviceContext* context) {
    if (!context || !isHoloRemapped_) return;
    EvaluatingUpscalerGuard guard;
    isHoloRemapped_ = false;
    context->PSSetShader(savedHoloPs_.Get(), nullptr, 0);
    ID3D11Buffer* origCb13 = savedHoloCb13_.Get();
    context->PSSetConstantBuffers(13, 1, &origCb13);
    savedHoloPs_.Reset();
    savedHoloCb13_.Reset();
}

bool UiLayer::beginSupercruiseBars(ID3D11DeviceContext* context, UINT renderW, UINT renderH) {
    if (!context || !supercruiseBarsGs_ || !supercruiseBarsCb_ ||
        !barsRasterNoScissor_ || !barsRasterScissor_ || isBarsActive_ ||
        renderW == 0 || renderH == 0 || width_ == 0 || height_ == 0) {
        return false;
    }
    EvaluatingUpscalerGuard guard;
    Microsoft::WRL::ComPtr<ID3D11GeometryShader> curGs;
    UINT numClasses = 0;
    context->GSGetShader(curGs.GetAddressOf(), nullptr, &numClasses);
    if (curGs || numClasses != 0) return false;

    D3D11_VIEWPORT vp{};
    UINT vpCount = 1;
    context->RSGetViewports(&vpCount, &vp);
    const float vpW = (vpCount > 0 && vp.Width > 0.0f) ? vp.Width : static_cast<float>(width_);
    const float vpH = (vpCount > 0 && vp.Height > 0.0f) ? vp.Height : static_cast<float>(height_);
    const float halfWidth = std::clamp(vpW / static_cast<float>(renderW), 1.0f, 16.0f);
    const float stripParams[4] = {vpW, vpH, halfWidth, 0.01f};

    context->GSGetConstantBuffers(0, 1, savedBarsGsCb0_.GetAddressOf());
    context->RSGetState(savedBarsRs_.GetAddressOf());
    bool scissorOn = false;
    if (savedBarsRs_) {
        D3D11_RASTERIZER_DESC rd{};
        savedBarsRs_->GetDesc(&rd);
        scissorOn = (rd.ScissorEnable != FALSE);
    }

    SupercruiseBarsCbData barsCbData{{vpW, vpH, halfWidth, 0.01f}};
    supercruiseBarsCbCache_.upload(context, supercruiseBarsCb_.Get(), barsCbData,
                                   Config::instance().cbUploadCacheEnabled);
    ID3D11Buffer* cb0 = supercruiseBarsCb_.Get();
    context->GSSetConstantBuffers(0, 1, &cb0);
    context->RSSetState(scissorOn ? barsRasterScissor_.Get() : barsRasterNoScissor_.Get());
    context->GSSetShader(supercruiseBarsGs_.Get(), nullptr, 0);
    isBarsActive_ = true;
    return true;
}

void UiLayer::endSupercruiseBars(ID3D11DeviceContext* context) {
    if (!context || !isBarsActive_) return;
    EvaluatingUpscalerGuard guard;
    isBarsActive_ = false;
    context->GSSetShader(savedBarsGs_.Get(), nullptr, 0);
    ID3D11Buffer* origCb0 = savedBarsGsCb0_.Get();
    context->GSSetConstantBuffers(0, 1, &origCb0);
    context->RSSetState(savedBarsRs_.Get());
    savedBarsGs_.Reset();
    savedBarsGsCb0_.Reset();
    savedBarsRs_.Reset();
}

bool UiLayer::beginTonemapReissue(ID3D11DeviceContext* context,
                                  ID3D11ShaderResourceView* gameLut,
                                  ID3D11Buffer* gameExposureCb,
                                  int hdrSlot,
                                  uint64_t psHash) {
    if (!context || !hdrLayerSrv_ || !toneRgbOnlyBlend_ || isTonemapReissuing_ ||
        g_uiLayerFaultBudget.isTripped()) {
        return false;
    }
    if (!ensureLdrLayer(context)) return false;
    hdrLayerIdleSlot_.markUsed();
    ldrLayerIdleSlot_.markUsed();
    EvaluatingUpscalerGuard guard;
    isTonemapReissuing_ = true;

    // Зберігаємо оригінальний стан шейдерних ресурсів (слоти t0..t4), RTV та в'юпорту гри
    savedToneViewportCount_ = 1;
    context->RSGetViewports(&savedToneViewportCount_, &savedToneViewport_);
    savedToneScissorCount_ = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
    context->RSGetScissorRects(&savedToneScissorCount_, savedToneScissors_);
    context->OMGetRenderTargets(1, savedToneRtv_.GetAddressOf(), savedToneDsv_.GetAddressOf());
    for (int i = 0; i < 5; ++i) {
        context->PSGetShaderResources(static_cast<UINT>(i), 1, savedToneSrvs_[i].GetAddressOf());
    }
    context->PSGetConstantBuffers(2, 1, savedToneExposureCb_.GetAddressOf());
    context->OMGetBlendState(savedToneBlend_.GetAddressOf(), savedToneBlendFactor_, &savedToneSampleMask_);

    if (gameExposureCb) {
        context->PSSetConstantBuffers(2, 1, &gameExposureCb);
    }

    ID3D11ShaderResourceView* hudHdrSrv = hdrLayerSrv_.Get();
    ID3D11ShaderResourceView* zeroSrv = zeroBloomSrv_.Get();

    // HUD тонемапиться ізольовано E = T(H), bloom-слоти обнулюються
    // (світіння HUD уже додане в основний ланцюжок bloom сцени через Pass 36).
    if (hdrSlot == 0) {
        // Галактична/Системна карта (9270 / C89D) та Full System Scanner (6DE7):
        context->PSSetShaderResources(0, 1, &hudHdrSrv);
        context->PSSetShaderResources(1, 1, &zeroSrv);
    } else {
        // Кокпітний тонемап (E894 / 0D43 / 99C2 / DE65):
        if (gameLut) {
            context->PSSetShaderResources(0, 1, &gameLut);
        }
        context->PSSetShaderResources(1, 1, &hudHdrSrv);
        const bool isDofTonemap =
            (psHash == 0xDE65D1AC161643F4ull || psHash == 0xDE65BF04523B41F8ull || hdrSlot == 3);
        if (isDofTonemap) {
            context->PSSetShaderResources(3, 1, &hudHdrSrv);
            context->PSSetShaderResources(2, 1, &zeroSrv);
            context->PSSetShaderResources(4, 1, &zeroSrv);
        } else {
            ID3D11ShaderResourceView* zeroSlots[3] = {zeroSrv, zeroSrv, zeroSrv};
            context->PSSetShaderResources(2, 3, zeroSlots);
        }
    }

    // Спрямовуємо вивід у LdrLayer
    ID3D11RenderTargetView* uiLdrRtv = ldrLayerRtv_.Get();
    context->OMSetRenderTargets(1, &uiLdrRtv, nullptr);

    const D3D11_VIEWPORT vp{0.0f, 0.0f, static_cast<float>(width_), static_cast<float>(height_), 0.0f, 1.0f};
    context->RSSetViewports(1, &vp);
    const D3D11_RECT fullScissor{0, 0, static_cast<LONG>(width_), static_cast<LONG>(height_)};
    context->RSSetScissorRects(1, &fullScissor);

    const FLOAT blendFactor[4] = {1.0f, 1.0f, 1.0f, 1.0f};
    context->OMSetBlendState(toneRgbOnlyBlend_.Get(), blendFactor, 0xFFFFFFFF);
    return true;
}

void UiLayer::endTonemapReissue(ID3D11DeviceContext* context) {
    if (!context || !isTonemapReissuing_) return;
    EvaluatingUpscalerGuard guard;
    isTonemapReissuing_ = false;

    // Відновлюємо оригінальний стан шейдерних ресурсів (t0..t4) та RTV гри
    // (окремий повно-екранний прохід копіювання альфи більше не потрібен, оскільки
    // шейдер композитингу напряму читає HdrLayer.a зі слота t3).
    ID3D11ShaderResourceView* origSrvs[5] = {
        savedToneSrvs_[0].Get(),
        savedToneSrvs_[1].Get(),
        savedToneSrvs_[2].Get(),
        savedToneSrvs_[3].Get(),
        savedToneSrvs_[4].Get()
    };
    context->PSSetShaderResources(0, 5, origSrvs);
    ID3D11Buffer* origExposureCb = savedToneExposureCb_.Get();
    context->PSSetConstantBuffers(2, 1, &origExposureCb);
    context->OMSetBlendState(savedToneBlend_.Get(), savedToneBlendFactor_, savedToneSampleMask_);
    context->RSSetViewports(savedToneViewportCount_, &savedToneViewport_);
    if (savedToneScissorCount_ > 0) {
        context->RSSetScissorRects(savedToneScissorCount_, savedToneScissors_);
    }
    context->OMSetRenderTargets(1, savedToneRtv_.GetAddressOf(), savedToneDsv_.Get());

    savedToneRtv_.Reset();
    savedToneDsv_.Reset();
    for (auto& s : savedToneSrvs_) s.Reset();
    savedToneExposureCb_.Reset();
    savedToneBlend_.Reset();
}

bool UiLayer::beginWeaponsTonemapReissue(ID3D11DeviceContext* context,
                                         ID3D11ShaderResourceView* gameLut,
                                         ID3D11Buffer* gameExposureCb,
                                         int hdrSlot,
                                         uint64_t psHash) {
    if (!context || !weaponsState_.dirty || !weaponsHdrSrv_ ||
        !toneRgbOnlyBlend_ || isTonemapReissuing_ || isWeaponsTonemapReissuing_ ||
        g_uiLayerFaultBudget.isTripped()) {
        return false;
    }
    if (!ensureWeaponsLdrLayer()) return false;
    weaponsHdrIdleSlot_.markUsed();
    weaponsLdrIdleSlot_.markUsed();
    EvaluatingUpscalerGuard guard;
    isWeaponsTonemapReissuing_ = true;

    savedToneViewportCount_ = 1;
    context->RSGetViewports(&savedToneViewportCount_, &savedToneViewport_);
    savedToneScissorCount_ = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
    context->RSGetScissorRects(&savedToneScissorCount_, savedToneScissors_);
    context->OMGetRenderTargets(1, savedToneRtv_.GetAddressOf(), savedToneDsv_.GetAddressOf());
    for (int i = 0; i < 5; ++i) {
        context->PSGetShaderResources(static_cast<UINT>(i), 1, savedToneSrvs_[i].GetAddressOf());
    }
    context->PSGetConstantBuffers(2, 1, savedToneExposureCb_.GetAddressOf());
    context->OMGetBlendState(savedToneBlend_.GetAddressOf(), savedToneBlendFactor_, &savedToneSampleMask_);

    if (gameExposureCb) {
        context->PSSetConstantBuffers(2, 1, &gameExposureCb);
    }

    ID3D11ShaderResourceView* weapHdrSrv = weaponsHdrSrv_.Get();
    ID3D11ShaderResourceView* zeroSrv = zeroBloomSrv_.Get();

    if (hdrSlot == 0) {
        context->PSSetShaderResources(0, 1, &weapHdrSrv);
        context->PSSetShaderResources(1, 1, &zeroSrv);
    } else {
        if (gameLut) {
            context->PSSetShaderResources(0, 1, &gameLut);
        }
        context->PSSetShaderResources(1, 1, &weapHdrSrv);
        const bool isDofTonemap =
            (psHash == 0xDE65D1AC161643F4ull || psHash == 0xDE65BF04523B41F8ull || hdrSlot == 3);
        if (isDofTonemap) {
            context->PSSetShaderResources(3, 1, &weapHdrSrv);
            context->PSSetShaderResources(2, 1, &zeroSrv);
            context->PSSetShaderResources(4, 1, &zeroSrv);
        } else {
            ID3D11ShaderResourceView* zeroSlots[3] = {zeroSrv, zeroSrv, zeroSrv};
            context->PSSetShaderResources(2, 3, zeroSlots);
        }
    }

    ID3D11RenderTargetView* outRtv = weaponsLdrRtv_.Get();
    context->OMSetRenderTargets(1, &outRtv, nullptr);

    const D3D11_VIEWPORT vp{0.0f, 0.0f, static_cast<float>(width_), static_cast<float>(height_), 0.0f, 1.0f};
    context->RSSetViewports(1, &vp);
    const D3D11_RECT fullScissor{0, 0, static_cast<LONG>(width_), static_cast<LONG>(height_)};
    context->RSSetScissorRects(1, &fullScissor);

    const FLOAT blendFactor[4] = {1.0f, 1.0f, 1.0f, 1.0f};
    context->OMSetBlendState(toneRgbOnlyBlend_.Get(), blendFactor, 0xFFFFFFFF);
    return true;
}

void UiLayer::endWeaponsTonemapReissue(ID3D11DeviceContext* context) {
    if (!context || !isWeaponsTonemapReissuing_) return;
    EvaluatingUpscalerGuard guard;
    isWeaponsTonemapReissuing_ = false;

    ID3D11ShaderResourceView* origSrvs[5] = {
        savedToneSrvs_[0].Get(),
        savedToneSrvs_[1].Get(),
        savedToneSrvs_[2].Get(),
        savedToneSrvs_[3].Get(),
        savedToneSrvs_[4].Get()
    };
    context->PSSetShaderResources(0, 5, origSrvs);
    ID3D11Buffer* origExposureCb = savedToneExposureCb_.Get();
    context->PSSetConstantBuffers(2, 1, &origExposureCb);
    context->OMSetBlendState(savedToneBlend_.Get(), savedToneBlendFactor_, savedToneSampleMask_);
    context->RSSetViewports(savedToneViewportCount_, &savedToneViewport_);
    if (savedToneScissorCount_ > 0) {
        context->RSSetScissorRects(savedToneScissorCount_, savedToneScissors_);
    }
    context->OMSetRenderTargets(1, savedToneRtv_.GetAddressOf(), savedToneDsv_.Get());

    savedToneRtv_.Reset();
    savedToneDsv_.Reset();
    for (auto& s : savedToneSrvs_) s.Reset();
    savedToneExposureCb_.Reset();
    savedToneBlend_.Reset();

    weaponsState_.markTonemapped();
}

namespace {

bool matchesDevice(ID3D11DeviceChild* child, ID3D11Device* expectedDevice) {
    if (!child || !expectedDevice) return false;
    Microsoft::WRL::ComPtr<ID3D11Device> dev;
    child->GetDevice(&dev);
    return dev && dev.Get() == expectedDevice;
}

} // namespace

void UiLayer::updateCompositeConstants(ID3D11DeviceContext* context, UINT outputWidth, UINT outputHeight, bool debugView, float sharpenStrength, float ditherScale, uint32_t ditherFrame, bool ditherIsSrgb, UINT dirtyOriginX, UINT dirtyOriginY, UINT dirtyLimitX, UINT dirtyLimitY) {
    uint32_t visorMode = 0u;
    if (visorLdrSrv_ != nullptr && cleanLdrSrv_ != nullptr) {
        visorMode = (visorW_ > 0u && visorW_ == outputWidth && visorH_ == outputHeight) ? 2u : 1u;
    }
    const TonemapTuning t = tonemapTuning_;
    const float clampedSharpen = std::clamp(sharpenStrength, 0.0f, 1.0f);
    const uint32_t effDitherFrame = (ditherScale > 0.0f) ? (ditherFrame & 63u) : 0u;
    const bool effDitherSrgb = (ditherScale > 0.0f) && ditherIsSrgb;
    const bool effHasWeapons = hasWeaponsLayer();

    CompositeCbData cb{};
    cb.outputWidth = outputWidth;
    cb.outputHeight = outputHeight;
    cb.hasMultiply = hasMultiplyDraws_ ? 1u : 0u;
    cb.debugView = debugView ? 1u : 0u;
    cb.visorMode = visorMode;
    cb.bgBrightness = t.bgBrightness;
    cb.bgGamma = t.bgGamma;
    cb.uiBrightness = t.uiBrightness;
    cb.uiGamma = t.uiGamma;
    cb.bgAttenGamma = t.bgAttenGamma;
    cb.sharpenStrength = clampedSharpen;
    cb.skipBlackFloor = hasHdrDraws_ ? 0u : 1u;
    cb.ditherScale = ditherScale;
    cb.ditherFrame = effDitherFrame;
    cb.ditherIsSrgb = effDitherSrgb ? 1u : 0u;
    cb.hasHdrUi = hasHdrDraws_ ? 1u : 0u;
    cb.hasWeaponsLayer = effHasWeapons ? 1u : 0u;
    cb.dirtyOriginX = dirtyOriginX;
    cb.dirtyOriginY = dirtyOriginY;
    cb.dirtyLimitX = dirtyLimitX;
    cb.dirtyLimitY = dirtyLimitY;
    compositeCbCache_.upload(context, constantBuffer_.Get(), cb,
                             Config::instance().cbUploadCacheEnabled);
}

bool UiLayer::composite(ID3D11DeviceContext* context,
                        ID3D11ShaderResourceView* worldReconstruction,
                        ID3D11UnorderedAccessView* backbufferUav,
                        UINT outputWidth, UINT outputHeight,
                        bool debugView,
                        float sharpenStrength,
                        bool dither8Bit,
                        uint32_t ditherFrame) {
    if (g_uiLayerFaultBudget.isTripped()) return false;
    struct CompositeCtx {
        UiLayer* self;
        ID3D11DeviceContext* context;
        ID3D11ShaderResourceView* worldReconstruction;
        ID3D11UnorderedAccessView* backbufferUav;
        UINT outputWidth;
        UINT outputHeight;
        bool debugView;
        float sharpenStrength;
        bool dither8Bit;
        uint32_t ditherFrame;
        bool result;
    } callCtx{
        this, context, worldReconstruction, backbufferUav,
        outputWidth, outputHeight, debugView, sharpenStrength,
        dither8Bit, ditherFrame, false
    };
    const bool ok = edpe::runWithSehBudget(
        g_uiLayerFaultBudget,
        [](void* raw) {
            auto* c = static_cast<CompositeCtx*>(raw);
            c->result = c->self->compositeImpl(
                c->context, c->worldReconstruction, c->backbufferUav,
                c->outputWidth, c->outputHeight, c->debugView,
                c->sharpenStrength, c->dither8Bit, c->ditherFrame);
        },
        &callCtx,
        &logUiLayerFault);
    return ok && callCtx.result;
}

bool UiLayer::compositeImpl(ID3D11DeviceContext* context,
                            ID3D11ShaderResourceView* worldReconstruction,
                            ID3D11UnorderedAccessView* backbufferUav,
                            UINT outputWidth, UINT outputHeight,
                            bool debugView,
                            float sharpenStrength,
                            bool dither8Bit,
                            uint32_t ditherFrame) {
    if (!context || !worldReconstruction || !backbufferUav || !compositeCs_ || !device_) return false;
    if (debugView && (!ensureHdrLayer(context) || !ensureLdrLayer(context))) return false;
    if (hasHdrDraws_ && (!hdrLayerSrv_ || !ldrLayerSrv_)) return false;
    if (hasMultiplyDraws_ && !multLayerSrv_) return false;
    if (hasHdrDraws_ || debugView) {
        hdrLayerIdleSlot_.markUsed();
        ldrLayerIdleSlot_.markUsed();
    }
    if (hasMultiplyDraws_) multLayerIdleSlot_.markUsed();
    if (hasWeaponsLayer()) weaponsLdrIdleSlot_.markUsed();
    if (!matchesDevice(context, device_.Get()) ||
        !matchesDevice(worldReconstruction, device_.Get()) ||
        !matchesDevice(backbufferUav, device_.Get())) {
        return false;
    }
    EvaluatingUpscalerGuard guard;

    float ditherScale = 0.0f;
    if (dither8Bit && !debugView) {
        D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
        backbufferUav->GetDesc(&uavDesc);
        if (isEightBitUnormLdrFormat(static_cast<uint32_t>(uavDesc.Format))) {
            ditherScale = 1.0f / 255.0f;
        }
    }

    // Усуваємо D3D11 RTV/UAV hazard: якщо цільова текстура прив'язана як OM RTV,
    // тимчасово відв'язуємо RTV перед прив'язкою CS UAV.
    Microsoft::WRL::ComPtr<ID3D11RenderTargetView> prevRtv;
    Microsoft::WRL::ComPtr<ID3D11DepthStencilView> prevDsv;
    context->OMGetRenderTargets(1, prevRtv.GetAddressOf(), prevDsv.GetAddressOf());
    if (prevRtv || prevDsv) {
        ID3D11RenderTargetView* nullRtv = nullptr;
        context->OMSetRenderTargets(1, &nullRtv, nullptr);
    }

    // Determine whether localized dirty-rect tile-bounds dispatch is safe.
    const float clampedSharpen = std::clamp(sharpenStrength, 0.0f, 1.0f);
    const bool hasVisor = (visorLdrSrv_ != nullptr && cleanLdrSrv_ != nullptr);
    uint32_t dirtyMinX = 0u, dirtyMinY = 0u, dirtyMaxX = outputWidth, dirtyMaxY = outputHeight;
    bool useLocalized =
        Config::instance().localizedUiScissorEnabled &&
        !debugView &&
        clampedSharpen <= 1e-4f &&
        ditherScale <= 0.0f &&
        !hasVisor &&
        !hasWeaponsLayer() &&
        dirtyRect_.resolveLocalizedBounds(outputWidth, outputHeight,
                                          dirtyMinX, dirtyMinY, dirtyMaxX, dirtyMaxY);

    if (useLocalized) {
        Microsoft::WRL::ComPtr<ID3D11Resource> worldRes;
        Microsoft::WRL::ComPtr<ID3D11Resource> uavRes;
        worldReconstruction->GetResource(&worldRes);
        backbufferUav->GetResource(&uavRes);
        if (!worldRes || !uavRes) {
            useLocalized = false;
        } else if (worldRes.Get() != uavRes.Get()) {
            Microsoft::WRL::ComPtr<ID3D11Texture2D> worldTex;
            Microsoft::WRL::ComPtr<ID3D11Texture2D> uavTex;
            if (SUCCEEDED(worldRes.As(&worldTex)) && SUCCEEDED(uavRes.As(&uavTex)) && worldTex && uavTex) {
                D3D11_TEXTURE2D_DESC wd{};
                D3D11_TEXTURE2D_DESC ud{};
                worldTex->GetDesc(&wd);
                uavTex->GetDesc(&ud);
                if (wd.Width == ud.Width && wd.Height == ud.Height && wd.Format == ud.Format &&
                    wd.MipLevels == ud.MipLevels && wd.ArraySize == ud.ArraySize &&
                    wd.SampleDesc.Count == ud.SampleDesc.Count) {
                    context->CopyResource(uavRes.Get(), worldRes.Get());
                } else {
                    useLocalized = false;
                }
            } else {
                useLocalized = false;
            }
        }
        if (!useLocalized) {
            dirtyMinX = 0u;
            dirtyMinY = 0u;
            dirtyMaxX = outputWidth;
            dirtyMaxY = outputHeight;
        }
    }
    lastCompositeUsedLocalizedScissor_ = useLocalized;

    // Оновлюємо константи композитингу
    updateCompositeConstants(context, outputWidth, outputHeight, debugView, sharpenStrength, ditherScale, ditherFrame, false,
                             useLocalized ? dirtyMinX : 0u,
                             useLocalized ? dirtyMinY : 0u,
                             useLocalized ? dirtyMaxX : outputWidth,
                             useLocalized ? dirtyMaxY : outputHeight);

    // Біндимо ресурси (t0 = world, t1 = ldrUi, t2 = mult, t3 = hdrUi, t4 = visorLdr, t5 = cleanLdr, t6 = weaponsLdr)
    ID3D11ShaderResourceView* srvs[7] = {
        worldReconstruction,
        ldrLayerSrv_.Get(),
        multLayerSrv_.Get(),
        hdrLayerSrv_.Get(),
        visorLdrSrv_.Get(),
        cleanLdrSrv_.Get(),
        hasWeaponsLayer() ? weaponsLdrSrv_.Get() : nullptr
    };
    context->CSSetShaderResources(0, 7, srvs);
    ID3D11SamplerState* smp = visorSampler_.Get();
    context->CSSetSamplers(0, 1, &smp);
    context->CSSetUnorderedAccessViews(0, 1, &backbufferUav, nullptr);
    context->CSSetConstantBuffers(0, 1, constantBuffer_.GetAddressOf());
    context->CSSetShader(compositeCs_.Get(), nullptr, 0);

    // Запуск обчислювальної сітки 32x8 (обрізаний tile-bounds при локальному dirty rect)
    const UINT dispatchW = useLocalized ? (dirtyMaxX - dirtyMinX) : outputWidth;
    const UINT dispatchH = useLocalized ? (dirtyMaxY - dirtyMinY) : outputHeight;
    const UINT groupsX = (dispatchW + 31u) / 32u;
    const UINT groupsY = (dispatchH + 7u) / 8u;
    context->Dispatch(groupsX, groupsY, 1);

    // Розбіндинг
    ID3D11ShaderResourceView* nullSrvs[7] = {nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr};
    ID3D11SamplerState* nullSmp = nullptr;
    ID3D11UnorderedAccessView* nullUav = nullptr;
    context->CSSetShaderResources(0, 7, nullSrvs);
    context->CSSetSamplers(0, 1, &nullSmp);
    context->CSSetUnorderedAccessViews(0, 1, &nullUav, nullptr);

    if (prevRtv || prevDsv) {
        context->OMSetRenderTargets(1, prevRtv.GetAddressOf(), prevDsv.Get());
    }
    return true;
}

bool UiLayer::compositeToRtv(ID3D11DeviceContext* context,
                             ID3D11ShaderResourceView* worldReconstruction,
                             ID3D11RenderTargetView* targetRtv,
                             UINT outputWidth, UINT outputHeight,
                             bool debugView,
                             bool callerRestoresState,
                             float sharpenStrength,
                             bool dither8Bit,
                             uint32_t ditherFrame) {
    if (g_uiLayerFaultBudget.isTripped()) return false;
    struct CompositeToRtvCtx {
        UiLayer* self;
        ID3D11DeviceContext* context;
        ID3D11ShaderResourceView* worldReconstruction;
        ID3D11RenderTargetView* targetRtv;
        UINT outputWidth;
        UINT outputHeight;
        bool debugView;
        bool callerRestoresState;
        float sharpenStrength;
        bool dither8Bit;
        uint32_t ditherFrame;
        bool result;
    } callCtx{
        this, context, worldReconstruction, targetRtv,
        outputWidth, outputHeight, debugView, callerRestoresState,
        sharpenStrength, dither8Bit, ditherFrame, false
    };
    const bool ok = edpe::runWithSehBudget(
        g_uiLayerFaultBudget,
        [](void* raw) {
            auto* c = static_cast<CompositeToRtvCtx*>(raw);
            c->result = c->self->compositeToRtvImpl(
                c->context, c->worldReconstruction, c->targetRtv,
                c->outputWidth, c->outputHeight, c->debugView,
                c->callerRestoresState, c->sharpenStrength, c->dither8Bit, c->ditherFrame);
        },
        &callCtx,
        &logUiLayerFault);
    return ok && callCtx.result;
}

bool UiLayer::compositeToRtvImpl(ID3D11DeviceContext* context,
                                 ID3D11ShaderResourceView* worldReconstruction,
                                 ID3D11RenderTargetView* targetRtv,
                                 UINT outputWidth, UINT outputHeight,
                                 bool debugView,
                                 bool callerRestoresState,
                                 float sharpenStrength,
                                 bool dither8Bit,
                                 uint32_t ditherFrame) {
    if (!context || !worldReconstruction || !targetRtv ||
        !coverageVs_ || !compositePs_ || !device_) {
        return false;
    }
    if (debugView && (!ensureHdrLayer(context) || !ensureLdrLayer(context))) return false;
    if (hasHdrDraws_ && (!hdrLayerSrv_ || !ldrLayerSrv_)) return false;
    if (hasMultiplyDraws_ && !multLayerSrv_) return false;
    if (hasHdrDraws_ || debugView) {
        hdrLayerIdleSlot_.markUsed();
        ldrLayerIdleSlot_.markUsed();
    }
    if (hasMultiplyDraws_) multLayerIdleSlot_.markUsed();
    if (hasWeaponsLayer()) weaponsLdrIdleSlot_.markUsed();
    if (!matchesDevice(context, device_.Get()) ||
        !matchesDevice(worldReconstruction, device_.Get()) ||
        !matchesDevice(targetRtv, device_.Get())) {
        return false;
    }
    EvaluatingUpscalerGuard guard;

    float ditherScale = 0.0f;
    bool ditherIsSrgb = false;
    if (dither8Bit && !debugView) {
        D3D11_RENDER_TARGET_VIEW_DESC rtvDesc{};
        targetRtv->GetDesc(&rtvDesc);
        uint32_t fmt = static_cast<uint32_t>(rtvDesc.Format);
        if (fmt == 0u) {
            Microsoft::WRL::ComPtr<ID3D11Resource> res;
            targetRtv->GetResource(&res);
            Microsoft::WRL::ComPtr<ID3D11Texture2D> tex;
            if (res && SUCCEEDED(res.As(&tex)) && tex) {
                D3D11_TEXTURE2D_DESC td{};
                tex->GetDesc(&td);
                fmt = static_cast<uint32_t>(td.Format);
            }
        }
        if (isEightBitUnormLdrFormat(fmt)) {
            ditherScale = 1.0f / 255.0f;
            ditherIsSrgb = isSrgbLdrFormat(fmt);
        }
    }

    updateCompositeConstants(context, outputWidth, outputHeight, debugView, sharpenStrength, ditherScale, ditherFrame, ditherIsSrgb);

    Microsoft::WRL::ComPtr<ID3D11RenderTargetView> origRtv;
    Microsoft::WRL::ComPtr<ID3D11DepthStencilView> origDsv;
    Microsoft::WRL::ComPtr<ID3D11VertexShader> origVs;
    Microsoft::WRL::ComPtr<ID3D11PixelShader> origPs;
    Microsoft::WRL::ComPtr<ID3D11GeometryShader> origGs;
    Microsoft::WRL::ComPtr<ID3D11InputLayout> origLayout;
    D3D11_PRIMITIVE_TOPOLOGY origTopo = D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;
    Microsoft::WRL::ComPtr<ID3D11BlendState> origBlend;
    FLOAT origBlendFactor[4]{};
    UINT origSampleMask = 0xFFFFFFFF;
    Microsoft::WRL::ComPtr<ID3D11DepthStencilState> origDs;
    UINT origStencilRef = 0;
    Microsoft::WRL::ComPtr<ID3D11RasterizerState> origRs;
    D3D11_VIEWPORT origVp{};
    UINT origVpCount = 1;
    ID3D11ShaderResourceView* origSrvs[7]{};
    Microsoft::WRL::ComPtr<ID3D11SamplerState> origSampler;
    Microsoft::WRL::ComPtr<ID3D11Buffer> origPsCb0;

    if (!callerRestoresState) {
        context->OMGetRenderTargets(1, origRtv.GetAddressOf(), origDsv.GetAddressOf());
        context->VSGetShader(origVs.GetAddressOf(), nullptr, nullptr);
        context->PSGetShader(origPs.GetAddressOf(), nullptr, nullptr);
        context->GSGetShader(origGs.GetAddressOf(), nullptr, nullptr);
        context->IAGetInputLayout(origLayout.GetAddressOf());
        context->IAGetPrimitiveTopology(&origTopo);
        context->OMGetBlendState(origBlend.GetAddressOf(), origBlendFactor, &origSampleMask);
        context->OMGetDepthStencilState(origDs.GetAddressOf(), &origStencilRef);
        context->RSGetState(origRs.GetAddressOf());
        context->RSGetViewports(&origVpCount, &origVp);
        context->PSGetShaderResources(0, 7, origSrvs);
        context->PSGetSamplers(0, 1, origSampler.GetAddressOf());
        context->PSGetConstantBuffers(0, 1, origPsCb0.GetAddressOf());
    }

    const D3D11_VIEWPORT vp{0.0f, 0.0f, static_cast<float>(outputWidth), static_cast<float>(outputHeight), 0.0f, 1.0f};
    context->RSSetViewports(1, &vp);
    context->RSSetState(nullptr);
    const FLOAT blendFactor[4] = {1.0f, 1.0f, 1.0f, 1.0f};
    context->OMSetBlendState(toneRgbOnlyBlend_.Get(), blendFactor, 0xFFFFFFFF);
    if (noDepthState_) {
        context->OMSetDepthStencilState(noDepthState_.Get(), 0);
    }
    context->OMSetRenderTargets(1, &targetRtv, nullptr);
    context->IASetInputLayout(nullptr);
    context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    context->VSSetShader(coverageVs_.Get(), nullptr, 0);
    context->PSSetShader(compositePs_.Get(), nullptr, 0);
    context->GSSetShader(nullptr, nullptr, 0);

    ID3D11ShaderResourceView* srvs[7] = {
        worldReconstruction,
        ldrLayerSrv_.Get(),
        multLayerSrv_.Get(),
        hdrLayerSrv_.Get(),
        visorLdrSrv_.Get(),
        cleanLdrSrv_.Get(),
        hasWeaponsLayer() ? weaponsLdrSrv_.Get() : nullptr
    };
    context->PSSetShaderResources(0, 7, srvs);
    ID3D11SamplerState* smp = visorSampler_.Get();
    context->PSSetSamplers(0, 1, &smp);
    ID3D11Buffer* cb0 = constantBuffer_.Get();
    context->PSSetConstantBuffers(0, 1, &cb0);

    context->Draw(3, 0);

    if (!callerRestoresState) {
        ID3D11ShaderResourceView* nullSrvs[7] = {nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr};
        context->PSSetShaderResources(0, 7, nullSrvs);
        ID3D11RenderTargetView* nullRtv = nullptr;
        context->OMSetRenderTargets(1, &nullRtv, nullptr);
        context->PSSetShaderResources(0, 7, origSrvs);
        for (int i = 0; i < 7; ++i) {
            if (origSrvs[i]) origSrvs[i]->Release();
        }
        ID3D11SamplerState* restoreSmp = origSampler.Get();
        context->PSSetSamplers(0, 1, &restoreSmp);
        ID3D11Buffer* restoreCb0 = origPsCb0.Get();
        context->PSSetConstantBuffers(0, 1, &restoreCb0);
        context->VSSetShader(origVs.Get(), nullptr, 0);
        context->PSSetShader(origPs.Get(), nullptr, 0);
        context->GSSetShader(origGs.Get(), nullptr, 0);
        context->IASetInputLayout(origLayout.Get());
        context->IASetPrimitiveTopology(origTopo);
        context->RSSetState(origRs.Get());
        if (origVpCount > 0) {
            context->RSSetViewports(origVpCount, &origVp);
        }
        context->OMSetBlendState(origBlend.Get(), origBlendFactor, origSampleMask);
        context->OMSetDepthStencilState(origDs.Get(), origStencilRef);
        context->OMSetRenderTargets(1, origRtv.GetAddressOf(), origDsv.Get());
    } else {
        // Гарантуємо відв'язування t6 (weaponsLdrSrv_), навіть якщо caller відновлює лише t0..t5.
        ID3D11ShaderResourceView* nullT6 = nullptr;
        context->PSSetShaderResources(6, 1, &nullT6);
    }

    return true;
}

} // namespace edpe
