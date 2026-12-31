#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <d3d11.h>
#else
struct ID3D11Texture2D;
struct ID3D11ShaderResourceView;
#endif

namespace edpe {

// DXGI_FORMAT numeric constants mirrored for platform-neutral validation and unit tests.
inline constexpr uint32_t kDxgiFormatUnknown = 0u;
inline constexpr uint32_t kDxgiFormatR10G10B10A2Unorm = 24u;
inline constexpr uint32_t kDxgiFormatR11G11B10Float = 26u;
inline constexpr uint32_t kDxgiFormatR8G8B8A8Unorm = 28u;
inline constexpr uint32_t kDxgiFormatR32G8X24Typeless = 19u;

// Cobra RTV0 normal encoding modes.
// Default (0 = LambertAzimuthalGb) is DXBC-verified from live Elite Dangerous 4.5.x
// Pass 23-24 deferred lighting shaders (eid_1281_CS .. eid_1461_CS).
enum class GBufferNormalEncoding : uint32_t {
    LambertAzimuthalGb = 0, // DXBC-verified Cobra 4.5.x: RTV0.gb Lambert Azimuthal Equal-Area (view-space)
    BiasedRgb = 1,          // Fallback diagnostic: UNORM RGB -> n = rgb * 2 - 1
    OctahedralRg = 2,       // Fallback diagnostic: Octahedral 2-channel RG
    StereographicRg = 3,    // Fallback diagnostic: Stereographic 2-channel RG
};

// Cobra G-Buffer material channel mapping (DXBC-verified on Elite Dangerous 4.5.x):
//   RTV0.r   (R10G10B10A2_UNORM) = Perceptual Roughness, clamped to [0.05, 1.0]; alpha = r^2, alpha^2 = r^4
//   RTV2.rgb (R8G8B8A8_UNORM)    = Specular Reflectance F0 (dielectrics ~0.04, metals up to 0.57+)
//   RTV2.a   (R8G8B8A8_UNORM)    = Ambient Occlusion / Cavity
struct GBufferMaterialEncoding {
    uint8_t roughnessChannel = 0;      // RTV0.r (10-bit UNORM)
    uint8_t metallicChannel = 0;       // Legacy index (unused when specularF0InRtv2Rgb == true)
    uint8_t aoChannel = 3;             // RTV2.a
    bool roughnessIsPerceptual = true; // true: linear alpha = r^2, GGX alpha^2 = r^4
    bool roughnessInRtv0R = true;      // DXBC-verified Cobra 4.5.x layout
    bool specularF0InRtv2Rgb = true;   // DXBC-verified Cobra 4.5.x layout
};

struct GBufferEncodingProfile {
    GBufferNormalEncoding normalEncoding = GBufferNormalEncoding::LambertAzimuthalGb;
    GBufferMaterialEncoding material{};
    bool dxbcVerified = true; // Verified against live Pass 23-24 DXBC disassembly (Elite 4.5.x)
};

// DEV=1 Debug View modes for G-Buffer inspection (F5 -> Debug -> Debug View).
enum class GBufferDebugMode : uint32_t {
    Off = 0,
    Albedo = 1,            // RTV1 RGB (Diffuse Albedo)
    Normals = 2,           // RTV0 GB Lambert Azimuthal unpacked view-space normal -> 0.5*N + 0.5
    RoughnessMetal = 3,    // R=RTV0.r perceptual roughness, G=RTV2.rgb max F0, B=RTV2.a AO
    NormalLengthError = 4, // Green if |N| in [0.99, 1.01], Red if out of bounds, Blue on sky
};

struct DecodedGBufferNormal {
    float x = 0.0f;
    float y = 0.0f;
    float z = 1.0f;
    float rawLength = 0.0f; // Unnormalized vector length before safe normalization
    bool valid = false;
};

struct DecodedGBufferMaterial {
    float perceptualRoughness = 1.0f; // r in [0.05, 1.0]
    float linearRoughness = 1.0f;     // alpha = r^2 in [0.0025, 1.0]
    float specularF0 = 0.04f;         // max(RTV2.rgb) in [0, 1]
    float metallic = 0.0f;            // Derived proxy saturate((F0 - 0.04) / 0.96) in [0, 1]
    float ao = 1.0f;                  // RTV2.a in [0, 1]
};

inline bool isFiniteFloat(float v) {
    return std::isfinite(v);
}

inline float clamp01Finite(float v, float fallback = 0.0f) {
    if (!isFiniteFloat(v)) return fallback;
    return std::clamp(v, 0.0f, 1.0f);
}

// Normal length acceptance band from Phase 18.1 Go/No-Go gate: |N| in [0.99, 1.01].
inline bool isNormalLengthInSpec(float rawLen) {
    return isFiniteFloat(rawLen) && rawLen >= 0.99f && rawLen <= 1.01f;
}

// Decodes a packed RTV0 texel into a unit normal and reports the raw unnormalized length.
// Safe against NaN/Inf, out-of-disk Lambert Azimuthal values, and zero-length vectors.
inline DecodedGBufferNormal decodeNormalRtv0(
    float r, float g, float b, float /*a*/,
    GBufferNormalEncoding encoding) {
    DecodedGBufferNormal out{};
    if (!isFiniteFloat(r) || !isFiniteFloat(g) || !isFiniteFloat(b)) {
        return out;
    }

    float nx = 0.0f;
    float ny = 0.0f;
    float nz = 0.0f;

    if (encoding == GBufferNormalEncoding::LambertAzimuthalGb) {
        // Exact DXBC formula from Pass 23-24 shaders (mad fenc, g/b, 4, -2; dp2 f; sqrt(max(1 - f*0.25, 0))).
        const float fx = g * 4.0f - 2.0f;
        const float fy = b * 4.0f - 2.0f;
        const float f = fx * fx + fy * fy;
        if (!isFiniteFloat(f)) {
            return out;
        }
        const float gTerm = std::sqrt((std::max)(1.0f - f * 0.25f, 0.0f));
        nx = fx * gTerm;
        ny = fy * gTerm;
        nz = f * 0.5f - 1.0f;
    } else if (encoding == GBufferNormalEncoding::BiasedRgb) {
        nx = r * 2.0f - 1.0f;
        ny = g * 2.0f - 1.0f;
        nz = b * 2.0f - 1.0f;
    } else if (encoding == GBufferNormalEncoding::OctahedralRg) {
        const float ex = r * 2.0f - 1.0f;
        const float ey = g * 2.0f - 1.0f;
        nz = 1.0f - std::fabs(ex) - std::fabs(ey);
        if (nz < 0.0f) {
            const float signX = (ex >= 0.0f) ? 1.0f : -1.0f;
            const float signY = (ey >= 0.0f) ? 1.0f : -1.0f;
            nx = (1.0f - std::fabs(ey)) * signX;
            ny = (1.0f - std::fabs(ex)) * signY;
        } else {
            nx = ex;
            ny = ey;
        }
    } else {
        // Stereographic projection from RG in [0, 1] -> [-1, 1] scaled by 1.7777f.
        constexpr float kScale = 1.7777f;
        const float px = (r * 2.0f - 1.0f) * kScale;
        const float py = (g * 2.0f - 1.0f) * kScale;
        const float denom = px * px + py * py + 1.0f;
        if (denom <= 1e-6f || !isFiniteFloat(denom)) {
            return out;
        }
        nx = (2.0f * px) / denom;
        ny = (2.0f * py) / denom;
        nz = (1.0f - px * px - py * py) / denom;
    }

    const float lenSq = nx * nx + ny * ny + nz * nz;
    if (!isFiniteFloat(lenSq) || lenSq <= 1e-12f) {
        out.rawLength = 0.0f;
        out.x = 0.0f;
        out.y = 0.0f;
        out.z = 1.0f;
        out.valid = false;
        return out;
    }

    const float rawLen = std::sqrt(lenSq);
    const float invLen = 1.0f / rawLen;
    out.rawLength = rawLen;
    out.x = nx * invLen;
    out.y = ny * invLen;
    out.z = nz * invLen;
    out.valid = isFiniteFloat(out.x) && isFiniteFloat(out.y) && isFiniteFloat(out.z);
    return out;
}

// Backwards-compatible alias kept for callers/tests referencing the earlier helper name.
inline DecodedGBufferNormal decodeNormalRtv1(
    float r, float g, float b, float a,
    GBufferNormalEncoding encoding) {
    return decodeNormalRtv0(r, g, b, a, encoding);
}

// DXBC-verified Cobra 4.5.x material decoder:
//   RTV0.r   -> perceptual roughness clamped to [0.05, 1.0], linear alpha = r^2
//   RTV2.rgb -> specular reflectance F0 (metallic proxy = saturate((F0 - 0.04) / 0.96))
//   RTV2.a   -> ambient occlusion / cavity
inline DecodedGBufferMaterial decodeMaterialCobra(
    float rtv0R,
    float rtv2R, float rtv2G, float rtv2B, float rtv2A) {
    DecodedGBufferMaterial out{};
    const float r = std::clamp(clamp01Finite(rtv0R, 1.0f), 0.05f, 1.0f);
    const float f0R = clamp01Finite(rtv2R, 0.04f);
    const float f0G = clamp01Finite(rtv2G, 0.04f);
    const float f0B = clamp01Finite(rtv2B, 0.04f);
    const float f0 = (std::max)(f0R, (std::max)(f0G, f0B));

    out.perceptualRoughness = r;
    out.linearRoughness = std::clamp(r * r, 0.0f, 1.0f);
    out.specularF0 = f0;
    out.metallic = std::clamp((f0 - 0.04f) / 0.96f, 0.0f, 1.0f);
    out.ao = clamp01Finite(rtv2A, 1.0f);
    return out;
}

inline DecodedGBufferMaterial decodeMaterialRtv2(
    float r, float g, float b, float a,
    const GBufferMaterialEncoding& enc) {
    const float ch[4] = {
        clamp01Finite(r, 0.0f),
        clamp01Finite(g, 0.0f),
        clamp01Finite(b, 0.0f),
        clamp01Finite(a, 1.0f),
    };
    const float rawRough = ch[enc.roughnessChannel & 3u];
    const float rawMetal = ch[enc.metallicChannel & 3u];
    const float rawAo = ch[enc.aoChannel & 3u];

    DecodedGBufferMaterial out{};
    if (enc.roughnessIsPerceptual) {
        out.perceptualRoughness = rawRough;
        out.linearRoughness = std::clamp(rawRough * rawRough, 0.0f, 1.0f);
    } else {
        out.linearRoughness = rawRough;
        out.perceptualRoughness = std::clamp(std::sqrt(rawRough), 0.0f, 1.0f);
    }
    out.specularF0 = (std::max)(ch[0], (std::max)(ch[1], ch[2]));
    out.metallic = rawMetal;
    out.ao = rawAo;
    return out;
}

// Vendor-neutral G-Buffer surface handles latched from Cobra Passes 09-10 (Phase 18.1).
// All D3D11 pointers are non-owning per-frame views; consumers MUST check isValid() and fail open.
struct GBufferFrameInputs {
    ID3D11Texture2D* albedoTex = nullptr;               // Cobra MRT RTV1 (R8G8B8A8_TYPELESS / UNORM: RGB=Albedo, A=Flags)
    ID3D11ShaderResourceView* albedoSrv = nullptr;
    ID3D11Texture2D* packedNormalsTex = nullptr;        // Cobra MRT RTV0 (R10G10B10A2_TYPELESS / UNORM: R=Roughness, GB=Lambert Azimuthal Normal)
    ID3D11ShaderResourceView* packedNormalsSrv = nullptr;
    ID3D11Texture2D* materialTex = nullptr;             // Cobra MRT RTV2 (R8G8B8A8_TYPELESS / UNORM: RGB=Specular F0, A=AO)
    ID3D11ShaderResourceView* materialSrv = nullptr;
    ID3D11Texture2D* emissiveTex = nullptr;             // Cobra MRT RTV3 first-exit (R11G11B10_FLOAT)
    ID3D11ShaderResourceView* emissiveSrv = nullptr;
    ID3D11Texture2D* depthTex = nullptr;                // Cobra DSV #2 (R32G8X24_TYPELESS / R32_FLOAT)
    ID3D11ShaderResourceView* depthSrv = nullptr;

    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t renderWidth = 0;
    uint32_t renderHeight = 0;
    uint64_t frameIndex = 0;

