#pragma once

#include <guiddef.h>
#include <cstddef>
#include <cstdint>
#include <cstring>

// Full bytecode is attached only during an explicitly armed diagnostic run.
constexpr GUID kEdpeVertexBytecodeGuid =
    {0x0f6d1490, 0x137f, 0x47a3, {0x92, 0xca, 0xb8, 0x55, 0x36, 0xce, 0x71, 0x42}};

// Pixel bytecode is retained at creation for later one-frame HDR fanout.
constexpr GUID kEdpePixelBytecodeGuid =
    {0x8b7c68fa, 0x223f, 0x49e9, {0xb1, 0x0c, 0x7c, 0xd5, 0x2e, 0x86, 0x09, 0xa4}};

// 64-bit FNV-1a hash used for game shader signatures.
inline std::uint64_t EdpeShaderHash(const void* bytes, std::size_t size) {
    auto hash = std::uint64_t{1469598103934665603};
    const auto* data = static_cast<const unsigned char*>(bytes);
    for (std::size_t i = 0; i < size; ++i)
        hash = (hash ^ data[i]) * 1099511628211ull;
    return hash;
}

constexpr GUID kEdpeShaderHashGuid =
    {0x761fe44e, 0x16ab, 0x4e3f, {0x8c, 0xa5, 0xe5, 0x21, 0xf6, 0x11, 0x4d, 0x6a}};

// Cached classification of which CB(s) a vertex shader reads for clip-space projection.
constexpr GUID kEdpeVsProjCbGuid =
    {0x3a91c8e2, 0x4b5d, 0x4f71, {0x9e, 0x12, 0x6c, 0x84, 0xd0, 0x25, 0x7b, 0x91}};

// Cached flag (uint8_t: 1 = vertex shader declares and samples/loads Texture2D t0 alongside
// clip-space projection cb0[4..7] or cb1[269..273] for depth-buffer occlusion testing).
constexpr GUID kEdpeVsReadsDepthT0Guid =
    {0x91e4c2b8, 0x3f7a, 0x4d19, {0xa8, 0x5c, 0x2e, 0x71, 0x6b, 0x90, 0x44, 0xd2}};

// Cached flag (uint8_t: 1 = frosted backdrop PS sampling blurred scene t0 via SV_Position * cb1[332].zw).
constexpr GUID kEdpePsFrostedBackdropGuid =
    {0x6c42d91f, 0x8e3a, 0x4b12, {0xa5, 0x71, 0x2d, 0x90, 0x4e, 0xc8, 0x3b, 0x54}};

// Cached tag (uint8_t: 1 = legacy <=4.4 cb1[275] origin, 2 = Odyssey 4.5+ cb1[274] origin)
// for the Elite Dangerous loading-screen character/ship hologram vertex shader.
constexpr GUID kEdpeLoadingHoloVsGuid =
    {0xd4a9e312, 0x7b4c, 0x4c9a, {0x91, 0x33, 0x5f, 0x82, 0xa1, 0x0b, 0x66, 0xe7}};

constexpr GUID kEdpeLoadingHoloPsGuid =
    {0xe8c1f504, 0x2d6e, 0x471b, {0x88, 0x42, 0x19, 0xbc, 0x7d, 0x45, 0x9a, 0x03}};

// Cached 16-byte DXBC header digest (bytes 4..19) attached at shader creation.
constexpr GUID kEdpeDxbcDigestGuid =
    {0xf3b2a7d1, 0x5c89, 0x4e62, {0xa7, 0x1d, 0x3e, 0x94, 0xc2, 0x58, 0x1b, 0x4f}};

inline std::uint32_t EdpeByteSwap32(std::uint32_t v) {
    return ((v & 0x000000FFu) << 24) |
           ((v & 0x0000FF00u) << 8) |
           ((v & 0x00FF0000u) >> 8) |
           ((v & 0xFF000000u) >> 24);
}

// Matches the 16-byte DXBC header digest (bytes 4..19) against 4 uint32 words in either endianness.
inline bool EdpeMatchesDxbcHash(const void* bytecode, std::size_t size,
                                std::uint32_t h0, std::uint32_t h1,
                                std::uint32_t h2, std::uint32_t h3) {
    if (!bytecode || size < 20) return false;
    const auto* bytes = static_cast<const std::uint8_t*>(bytecode);
    if (std::memcmp(bytes, "DXBC", 4) != 0) return false;
    std::uint32_t d[4]{};
    std::memcpy(d, bytes + 4, sizeof(d));
    if (d[0] == h0 && d[1] == h1 && d[2] == h2 && d[3] == h3) return true;
    return d[0] == EdpeByteSwap32(h0) &&
           d[1] == EdpeByteSwap32(h1) &&
           d[2] == EdpeByteSwap32(h2) &&
           d[3] == EdpeByteSwap32(h3);
}

constexpr std::uint8_t kEdpeLoadingHoloVsTagLegacy = 1u;
constexpr std::uint8_t kEdpeLoadingHoloVsTag45 = 2u;

inline std::uint8_t EdpeClassifyLoadingHoloVs(const void* bytecode, std::size_t size) {
    // Odyssey 4.5+ (build 337337): reads render origin from cb1[274].xyz.
    if (EdpeMatchesDxbcHash(bytecode, size, 0x2a5762aau, 0xc2799fc6u, 0xab6764bdu, 0xbc2ea9a4u)) {
        return kEdpeLoadingHoloVsTag45;
    }
    // Legacy <= 4.4: reads render origin from cb1[275].xyz.
    if (EdpeMatchesDxbcHash(bytecode, size, 0x85c510eeu, 0xeee8af00u, 0x72ea964bu, 0x915a7889u)) {
        return kEdpeLoadingHoloVsTagLegacy;
    }
    return 0u;
}

inline bool EdpeIsLoadingHoloPs(const void* bytecode, std::size_t size) {
    // Odyssey 4.5+ (build 337337): reads cb1[276..278].
    if (EdpeMatchesDxbcHash(bytecode, size, 0x459acbe1u, 0x65046491u, 0x144e7406u, 0x1f610d96u)) {
        return true;
    }
    // Legacy <= 4.4: reads cb1[277..279].
    return EdpeMatchesDxbcHash(bytecode, size, 0xcdb8de4cu, 0x3ba248aau, 0xbf32bb26u, 0x864a5b22u);
}
