#pragma once

#include "gbuffer_inputs.h"

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace edpe {

// Portable CPU reference logic and dispatch gate for Phase 18.3b GBufferUnpackPass.
// Converts DXBC-verified Cobra 4.5.x 4-MRT G-Buffer texels into canonical linear/world-space
// textures for Neural Rendering (user-staged nvngx_dlssnr.dll / future sl.dlss_nr) without
// leaking any D3D11/D3D12/NGX headers.

struct GBufferUnpackParams {
    bool enabled = false;
    bool transformNormalsToWorld = true;
    // Row-major 3x4 upper-left camera basis from SceneCbLayout (EliteCamera::worldFromView).
    // Defaults to identity (view-space == world-space).
    float worldFromView[12] = {
        1.0f, 0.0f, 0.0f, 0.0f,
        0.0f, 1.0f, 0.0f, 0.0f,
        0.0f, 0.0f, 1.0f, 0.0f,
    };
};

struct GBufferUnpackGateResult {
    bool shouldRun = false;
    const char* skipReason = "";
};

struct UnpackedGBufferPixel {
    float normalX = 0.0f;
    float normalY = 0.0f;
    float normalZ = 1.0f;
    float perceptualRoughness = 1.0f;
    float linearRoughness = 1.0f;
    float albedoR = 0.0f;
    float albedoG = 0.0f;
    float albedoB = 0.0f;
    float albedoA = 0.0f;
    float specularF0 = 0.04f;
    float metallic = 0.0f;
    float ao = 1.0f;
    float rawNormalLength = 0.0f;
    bool isSky = false;
};

inline GBufferUnpackGateResult evaluateGBufferUnpackGate(
    const GBufferFrameInputs& gbuffer,
    uint64_t expectedFrame,
    uint32_t expectedWidth,
    uint32_t expectedHeight,
    const GBufferUnpackParams& params,
    bool outputsReady) {
    GBufferUnpackGateResult res{};
    if (!params.enabled) {
        res.skipReason = "Neural Rendering / G-Buffer unpack disabled";
        return res;
    }
    if (!outputsReady) {
        res.skipReason = "Unpack output UAVs unavailable";
        return res;
    }
    if (!gbuffer.isValidForFrame(expectedFrame, expectedWidth, expectedHeight)) {
        res.skipReason = "GBufferFrameInputs invalid or stale for frame";
        return res;
    }
    res.shouldRun = true;
    return res;
}

// Transforms a view-space unit normal into world space using the upper-left 3x3
// rotation block of row-major worldFromView[12]. Safe against NaN/Inf/degenerate matrices.
inline bool transformViewNormalToWorld(
    float vx, float vy, float vz,
    const float worldFromView[12],
    float& outX, float& outY, float& outZ) {
    outX = 0.0f;
    outY = 0.0f;
    outZ = 1.0f;
    if (!worldFromView ||
        !isFiniteFloat(vx) || !isFiniteFloat(vy) || !isFiniteFloat(vz)) {
        return false;
    }
    for (int i = 0; i < 12; ++i) {
        if (!isFiniteFloat(worldFromView[i])) {
            return false;
        }
    }

    const float wx = worldFromView[0] * vx + worldFromView[1] * vy + worldFromView[2] * vz;
    const float wy = worldFromView[4] * vx + worldFromView[5] * vy + worldFromView[6] * vz;
    const float wz = worldFromView[8] * vx + worldFromView[9] * vy + worldFromView[10] * vz;

    const float lenSq = wx * wx + wy * wy + wz * wz;
    if (!isFiniteFloat(lenSq) || lenSq <= 1e-12f) {
        return false;
    }
    const float invLen = 1.0f / std::sqrt(lenSq);
    outX = wx * invLen;
    outY = wy * invLen;
    outZ = wz * invLen;
    return isFiniteFloat(outX) && isFiniteFloat(outY) && isFiniteFloat(outZ);
}

// CPU reference implementation matching kGBufferUnpackShader pixel-for-pixel.
inline UnpackedGBufferPixel unpackGBufferPixel(
    float rtv0R, float rtv0G, float rtv0B, float rtv0A,
    float rtv1R, float rtv1G, float rtv1B,
    float rtv2R, float rtv2G, float rtv2B, float rtv2A,
    float reversedZDepth,
    GBufferNormalEncoding encoding,
    const GBufferUnpackParams& params) {
    UnpackedGBufferPixel out{};

    if (!isFiniteFloat(reversedZDepth) || reversedZDepth <= 1e-6f) {
        out.isSky = true;
        out.normalX = 0.0f;
        out.normalY = 0.0f;
        out.normalZ = 1.0f;
        out.perceptualRoughness = 1.0f;
        out.linearRoughness = 1.0f;
        out.albedoR = 0.0f;
        out.albedoG = 0.0f;
        out.albedoB = 0.0f;
        out.albedoA = 0.0f;
        out.specularF0 = 0.04f;
        out.metallic = 0.0f;
        out.ao = 1.0f;
        out.rawNormalLength = 1.0f;
        return out;
    }

    const DecodedGBufferNormal decodedN = decodeNormalRtv0(rtv0R, rtv0G, rtv0B, rtv0A, encoding);
    out.rawNormalLength = decodedN.rawLength;

    float nx = decodedN.valid ? decodedN.x : 0.0f;
    float ny = decodedN.valid ? decodedN.y : 0.0f;
    float nz = decodedN.valid ? decodedN.z : 1.0f;

    if (params.transformNormalsToWorld && decodedN.valid) {
        float wx = 0.0f;
        float wy = 0.0f;
        float wz = 1.0f;
        if (transformViewNormalToWorld(nx, ny, nz, params.worldFromView, wx, wy, wz)) {
            nx = wx;
            ny = wy;
            nz = wz;
        }
    }

    const DecodedGBufferMaterial mat = decodeMaterialCobra(rtv0R, rtv2R, rtv2G, rtv2B, rtv2A);

    out.normalX = nx;
    out.normalY = ny;
    out.normalZ = nz;
    out.perceptualRoughness = mat.perceptualRoughness;
    out.linearRoughness = mat.linearRoughness;
    out.albedoR = clamp01Finite(rtv1R, 0.0f);
    out.albedoG = clamp01Finite(rtv1G, 0.0f);
    out.albedoB = clamp01Finite(rtv1B, 0.0f);
    out.albedoA = 1.0f;
    out.specularF0 = mat.specularF0;
    out.metallic = mat.metallic;
    out.ao = mat.ao;
    out.isSky = false;
    return out;
}

} // namespace edpe
