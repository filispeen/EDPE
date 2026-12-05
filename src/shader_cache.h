#pragma once

#include <cstddef>
#include <cstdint>

#ifdef _WIN32
#include <d3dcompiler.h>
#endif

namespace edpe {

struct ShaderCacheKey {
    uint64_t lo = 0;
    uint64_t hi = 0;

    bool operator==(const ShaderCacheKey& other) const noexcept {
        return lo == other.lo && hi == other.hi;
    }
    bool operator!=(const ShaderCacheKey& other) const noexcept {
        return !(*this == other);
    }
};

#ifdef _WIN32

// Computes a 128-bit content + environment key for an HLSL compilation request.
// Includes source bytes, entry point, target profile, macro definitions, compile flags,
// and the active compiler runtime fingerprint (native Win32 vs Wine/Proton version).
ShaderCacheKey computeShaderCacheKey(const void* srcData,
                                     SIZE_T srcDataSize,
                                     const D3D_SHADER_MACRO* defines,
                                     const char* entryPoint,
                                     const char* target,
                                     UINT flags1,
                                     UINT flags2,
                                     const char* runtimeTag = nullptr);

// Drop-in cached wrapper around D3DCompile.
// Reads/writes validated DXBC blobs under %LOCALAPPDATA%\EDPE\shader_cache\ using
// Wine-safe atomic file replacement. Fails open to D3DCompile on any I/O or validation error.
HRESULT compileShaderCached(const void* srcData,
                            SIZE_T srcDataSize,
                            const char* sourceName,
                            const D3D_SHADER_MACRO* defines,
                            ID3DInclude* include,
                            const char* entryPoint,
                            const char* target,
                            UINT flags1,
                            UINT flags2,
                            ID3DBlob** ppCode,
                            ID3DBlob** ppErrorMsgs);

void getShaderCacheStats(uint64_t* outHits, uint64_t* outMisses);

#endif // _WIN32

} // namespace edpe