    uint32_t rtv0Format = kDxgiFormatUnknown;
    uint32_t rtv1Format = kDxgiFormatUnknown;
    uint32_t rtv2Format = kDxgiFormatUnknown;
    uint32_t rtv3Format = kDxgiFormatUnknown;
    uint32_t sceneCbByteWidth = 0; // 5360 (Elite 4.5+) or 5376 (<= 4.4) from SceneCbLayout

    bool validForCurrentFrame = false; // True only when latched on primary 3D scene pass (Pass 10 exit)
    bool normalsUnpacked = false;
    bool rtv0SupportsUav = false;      // Observed D3D11_BIND_UNORDERED_ACCESS capability on live RTV0
    bool rtv2SupportsUav = false;      // Observed D3D11_BIND_UNORDERED_ACCESS capability on live RTV2
    bool uiContaminationGuard = false; // True when captured strictly before Pass 23 lighting & Pass 35 UiLayer
    GBufferEncodingProfile encoding{};

    bool hasCoreResources() const {
        const bool hasNormals = (packedNormalsTex != nullptr || packedNormalsSrv != nullptr);
        const bool hasMaterial = (materialTex != nullptr || materialSrv != nullptr);
        const bool hasDepth = (depthTex != nullptr || depthSrv != nullptr);
        return hasNormals && hasMaterial && hasDepth;
    }

