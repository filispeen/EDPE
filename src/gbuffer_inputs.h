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

// Cobra RTV1 normal encoding hypotheses (to be locked after live Pass 23-24 DXBC verification).
enum class GBufferNormalEncoding : uint32_t {
    BiasedRgb = 0,       // Standard UNORM RGB -> n = rgb * 2 - 1
    OctahedralRg = 1,    // Octahedral 2-channel RG -> unit 3D vector
    StereographicRg = 2, // Stereographic 2-channel RG -> unit 3D vector
};

// Cobra RTV2 material channel mapping (EXPERIMENTAL until live Pass 23-24 DXBC confirmation).
struct GBufferMaterialEncoding {
    uint8_t roughnessChannel = 0; // 0=R, 1=G, 2=B, 3=A
    uint8_t metallicChannel = 1;  // 0=R, 1=G, 2=B, 3=A
    uint8_t aoChannel = 2;        // 0=R, 1=G, 2=B, 3=A
    bool roughnessIsPerceptual = true; // true: linear alpha = r^2; false: stored directly as alpha
};

struct GBufferEncodingProfile {
    GBufferNormalEncoding normalEncoding = GBufferNormalEncoding::BiasedRgb;
    GBufferMaterialEncoding material{};
    bool dxbcVerified = false; // False until confirmed against live Pass 23-24 DXBC
};

// DEV=1 Debug View modes for G-Buffer inspection (F5 -> Debug -> Debug View).
enum class GBufferDebugMode : uint32_t {
    Off = 0,
    Albedo = 1,            // RTV0 RGB
    Normals = 2,           // RTV1 unpacked normal mapped to 0.5*N + 0.5
    RoughnessMetal = 3,    // RTV2 decoded (R=roughness, G=metallic, B=AO)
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
    float perceptualRoughness = 1.0f; // r in [0, 1]
    float linearRoughness = 1.0f;     // alpha = r^2 in [0, 1]
    float metallic = 0.0f;            // [0, 1]
    float ao = 1.0f;                  // [0, 1]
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

// Decodes a packed RTV1 texel into a unit normal and reports the raw unnormalized length.
// Safe against NaN/Inf and zero-length vectors.
inline DecodedGBufferNormal decodeNormalRtv1(
    float r, float g, float b, float /*a*/,
    GBufferNormalEncoding encoding) {
    DecodedGBufferNormal out{};
    if (!isFiniteFloat(r) || !isFiniteFloat(g) || !isFiniteFloat(b)) {
        return out;
    }

    float nx = 0.0f;
    float ny = 0.0f;
    float nz = 0.0f;

    if (encoding == GBufferNormalEncoding::BiasedRgb) {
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
    out.metallic = rawMetal;
    out.ao = rawAo;
    return out;
}

// Vendor-neutral G-Buffer surface handles latched from Cobra Passes 09-10 (Phase 18.1).
// All D3D11 pointers are non-owning per-frame views; consumers MUST check isValid() and fail open.
struct GBufferFrameInputs {
    ID3D11Texture2D* albedoTex = nullptr;               // Cobra MRT RTV1 (R8G8B8A8_TYPELESS / UNORM, live-verified)
    ID3D11ShaderResourceView* albedoSrv = nullptr;
    ID3D11Texture2D* packedNormalsTex = nullptr;        // Cobra MRT RTV0 (R10G10B10A2_TYPELESS / UNORM, live-verified)
    ID3D11ShaderResourceView* packedNormalsSrv = nullptr;
    ID3D11Texture2D* materialTex = nullptr;             // Cobra MRT RTV2 (R8G8B8A8_UNORM)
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
                     bool rtv2SupportsUav) {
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
    bool rtv2SupportsUav_ = false;
};

} // namespace edpe
