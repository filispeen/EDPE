#pragma once

namespace edpe {

// HLSL shaders for pure D3D11 first-person weapon/viewmodel motion capture:
//   - kWeaponStreamOutShader: pass-through GS for Stream-Output capture of post-VS clip positions
//   - kWeaponMotionRasterShader: rasterizes matched (curClip, prevClip) Buffer<float4> streams into
//     WeaponMotion (R16G16B16A16_FLOAT):
//       xy = prev - cur in render pixels (+Y down, jitter delta stripped when viewmodel jittered)
//       z  = canonicalDepth = saturate(rawDepth * worldNear / weaponNear)
//       w  = coverageTag (1.0 = weapon/cockpit, 2.0 = auto t33+t38 / ship, 3.0 = known skinned character)
inline constexpr char kWeaponMotionRasterShader[] = R"(
// vkd3d-shader (Wine/Proton) lacks SM4 isfinite; NaN/Inf fail this compare. Works for scalars and vectors.
#define isfinite(x) (abs(x) <= 3.402823e38)
// Per-draw metadata is passed via StructuredBuffer<WeaponDrawMeta> (t3) indexed by a
// per-instance R32_UINT vertex buffer element (DRAW_INDEX, D3D11_INPUT_PER_INSTANCE_DATA, step=1)
// with DrawInstanced(drawVerts, 1, 0, drawIdx). This avoids per-draw Map(WRITE_DISCARD), works on
// D3D11.0 and DXVK (unlike VSSetConstantBuffers1 256B alignment), and sidesteps SM 5.0
// SV_InstanceID ignoring StartInstanceLocation.
cbuffer WeaponMotionConstants : register(b0) {
    float4 frameParams;   // x: width, y: height, z: worldNear, w: hasSceneDepth (0 or 1)
};
struct WeaponDrawMeta {
    uint curBaseVert;
    uint prevBaseVert;
    float nearDenom;
    float coverageTag;    // 1.0=weapon/cockpit, 2.0=t33+t38/ship, 3.0=knownSkinnedNpc
    float jitterDeltaX;   // jitterNowX - jitterPrevX
    float jitterDeltaY;   // jitterNowY - jitterPrevY
    float stripJitter;    // 0 or 1
    float pad0;
};
Buffer<float4> curSoBuf : register(t0);
Buffer<float4> prevSoBuf : register(t1);
Texture2D<float> sceneDepth : register(t2);
StructuredBuffer<WeaponDrawMeta> drawMetaBuf : register(t3);

struct VSOut {
    float4 pos      : SV_Position;
    float4 curClip  : TEXCOORD0;
    float4 prevClip : TEXCOORD1;
    nointerpolation uint drawIdx : TEXCOORD2;
};

VSOut vs_main(uint vid : SV_VertexID, uint drawIdx : DRAW_INDEX) {
    VSOut o = (VSOut)0;
    WeaponDrawMeta meta = drawMetaBuf[drawIdx];
    o.drawIdx = drawIdx;
    uint triBase = (vid / 3u) * 3u;
    uint corner = vid - triBase;

    float4 curC0 = curSoBuf.Load(int(meta.curBaseVert + triBase + 0u));
    float4 curC1 = curSoBuf.Load(int(meta.curBaseVert + triBase + 1u));
    float4 curC2 = curSoBuf.Load(int(meta.curBaseVert + triBase + 2u));
    float4 prevC0 = prevSoBuf.Load(int(meta.prevBaseVert + triBase + 0u));
    float4 prevC1 = prevSoBuf.Load(int(meta.prevBaseVert + triBase + 1u));
    float4 prevC2 = prevSoBuf.Load(int(meta.prevBaseVert + triBase + 2u));

    // 1. Finite check across all 3 vertices first.
    if (!all(isfinite(curC0)) || !all(isfinite(curC1)) || !all(isfinite(curC2)) ||
        !all(isfinite(prevC0)) || !all(isfinite(prevC1)) || !all(isfinite(prevC2))) {
        o.pos = float4(0.0, 0.0, 0.0, 0.0);
        return o;
    }

    float4 myCur = (corner == 0u) ? curC0 : ((corner == 1u) ? curC1 : curC2);
    float4 myPrev = (corner == 0u) ? prevC0 : ((corner == 1u) ? prevC1 : prevC2);

    // 2. Near-plane bypass (reversed-Z: 0 <= z <= w).
    if (curC0.w <= 1e-4 || curC1.w <= 1e-4 || curC2.w <= 1e-4 ||
        prevC0.w <= 1e-4 || prevC1.w <= 1e-4 || prevC2.w <= 1e-4 ||
        curC0.z > curC0.w || curC1.z > curC1.w || curC2.z > curC2.w ||
        prevC0.z > prevC0.w || prevC1.z > prevC1.w || prevC2.z > prevC2.w) {
        o.pos = myCur;
        o.curClip = myCur;
        o.prevClip = myPrev;
        return o;
    }

    // 3. Screen-space triangle deformation & mismatched-draw rejection.
    float2 curNdc0 = curC0.xy / curC0.w;
    float2 curNdc1 = curC1.xy / curC1.w;
    float2 curNdc2 = curC2.xy / curC2.w;
    float2 prevNdc0 = prevC0.xy / prevC0.w;
    float2 prevNdc1 = prevC1.xy / prevC1.w;
    float2 prevNdc2 = prevC2.xy / prevC2.w;

    float2 curPx0 = float2((curNdc0.x + 1.0) * 0.5 * frameParams.x, (1.0 - curNdc0.y) * 0.5 * frameParams.y);
    float2 curPx1 = float2((curNdc1.x + 1.0) * 0.5 * frameParams.x, (1.0 - curNdc1.y) * 0.5 * frameParams.y);
    float2 curPx2 = float2((curNdc2.x + 1.0) * 0.5 * frameParams.x, (1.0 - curNdc2.y) * 0.5 * frameParams.y);
    float2 prevPx0 = float2((prevNdc0.x + 1.0) * 0.5 * frameParams.x, (1.0 - prevNdc0.y) * 0.5 * frameParams.y);
    float2 prevPx1 = float2((prevNdc1.x + 1.0) * 0.5 * frameParams.x, (1.0 - prevNdc1.y) * 0.5 * frameParams.y);
    float2 prevPx2 = float2((prevNdc2.x + 1.0) * 0.5 * frameParams.x, (1.0 - prevNdc2.y) * 0.5 * frameParams.y);

    float curE0 = length(curPx1 - curPx0);
    float curE1 = length(curPx2 - curPx1);
    float curE2 = length(curPx0 - curPx2);
    float prevE0 = length(prevPx1 - prevPx0);
    float prevE1 = length(prevPx2 - prevPx1);
    float prevE2 = length(prevPx0 - prevPx2);

    float maxEdgeDelta = max(abs(prevE0 - curE0), max(abs(prevE1 - curE1), abs(prevE2 - curE2)));
    if (maxEdgeDelta > 0.20 * max(frameParams.x, frameParams.y)) {
        o.pos = float4(0.0, 0.0, 0.0, 0.0);
        return o;
    }

    float curPerim = curE0 + curE1 + curE2;
    float prevPerim = prevE0 + prevE1 + prevE2;
    if (curPerim > 1e-3) {
        float perimRatio = prevPerim / max(curPerim, 1e-3);
        if (perimRatio < 0.15 || perimRatio > 6.0) {
            o.pos = float4(0.0, 0.0, 0.0, 0.0);
            return o;
        }
    }

    if (meta.coverageTag > 1.5) {
        float2 mv0 = prevPx0 - curPx0;
        float2 mv1 = prevPx1 - curPx1;
        float2 mv2 = prevPx2 - curPx2;
        float maxMvSpread = max(length(mv0 - mv1), max(length(mv1 - mv2), length(mv2 - mv0)));
        if (maxMvSpread > max(64.0, 0.045 * frameParams.y)) {
            o.pos = float4(0.0, 0.0, 0.0, 0.0);
            return o;
        }
    }

    o.pos = myCur;
    o.curClip = myCur;
    o.prevClip = myPrev;
    return o;
}

struct PSOut {
    float4 color : SV_Target;
    float depth : SV_Depth;
};

PSOut ps_main(VSOut pin) {
    WeaponDrawMeta meta = drawMetaBuf[pin.drawIdx];
    bool validW = (pin.curClip.w > 1e-6 && pin.prevClip.w > 1e-6);
    float2 curNdc  = pin.curClip.xy / max(pin.curClip.w, 1e-6);
    float2 prevNdc = pin.prevClip.xy / max(pin.prevClip.w, 1e-6);

    float2 curPx  = float2((curNdc.x  + 1.0) * 0.5 * frameParams.x, (1.0 - curNdc.y)  * 0.5 * frameParams.y);
    float2 prevPx = float2((prevNdc.x + 1.0) * 0.5 * frameParams.x, (1.0 - prevNdc.y) * 0.5 * frameParams.y);
    // Compute screen-space derivatives (including depth gradient) before any discard.
    float rawDepth = saturate(pin.pos.z);
    float dGrad = abs(ddx(rawDepth)) + abs(ddy(rawDepth));
    float2 dPrevX = ddx(prevPx);
    float2 dPrevY = ddy(prevPx);
    float det = dPrevX.x * dPrevY.y - dPrevX.y * dPrevY.x;
    float lenX = length(dPrevX);
    float lenY = length(dPrevY);
    // Reject mirrored left/right draw swaps (det < 0) and extreme mesh distortion,
    // using rotation-invariant Jacobian column lengths so fast weapon/hand rotations are preserved.
    if (!validW || !isfinite(det) || !isfinite(lenX) || !isfinite(lenY) ||
        det < 0.02 || det > 25.0 || lenX < 0.05 || lenX > 12.0 || lenY < 0.05 || lenY > 12.0) {
        discard;
    }
    float relErr = 0.0;
    if (frameParams.w > 0.5) {
        float sceneD = sceneDepth.Load(int3(int2(pin.pos.xy), 0));
        float depthErr = abs(rawDepth - sceneD);
        float depthBase = max(rawDepth, sceneD);
        float depthTol = 0.0;
        if (meta.coverageTag > 1.5) {
            depthTol = (rawDepth < sceneD)
                ? max(1e-7, min(max(0.0001 * depthBase, dGrad * 0.2), 0.0003 * depthBase))
                : max(1e-7, min(max(0.0005 * depthBase, dGrad * 0.5), 0.0015 * depthBase));
        } else {
            depthTol = max(1e-7, min(max(0.01 * depthBase, dGrad * 2.0), 0.05 * depthBase));
        }
        if (!(sceneD > 0.0) || !isfinite(sceneD) || depthErr > depthTol) {
            discard;
        }
        float rankDenom = (meta.coverageTag > 1.5) ? max(0.0015 * sceneD, 1e-7) : max(0.05 * sceneD, 1e-7);
        relErr = saturate(depthErr / rankDenom);
    }
    float2 mv = prevPx - curPx;
    if (meta.stripJitter > 0.5) {
        mv += float2(meta.jitterDeltaX, meta.jitterDeltaY);
    }
    mv = all(isfinite(mv)) ? clamp(mv, -65504.0, 65504.0) : float2(0.0, 0.0);

    float nearScale = (meta.nearDenom > 1e-6) ? (frameParams.z / meta.nearDenom) : 1.0;
    float canonicalDepth = saturate(rawDepth * nearScale);

    float coverageTag = (meta.coverageTag > 0.5) ? meta.coverageTag : 1.0;

    PSOut o;
    o.color = float4(mv.x, mv.y, canonicalDepth, coverageTag);
    o.depth = (frameParams.w > 0.5) ? saturate(1.0 - relErr * 0.9) : rawDepth;
    return o;
}
)";

} // namespace edpe