    bool isValid() const {
        if (!validForCurrentFrame) return false;
        if (width == 0 || height == 0) return false;
        if (renderWidth != 0 && renderHeight != 0 &&
            (width != renderWidth || height != renderHeight)) {
            return false;
        }
        return hasCoreResources();
    }

    bool isValidForFrame(uint64_t expectedFrame,
                         uint32_t expectedRenderW = 0,
                         uint32_t expectedRenderH = 0) const {
        if (!isValid()) return false;
        if (frameIndex != expectedFrame) return false;
        if (expectedRenderW != 0 && expectedRenderH != 0 &&
            (width != expectedRenderW || height != expectedRenderH)) {
            return false;
        }
        return true;
    }
};

// Pure portable state machine tracking G-Buffer latch lifecycle, resize invalidation,
// loading/menu stand-down, and DEV=1 audit diagnostics.
struct GBufferTrackerDiagnostics {
    uint64_t lastLatchedFrame = 0;
    uint64_t latchCount = 0;
    uint64_t resetCount = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t rtv0Format = kDxgiFormatUnknown;
    uint32_t rtv1Format = kDxgiFormatUnknown;
    uint32_t rtv2Format = kDxgiFormatUnknown;
    uint32_t rtv3Format = kDxgiFormatUnknown;
    bool rtv0SupportsUav = false;
    bool rtv2SupportsUav = false;
    bool hasValidLatch = false;
};

class GBufferTrackerState {
public:
    void reset() {
        latched_ = false;
        latchedFrame_ = 0;
        width_ = 0;
        height_ = 0;
        rtv0Format_ = kDxgiFormatUnknown;
        rtv1Format_ = kDxgiFormatUnknown;
        rtv2Format_ = kDxgiFormatUnknown;
        rtv3Format_ = kDxgiFormatUnknown;
        rtv0SupportsUav_ = false;
        rtv2SupportsUav_ = false;
        ++resetCount_;
    }

