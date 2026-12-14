#pragma once

// Pure, header-only Intel XeSS C ABI declarations (MIT-compatible public SDK layout)
// and CPU-testable parameter/flag helpers (no D3D11/D3D12 runtime calls, no globals).

#include "temporal_inputs.h"

#include <cstdint>
#include <cstdio>
#include <string>

struct ID3D12Device;
struct ID3D12GraphicsCommandList;
struct ID3D12Heap;
struct ID3D12PipelineLibrary;
struct ID3D12Resource;
struct ID3D12DescriptorHeap;

namespace edpe {
namespace xess {

// Public Intel XeSS C ABI (xess.h / xess_d3d12.h) for dynamic LoadLibrary("libxess.dll").
using ContextHandle = struct _xess_context_handle_t*;

enum Result : int32_t {
    RESULT_WARNING_NONEXISTING_FOLDER = 1,
    RESULT_WARNING_OLD_DRIVER = 2,
    RESULT_SUCCESS = 0,
    RESULT_ERROR_UNSUPPORTED_DEVICE = -1,
    RESULT_ERROR_UNSUPPORTED_DRIVER = -2,
    RESULT_ERROR_UNINITIALIZED = -3,
    RESULT_ERROR_INVALID_ARGUMENT = -4,
    RESULT_ERROR_DEVICE_OUT_OF_MEMORY = -5,
    RESULT_ERROR_DEVICE = -6,
    RESULT_ERROR_NOT_IMPLEMENTED = -7,
    RESULT_ERROR_INVALID_CONTEXT = -8,
    RESULT_ERROR_OPERATION_IN_PROGRESS = -9,
    RESULT_ERROR_UNSUPPORTED = -10,
    RESULT_ERROR_CANT_LOAD_LIBRARY = -11,
    RESULT_ERROR_WRONG_CALL_ORDER = -12,
    RESULT_ERROR_UNKNOWN = -1000,
};

struct Version {
    uint16_t major = 0;
    uint16_t minor = 0;
    uint16_t patch = 0;
    uint16_t reserved = 0;
};

struct Coord2D {
    uint32_t x = 0;
    uint32_t y = 0;
};

enum QualitySetting : uint32_t {
    QUALITY_ULTRA_PERFORMANCE = 100,
    QUALITY_PERFORMANCE = 101,
    QUALITY_BALANCED = 102,
    QUALITY_QUALITY = 103,
    QUALITY_ULTRA_QUALITY = 104,
    QUALITY_ULTRA_QUALITY_PLUS = 105,
    QUALITY_AA = 106,
};

enum InitFlags : uint32_t {
    INIT_FLAG_NONE = 0,
    INIT_FLAG_HIGH_RES_MV = 1u << 0,
    INIT_FLAG_INVERTED_DEPTH = 1u << 1,
    INIT_FLAG_EXPOSURE_SCALE_TEXTURE = 1u << 2,
    INIT_FLAG_RESPONSIVE_PIXEL_MASK = 1u << 3,
    INIT_FLAG_USE_NDC_VELOCITY = 1u << 4,
    INIT_FLAG_EXTERNAL_DESCRIPTOR_HEAP = 1u << 5,
    INIT_FLAG_LDR_INPUT_COLOR = 1u << 6,
    INIT_FLAG_JITTERED_MV = 1u << 7,
    INIT_FLAG_ENABLE_AUTOEXPOSURE = 1u << 8,
};

struct D3D12InitParams {
    Coord2D outputResolution{};
    QualitySetting qualitySetting = QUALITY_AA;
    uint32_t initFlags = INIT_FLAG_NONE;
    uint32_t creationNodeMask = 0;
    uint32_t visibleNodeMask = 0;
    ID3D12Heap* pTempBufferHeap = nullptr;
    uint64_t bufferHeapOffset = 0;
    ID3D12Heap* pTempTextureHeap = nullptr;
    uint64_t textureHeapOffset = 0;
    ID3D12PipelineLibrary* pPipelineLibrary = nullptr;
};

struct D3D12ExecuteParams {
    ID3D12Resource* pColorTexture = nullptr;
    ID3D12Resource* pVelocityTexture = nullptr;
    ID3D12Resource* pDepthTexture = nullptr;
    ID3D12Resource* pExposureScaleTexture = nullptr;
    ID3D12Resource* pResponsivePixelMaskTexture = nullptr;
    ID3D12Resource* pOutputTexture = nullptr;
    float jitterOffsetX = 0.0f;
    float jitterOffsetY = 0.0f;
    float exposureScale = 1.0f;
    uint32_t resetHistory = 0;
    uint32_t inputWidth = 0;
    uint32_t inputHeight = 0;
    Coord2D inputColorBase{};
    Coord2D inputMotionVectorBase{};
    Coord2D inputDepthBase{};
    Coord2D inputResponsiveMaskBase{};
    Coord2D reserved0{};
    Coord2D outputColorBase{};
    ID3D12DescriptorHeap* pDescriptorHeap = nullptr;
    uint32_t descriptorHeapOffset = 0;
};

using PfnGetVersion = Result (*)(Version*);
using PfnD3D12CreateContext = Result (*)(ID3D12Device*, ContextHandle*);
using PfnD3D12Init = Result (*)(ContextHandle, const D3D12InitParams*);
using PfnD3D12Execute = Result (*)(ContextHandle, ID3D12GraphicsCommandList*, const D3D12ExecuteParams*);
using PfnDestroyContext = Result (*)(ContextHandle);
using PfnForceLegacyScaleFactors = Result (*)(ContextHandle, bool);
using PfnSetVelocityScale = Result (*)(ContextHandle, float, float);

// Maps actual render/output width ratio to the matching XeSS quality setting
// (aligned with xessForceLegacyScaleFactors(true): 1.0x / 1.3x / 1.5x / 1.7x / 2.0x / 3.0x).
inline QualitySetting selectQualitySetting(uint32_t renderWidth, uint32_t outputWidth) {
    if (!outputWidth || renderWidth >= outputWidth) return QUALITY_AA;
    const float ratio = static_cast<float>(renderWidth) / static_cast<float>(outputWidth);
    if (ratio >= 0.95f) return QUALITY_AA;
    if (ratio >= 0.72f) return QUALITY_ULTRA_QUALITY_PLUS;
    if (ratio >= 0.62f) return QUALITY_QUALITY;
    if (ratio >= 0.54f) return QUALITY_BALANCED;
    if (ratio >= 0.42f) return QUALITY_PERFORMANCE;
    return QUALITY_ULTRA_PERFORMANCE;
}

// Builds XeSS initFlags from EDPE's TemporalFrameInputs conventions.
// Deliberately omits INIT_FLAG_RESPONSIVE_PIXEL_MASK to avoid depth-disocclusion shimmer on 1-2px geometry.
inline uint32_t buildInitFlags(bool depthInverted, bool colorIsHdr,
                               bool motionIsLowRes, bool motionJittered) {
    uint32_t flags = INIT_FLAG_NONE;
    if (depthInverted) flags |= INIT_FLAG_INVERTED_DEPTH;
    if (!motionIsLowRes) flags |= INIT_FLAG_HIGH_RES_MV;
    if (motionJittered) flags |= INIT_FLAG_JITTERED_MV;
    if (colorIsHdr) {
        flags |= INIT_FLAG_ENABLE_AUTOEXPOSURE;
    } else {
        flags |= INIT_FLAG_LDR_INPUT_COLOR;
    }
    return flags;
}

inline const wchar_t* resultToString(Result rc) {
    switch (rc) {
    case RESULT_SUCCESS: return L"SUCCESS";
    case RESULT_WARNING_NONEXISTING_FOLDER: return L"WARNING_NONEXISTING_FOLDER";
    case RESULT_WARNING_OLD_DRIVER: return L"WARNING_OLD_DRIVER";
    case RESULT_ERROR_UNSUPPORTED_DEVICE: return L"ERROR_UNSUPPORTED_DEVICE";
    case RESULT_ERROR_UNSUPPORTED_DRIVER: return L"ERROR_UNSUPPORTED_DRIVER";
    case RESULT_ERROR_UNINITIALIZED: return L"ERROR_UNINITIALIZED";
    case RESULT_ERROR_INVALID_ARGUMENT: return L"ERROR_INVALID_ARGUMENT";
    case RESULT_ERROR_DEVICE_OUT_OF_MEMORY: return L"ERROR_DEVICE_OUT_OF_MEMORY";
    case RESULT_ERROR_DEVICE: return L"ERROR_DEVICE";
    case RESULT_ERROR_NOT_IMPLEMENTED: return L"ERROR_NOT_IMPLEMENTED";
    case RESULT_ERROR_INVALID_CONTEXT: return L"ERROR_INVALID_CONTEXT";
    case RESULT_ERROR_OPERATION_IN_PROGRESS: return L"ERROR_OPERATION_IN_PROGRESS";
    case RESULT_ERROR_UNSUPPORTED: return L"ERROR_UNSUPPORTED";
    case RESULT_ERROR_CANT_LOAD_LIBRARY: return L"ERROR_CANT_LOAD_LIBRARY";
    case RESULT_ERROR_WRONG_CALL_ORDER: return L"ERROR_WRONG_CALL_ORDER";
    default: return L"ERROR_UNKNOWN";
    }
}

inline std::string formatProviderLabel(const Version& ver, bool isIntelVendor) {
    char buf[64]{};
    const char* kernel = isIntelVendor ? "XMX/Intel" : "DP4a";
    if (ver.major > 0 || ver.minor > 0 || ver.patch > 0) {
        std::snprintf(buf, sizeof(buf), "XeSS %u.%u.%u (%s)",
                      static_cast<unsigned>(ver.major),
                      static_cast<unsigned>(ver.minor),
                      static_cast<unsigned>(ver.patch),
                      kernel);
    } else {
        std::snprintf(buf, sizeof(buf), "XeSS (%s)", kernel);
    }
    return std::string(buf);
}

} // namespace xess
} // namespace edpe