    void onResize() { reset(); }
    void onLoadingOrMenu() { reset(); }

    // Records a primary 4-MRT G-Buffer latch at Pass 10 exit.
    // Returns false and invalidates state if dimensions or formats are invalid.
    bool recordLatch(uint64_t frameIndex,
                     uint32_t width, uint32_t height,
                     uint32_t rtv0Fmt, uint32_t rtv1Fmt,
                     uint32_t rtv2Fmt, uint32_t rtv3Fmt,
                     bool rtv2SupportsUav,
                     bool rtv0SupportsUav = false) {
        if (width == 0 || height == 0 ||
            rtv0Fmt != kDxgiFormatR10G10B10A2Unorm ||
            rtv1Fmt != kDxgiFormatR8G8B8A8Unorm ||
            rtv2Fmt != kDxgiFormatR8G8B8A8Unorm) {
            reset();
            return false;
        }
        if (latched_ && (width_ != width || height_ != height ||
                         rtv0Format_ != rtv0Fmt || rtv1Format_ != rtv1Fmt ||
                         rtv2Format_ != rtv2Fmt)) {
            ++resetCount_;
        }
        latched_ = true;
        latchedFrame_ = frameIndex;
        width_ = width;
        height_ = height;
        rtv0Format_ = rtv0Fmt;
        rtv1Format_ = rtv1Fmt;
        rtv2Format_ = rtv2Fmt;
        rtv3Format_ = rtv3Fmt;
        rtv0SupportsUav_ = rtv0SupportsUav;
        rtv2SupportsUav_ = rtv2SupportsUav;
        ++latchCount_;
        return true;
    }

    bool isCurrentFor(uint64_t frameIndex, uint32_t expectedW = 0, uint32_t expectedH = 0) const {
        if (!latched_ || latchedFrame_ != frameIndex) return false;
        if (expectedW != 0 && expectedH != 0 && (width_ != expectedW || height_ != expectedH)) {
            return false;
        }
        return width_ > 0 && height_ > 0;
    }

    GBufferTrackerDiagnostics diagnostics() const {
        GBufferTrackerDiagnostics d{};
        d.lastLatchedFrame = latchedFrame_;
        d.latchCount = latchCount_;
        d.resetCount = resetCount_;
        d.width = width_;
        d.height = height_;
        d.rtv0Format = rtv0Format_;
        d.rtv1Format = rtv1Format_;
        d.rtv2Format = rtv2Format_;
        d.rtv3Format = rtv3Format_;
        d.rtv0SupportsUav = rtv0SupportsUav_;
        d.rtv2SupportsUav = rtv2SupportsUav_;
        d.hasValidLatch = latched_;
        return d;
    }

private:
    bool latched_ = false;
    uint64_t latchedFrame_ = 0;
    uint64_t latchCount_ = 0;
    uint64_t resetCount_ = 0;
    uint32_t width_ = 0;
    uint32_t height_ = 0;
    uint32_t rtv0Format_ = kDxgiFormatUnknown;
    uint32_t rtv1Format_ = kDxgiFormatUnknown;
    uint32_t rtv2Format_ = kDxgiFormatUnknown;
    uint32_t rtv3Format_ = kDxgiFormatUnknown;
    bool rtv0SupportsUav_ = false;
    bool rtv2SupportsUav_ = false;
};

} // namespace edpe
