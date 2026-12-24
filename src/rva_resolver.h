#pragma once

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <string>

namespace edpe::rva_resolver {

// ============================================================================
// Constants & Core Types (Pure, Portable, Zero <windows.h> Dependency)
// ============================================================================

inline constexpr uint32_t kCacheSchemaVersion = 1u;
inline constexpr uint32_t kDefaultWindowBytes = 0x40000u; // +/- 256 KB
inline constexpr size_t   kDefaultMaxChainedSpan = 4096u;
inline constexpr int      kMaxChainDepth = 8;
inline constexpr int      kMaxChainedChunks = 16;
inline constexpr uint32_t kPadClusterMaxSpread = 0x2000u;
inline constexpr size_t   kMaxReadableRanges = 16u;

// PE32+ constants (self-contained so unit tests compile identically without <windows.h>)
inline constexpr uint16_t kPeDosMagic       = 0x5A4Du;     // "MZ"
inline constexpr uint32_t kPeNtSignature    = 0x00004550u; // "PE\0\0"
inline constexpr uint16_t kPeMachineAmd64   = 0x8664u;
inline constexpr uint16_t kPeOptMagicPe32P  = 0x020Bu;
inline constexpr uint32_t kPeDirException   = 3u;
inline constexpr uint32_t kPeScnCntCode     = 0x00000020u;
inline constexpr uint32_t kPeScnMemExecute  = 0x20000000u;
inline constexpr uint32_t kPeScnMemRead     = 0x40000000u;
inline constexpr uint8_t  kUnwFlagChainInfo = 0x04u;

struct RuntimeFunctionEntry {
    uint32_t beginAddress;
    uint32_t endAddress;
    uint32_t unwindInfoAddress;
};
static_assert(sizeof(RuntimeFunctionEntry) == 12u, "RUNTIME_FUNCTION must be 12 bytes");

struct PeIdentity {
    uint32_t timeDateStamp = 0u;
    uint32_t sizeOfImage = 0u;

    constexpr bool valid() const noexcept {
        return timeDateStamp != 0u && sizeOfImage != 0u;
    }

    constexpr bool operator==(const PeIdentity& rhs) const noexcept {
        return timeDateStamp == rhs.timeDateStamp && sizeOfImage == rhs.sizeOfImage;
    }

    constexpr bool operator!=(const PeIdentity& rhs) const noexcept {
        return !(*this == rhs);
    }
};

struct ReadableRvaRange {
    uint32_t startRva = 0u;
    uint32_t endRva = 0u; // exclusive
};

struct PeImageView {
    const uint8_t* imageBase = nullptr;
    size_t imageSize = 0u;
    PeIdentity identity{};
    uint32_t textStartRva = 0u;
    uint32_t textSize = 0u;
    const RuntimeFunctionEntry* pdata = nullptr;
    size_t pdataCount = 0u;
    std::array<ReadableRvaRange, kMaxReadableRanges> readableRanges{};
    size_t readableRangeCount = 0u;

    bool valid() const noexcept {
        return imageBase != nullptr &&
               imageSize > 0u &&
               identity.valid() &&
               textSize > 0u &&
               static_cast<uint64_t>(textStartRva) + static_cast<uint64_t>(textSize) <= static_cast<uint64_t>(imageSize) &&
               pdata != nullptr &&
               pdataCount > 0u &&
               readableRangeCount > 0u;
    }

    uint32_t textEndRva() const noexcept {
        return textStartRva + textSize;
    }
};

struct MaskedPattern {
    const uint8_t* bytes = nullptr;
    const uint8_t* mask = nullptr; // 0xFF = exact byte, 0x00 = wildcard (rel32 / RIP disp32)
    uint16_t length = 0u;
    uint16_t minFuncSize = 0u;     // 0 = unchecked
    uint16_t maxFuncSize = 0u;     // 0 = unchecked
};

enum class ResolveStatus : uint8_t {
    kOk = 0,
    kNotFound = 1,
    kAmbiguous = 2,
    kInvalidImage = 3,
    kScanDisabled = 4,
};

enum class ResolveTier : uint8_t {
    kNone = 0,
    kTier0Cache = 1,
    kTier1Profile = 2,
    kTier2Window = 3,
    kTier3Full = 4,
};

inline constexpr const char* resolveTierName(ResolveTier tier) noexcept {
    switch (tier) {
    case ResolveTier::kTier0Cache:   return "0 (cache)";
    case ResolveTier::kTier1Profile: return "1 (profile)";
    case ResolveTier::kTier2Window:  return "2 (window)";
    case ResolveTier::kTier3Full:    return "3 (full)";
    default:                         return "none";
    }
}

struct ResolveResult {
    ResolveStatus status = ResolveStatus::kNotFound;
    ResolveTier tier = ResolveTier::kNone;
    uint32_t rva = 0u;
    size_t funcSpan = 0u;
    size_t matchCount = 0u;
    size_t scannedEntries = 0u;
    double elapsedMs = 0.0;
};

struct PdataIndexRange {
    size_t begin = 0u;
    size_t end = 0u; // exclusive
};

struct StationOptRvaSet {
    uint32_t admissionStore = 0u;
    uint32_t rigVeto = 0u;
    std::array<uint32_t, 2> producerB{};
    std::array<uint32_t, 4> padReader{};

    constexpr bool allNonZero() const noexcept {
        return admissionStore != 0u &&
               rigVeto != 0u &&
               producerB[0] != 0u && producerB[1] != 0u &&
               padReader[0] != 0u && padReader[1] != 0u &&
               padReader[2] != 0u && padReader[3] != 0u;
    }

    constexpr bool operator==(const StationOptRvaSet& rhs) const noexcept {
        return admissionStore == rhs.admissionStore &&
               rigVeto == rhs.rigVeto &&
               producerB == rhs.producerB &&
               padReader == rhs.padReader;
    }

    constexpr uint32_t at(size_t index) const noexcept {
        switch (index) {
        case 0: return admissionStore;
        case 1: return rigVeto;
        case 2: return producerB[0];
        case 3: return producerB[1];
        case 4: return padReader[0];
        case 5: return padReader[1];
        case 6: return padReader[2];
        case 7: return padReader[3];
        default: return 0u;
        }
    }

    constexpr void setAt(size_t index, uint32_t rva) noexcept {
        switch (index) {
        case 0: admissionStore = rva; break;
        case 1: rigVeto = rva; break;
        case 2: producerB[0] = rva; break;
        case 3: producerB[1] = rva; break;
        case 4: padReader[0] = rva; break;
        case 5: padReader[1] = rva; break;
        case 6: padReader[2] = rva; break;
        case 7: padReader[3] = rva; break;
        default: break;
        }
    }
};

struct RenderScaleRvaSet {
    uint32_t renderFrame = 0u;
    uint32_t rebuildRenderTargets = 0u;

    constexpr bool allNonZero() const noexcept {
        return renderFrame != 0u && rebuildRenderTargets != 0u;
    }

    constexpr bool operator==(const RenderScaleRvaSet& rhs) const noexcept {
        return renderFrame == rhs.renderFrame &&
               rebuildRenderTargets == rhs.rebuildRenderTargets;
    }

    constexpr uint32_t at(size_t index) const noexcept {
        switch (index) {
        case 0: return renderFrame;
        case 1: return rebuildRenderTargets;
        default: return 0u;
        }
    }

    constexpr void setAt(size_t index, uint32_t rva) noexcept {
        switch (index) {
        case 0: renderFrame = rva; break;
        case 1: rebuildRenderTargets = rva; break;
        default: break;
        }
    }
};

struct RvaCacheData {
    uint32_t schemaVersion = kCacheSchemaVersion;
    PeIdentity identity{};
    bool hasCobraCamera = false;
    uint32_t viewConstRefreshRva = 0u;
    bool cameraInR8 = true;
    bool hasStationOpt = false;
    StationOptRvaSet stationOpt{};
    bool hasRenderScale = false;
    RenderScaleRvaSet renderScale{};
};

// ============================================================================
// Pure Little-Endian Buffer Helpers (Overflow-Safe)
// ============================================================================

namespace detail {

inline bool readBufU16(const uint8_t* base, size_t totalSize, uint64_t off, uint16_t* out) noexcept {
    if (!base || !out || off > totalSize || (totalSize - off) < 2u) return false;
    std::memcpy(out, base + off, sizeof(uint16_t));
    return true;
}

inline bool readBufU32(const uint8_t* base, size_t totalSize, uint64_t off, uint32_t* out) noexcept {
    if (!base || !out || off > totalSize || (totalSize - off) < 4u) return false;
    std::memcpy(out, base + off, sizeof(uint32_t));
    return true;
}

inline double elapsedMsSince(std::chrono::steady_clock::time_point start) noexcept {
    using namespace std::chrono;
    return duration<double, std::milli>(steady_clock::now() - start).count();
}

} // namespace detail

// ============================================================================
// Pure PE32+ / .pdata / UNW_FLAG_CHAININFO Helpers
// ============================================================================

inline bool isReadableRvaSpan(const PeImageView& view, uint32_t rva, size_t len) noexcept {
    if (!view.imageBase || len == 0u) return false;
    const uint64_t start = rva;
    const uint64_t end = start + static_cast<uint64_t>(len);
    if (end < start || end > static_cast<uint64_t>(view.imageSize)) return false;
    for (size_t i = 0; i < view.readableRangeCount; ++i) {
        const auto& r = view.readableRanges[i];
        if (start >= static_cast<uint64_t>(r.startRva) && end <= static_cast<uint64_t>(r.endRva)) {
            return true;
        }
    }
    return false;
}

inline bool readImageU32(const PeImageView& view, uint32_t rva, uint32_t* outVal) noexcept {
    if (!outVal || !isReadableRvaSpan(view, rva, sizeof(uint32_t))) return false;
    std::memcpy(outVal, view.imageBase + rva, sizeof(uint32_t));
    return true;
}

// Parses the 4-byte x64 PE UNWIND_INFO header (Version:3, Flags:5, SizeOfProlog:8,
// CountOfCodes:8, FrameReg/Offset:8). When UNW_FLAG_CHAININFO (0x4) is set, returns
// true and outputs the byte offset from UNWIND_INFO base to the chained RUNTIME_FUNCTION.
inline bool unwindInfoChainedEntryOffset(uint32_t header, size_t* outOffset) noexcept {
    const uint8_t flags = static_cast<uint8_t>((header & 0xFFu) >> 3);
    if ((flags & kUnwFlagChainInfo) == 0u) return false;
    const uint8_t countOfCodes = static_cast<uint8_t>((header >> 16) & 0xFFu);
    const size_t alignedCodes = (static_cast<size_t>(countOfCodes) + 1u) & ~static_cast<size_t>(1u);
    if (outOffset) {
        *outOffset = 4u + alignedCodes * 2u;
    }
    return true;
}

inline bool parsePeImageView(const uint8_t* base, size_t maxBytes, PeImageView* outView) noexcept {
    if (!outView) return false;
    *outView = {};
    if (!base || maxBytes < 0x100u) return false;

    uint16_t dosMagic = 0u;
    uint32_t eLfanew = 0u;
    if (!detail::readBufU16(base, maxBytes, 0u, &dosMagic) || dosMagic != kPeDosMagic) {
        return false;
    }
    if (!detail::readBufU32(base, maxBytes, 0x3Cu, &eLfanew) || eLfanew < 0x40u) {
        return false;
    }

    const uint64_t ntOff = static_cast<uint64_t>(eLfanew);
    uint32_t peSig = 0u;
    if (!detail::readBufU32(base, maxBytes, ntOff, &peSig) || peSig != kPeNtSignature) {
        return false;
    }

    // IMAGE_FILE_HEADER (20 bytes at ntOff + 4)
    const uint64_t fhOff = ntOff + 4u;
    uint16_t machine = 0u;
    uint16_t numSections = 0u;
    uint32_t timeDateStamp = 0u;
    uint16_t optHeaderSize = 0u;
    if (!detail::readBufU16(base, maxBytes, fhOff + 0u, &machine) || machine != kPeMachineAmd64) {
        return false;
    }
    if (!detail::readBufU16(base, maxBytes, fhOff + 2u, &numSections) || numSections == 0u || numSections > 96u) {
        return false;
    }
    if (!detail::readBufU32(base, maxBytes, fhOff + 4u, &timeDateStamp)) {
        return false;
    }
    if (!detail::readBufU16(base, maxBytes, fhOff + 16u, &optHeaderSize) || optHeaderSize < 144u) {
        return false;
    }

    // IMAGE_OPTIONAL_HEADER64 (at ntOff + 24)
    const uint64_t optOff = ntOff + 24u;
    uint16_t optMagic = 0u;
    uint32_t sizeOfImage = 0u;
    uint32_t numDataDirs = 0u;
    if (!detail::readBufU16(base, maxBytes, optOff + 0u, &optMagic) || optMagic != kPeOptMagicPe32P) {
        return false;
    }
    if (!detail::readBufU32(base, maxBytes, optOff + 56u, &sizeOfImage) || sizeOfImage == 0u) {
        return false;
    }
    if (!detail::readBufU32(base, maxBytes, optOff + 108u, &numDataDirs) || numDataDirs <= kPeDirException) {
        return false;
    }

    const uint64_t dirBase = optOff + 112u;
    const uint64_t excDirOff = dirBase + static_cast<uint64_t>(kPeDirException) * 8u;
    if (excDirOff + 8u > optOff + optHeaderSize) {
        return false;
    }

    uint32_t excRva = 0u;
    uint32_t excSize = 0u;
    if (!detail::readBufU32(base, maxBytes, excDirOff + 0u, &excRva) ||
        !detail::readBufU32(base, maxBytes, excDirOff + 4u, &excSize)) {
        return false;
    }
    if (excRva == 0u || excSize < sizeof(RuntimeFunctionEntry)) {
        return false;
    }

    const uint64_t effectiveSize = (std::min)(static_cast<uint64_t>(maxBytes), static_cast<uint64_t>(sizeOfImage));
    if (static_cast<uint64_t>(excRva) + static_cast<uint64_t>(excSize) > effectiveSize) {
        return false;
    }
    if ((excRva % 4u) != 0u) {
        return false;
    }

    const uint64_t secTableOff = optOff + optHeaderSize;
    const uint64_t secTableBytes = static_cast<uint64_t>(numSections) * 40u;
    if (secTableOff > maxBytes || secTableBytes > (maxBytes - secTableOff)) {
        return false;
    }

    bool foundTextByName = false;
    bool foundExecFallback = false;
    uint32_t textStart = 0u;
    uint32_t textSize = 0u;

    for (uint16_t i = 0; i < numSections; ++i) {
        const uint64_t sOff = secTableOff + static_cast<uint64_t>(i) * 40u;
        const char* namePtr = reinterpret_cast<const char*>(base + sOff);
        uint32_t virtualSize = 0u;
        uint32_t virtualAddr = 0u;
        uint32_t characteristics = 0u;
        if (!detail::readBufU32(base, maxBytes, sOff + 8u, &virtualSize) ||
            !detail::readBufU32(base, maxBytes, sOff + 12u, &virtualAddr) ||
            !detail::readBufU32(base, maxBytes, sOff + 36u, &characteristics)) {
            return false;
        }
        if (virtualSize == 0u || static_cast<uint64_t>(virtualAddr) >= effectiveSize) {
            continue;
        }
        const uint32_t clampedSize = static_cast<uint32_t>(
            (std::min)(static_cast<uint64_t>(virtualSize), effectiveSize - static_cast<uint64_t>(virtualAddr)));
        if (std::memcmp(namePtr, ".text\0\0\0", 8) == 0) {
            textStart = virtualAddr;
            textSize = clampedSize;
            foundTextByName = true;
            break;
        }
        if (!foundExecFallback &&
            (characteristics & kPeScnCntCode) != 0u &&
            (characteristics & kPeScnMemExecute) != 0u) {
            textStart = virtualAddr;
            textSize = clampedSize;
            foundExecFallback = true;
        }
    }

    if ((!foundTextByName && !foundExecFallback) || textSize == 0u) {
        return false;
    }

    const size_t pdataCount = static_cast<size_t>(excSize / sizeof(RuntimeFunctionEntry));
    if (pdataCount == 0u) {
        return false;
    }

    PeImageView view{};
    view.imageBase = base;
    view.imageSize = static_cast<size_t>(effectiveSize);
    view.identity = { timeDateStamp, sizeOfImage };
    view.textStartRva = textStart;
    view.textSize = textSize;
    view.pdata = reinterpret_cast<const RuntimeFunctionEntry*>(base + excRva);
    view.pdataCount = pdataCount;
    // Pure buffer view: the entire validated image buffer is readable.
    // Live Win32 wrapper replaces this with VirtualQuery-validated section spans.
    view.readableRanges[0] = { 0u, static_cast<uint32_t>(effectiveSize) };
    view.readableRangeCount = 1u;
    *outView = view;
    return true;
}

inline bool isChainedUnwindEntry(
    const PeImageView& view,
    uint32_t unwindInfoRva,
    bool* outReadable = nullptr) noexcept {
    if (outReadable) *outReadable = false;
    if (unwindInfoRva == 0u || (unwindInfoRva & 1u) != 0u) {
        return false;
    }
    uint32_t header = 0u;
    if (!readImageU32(view, unwindInfoRva, &header)) {
        return false;
    }
    if (outReadable) *outReadable = true;
    size_t unusedOff = 0u;
    return unwindInfoChainedEntryOffset(header, &unusedOff);
}

inline bool isChainedToPrimary(
    const PeImageView& view,
    uint32_t unwindInfoRva,
    uint32_t primaryBeginRva) noexcept {
    uint32_t curUnwindRva = unwindInfoRva;
    for (int depth = 0; depth < kMaxChainDepth; ++depth) {
        if (curUnwindRva == 0u || (curUnwindRva & 1u) != 0u) return false;
        uint32_t header = 0u;
        if (!readImageU32(view, curUnwindRva, &header)) {
            return false;
        }
        size_t chainedOffset = 0u;
        if (!unwindInfoChainedEntryOffset(header, &chainedOffset)) {
            return false;
        }
        const uint64_t chainedRva64 = static_cast<uint64_t>(curUnwindRva) + static_cast<uint64_t>(chainedOffset);
        if (chainedRva64 + 12u > static_cast<uint64_t>(view.imageSize)) {
            return false;
        }
        const uint32_t chainedRva = static_cast<uint32_t>(chainedRva64);
        uint32_t parentBegin = 0u;
        uint32_t parentUnwind = 0u;
        if (!readImageU32(view, chainedRva, &parentBegin) ||
            !readImageU32(view, chainedRva + 8u, &parentUnwind)) {
            return false;
        }
        if (parentBegin == primaryBeginRva) {
            return true;
        }
        curUnwindRva = parentUnwind;
    }
    return false;
}

// Walks contiguous sorted .pdata RUNTIME_FUNCTION entries directly (no OS lookup lock)
// to compute the full byte span of an MSVC shrink-wrapped function with UNW_FLAG_CHAININFO.
inline size_t resolveChainedFunctionSpan(
    const PeImageView& view,
    size_t entryIndex,
    size_t maxSpanBytes = kDefaultMaxChainedSpan) noexcept {
    if (!view.valid() || entryIndex >= view.pdataCount) return 0u;
    const RuntimeFunctionEntry& primary = view.pdata[entryIndex];
    const uint32_t textStart = view.textStartRva;
    const uint32_t textEnd = view.textEndRva();
    if (primary.beginAddress < textStart ||
        primary.endAddress <= primary.beginAddress ||
        primary.endAddress > textEnd) {
        return 0u;
    }

    const uint32_t beginRva = primary.beginAddress;
    uint32_t endRva = primary.endAddress;
    size_t idx = entryIndex + 1u;
    for (int chunk = 0; chunk < kMaxChainedChunks && idx < view.pdataCount; ++chunk, ++idx) {
        if (static_cast<size_t>(endRva - beginRva) >= maxSpanBytes) break;
        const RuntimeFunctionEntry& next = view.pdata[idx];
        if (next.beginAddress != endRva ||
            next.endAddress <= endRva ||
            next.endAddress > textEnd) {
            break;
        }
        if (!isChainedToPrimary(view, next.unwindInfoAddress, beginRva)) {
            break;
        }
        endRva = next.endAddress;
    }
    return static_cast<size_t>(endRva - beginRva);
}

// ============================================================================
// O(log N) .pdata Binary Search Helpers
// ============================================================================

inline bool findPdataEntry(const PeImageView& view, uint32_t rva, size_t* outIndex = nullptr) noexcept {
    if (!view.valid()) return false;
    size_t lo = 0u;
    size_t hi = view.pdataCount;
    while (lo < hi) {
        const size_t mid = lo + (hi - lo) / 2u;
        const uint32_t midBegin = view.pdata[mid].beginAddress;
        if (midBegin < rva) {
            lo = mid + 1u;
        } else {
            hi = mid;
        }
    }
    if (lo < view.pdataCount && view.pdata[lo].beginAddress == rva) {
        if (outIndex) *outIndex = lo;
        return true;
    }
    return false;
}

inline PdataIndexRange findPdataRangeByRva(
    const PeImageView& view,
    uint32_t minRva,
    uint32_t maxRvaInclusive) noexcept {
    PdataIndexRange out{};
    if (!view.valid() || minRva > maxRvaInclusive) return out;

    size_t lo = 0u;
    size_t hi = view.pdataCount;
    while (lo < hi) {
        const size_t mid = lo + (hi - lo) / 2u;
        if (view.pdata[mid].beginAddress < minRva) {
            lo = mid + 1u;
        } else {
            hi = mid;
        }
    }
    const size_t startIdx = lo;

    lo = startIdx;
    hi = view.pdataCount;
    while (lo < hi) {
        const size_t mid = lo + (hi - lo) / 2u;
        if (view.pdata[mid].beginAddress <= maxRvaInclusive) {
            lo = mid + 1u;
        } else {
            hi = mid;
        }
    }
    out.begin = startIdx;
    out.end = lo;
    return out;
}

inline PdataIndexRange findPdataWindow(
    const PeImageView& view,
    uint32_t anchorRva,
    uint32_t windowBytes = kDefaultWindowBytes) noexcept {
    if (!view.valid()) return {};
    const uint32_t textStart = view.textStartRva;
    const uint32_t textEnd = view.textEndRva();
    if (textEnd <= textStart) return {};

    // Underflow-safe clamping when anchorRva < windowBytes
    const uint32_t rawMin = (anchorRva > windowBytes) ? (anchorRva - windowBytes) : 0u;
    const uint32_t minRva = (std::max)(rawMin, textStart);

    // Overflow-safe upper bound clamping
    const uint64_t rawMax64 = static_cast<uint64_t>(anchorRva) + static_cast<uint64_t>(windowBytes);
    const uint32_t maxRva = static_cast<uint32_t>((std::min)(rawMax64, static_cast<uint64_t>(textEnd - 1u)));
    if (minRva > maxRva) return {};
    return findPdataRangeByRva(view, minRva, maxRva);
}

// ============================================================================
// Pure Masked Pattern Matching & Uniqueness-Enforcing Scanner
// ============================================================================

inline bool matchMaskedPattern(
    const uint8_t* code,
    size_t funcSpan,
    const MaskedPattern& pat) noexcept {
    if (!code || !pat.bytes || !pat.mask || pat.length == 0u) return false;
    if (funcSpan < static_cast<size_t>(pat.length)) return false;
    if (pat.minFuncSize != 0u && funcSpan < static_cast<size_t>(pat.minFuncSize)) return false;
    if (pat.maxFuncSize != 0u && funcSpan > static_cast<size_t>(pat.maxFuncSize)) return false;

    for (uint16_t i = 0u; i < pat.length; ++i) {
        const uint8_t m = pat.mask[i];
        if (m == 0x00u) continue;
        if ((code[i] & m) != (pat.bytes[i] & m)) {
            return false;
        }
    }
    return true;
}

template <typename Predicate>
inline bool verifyCandidateAtRva(
    const PeImageView& view,
    uint32_t rva,
    const MaskedPattern* patternOpt,
    Predicate&& extraPred,
    size_t* outSpan = nullptr,
    size_t maxSpanBytes = kDefaultMaxChainedSpan) noexcept {
    if (outSpan) *outSpan = 0u;
    if (!view.valid()) return false;
    const uint32_t textStart = view.textStartRva;
    const uint32_t textEnd = view.textEndRva();
    if (rva < textStart || rva >= textEnd) return false;

    size_t entryIdx = 0u;
    if (!findPdataEntry(view, rva, &entryIdx)) return false;
    const RuntimeFunctionEntry& entry = view.pdata[entryIdx];
    if (entry.endAddress <= entry.beginAddress || entry.endAddress > textEnd) return false;

    bool unwindReadable = false;
    const bool chained = isChainedUnwindEntry(view, entry.unwindInfoAddress, &unwindReadable);
    if (!unwindReadable || chained) return false;

    const size_t fullSpan = resolveChainedFunctionSpan(view, entryIdx, maxSpanBytes);
    if (fullSpan == 0u) return false;
    if (!isReadableRvaSpan(view, rva, fullSpan)) return false;

    const uint8_t* code = view.imageBase + rva;
    if (patternOpt && !matchMaskedPattern(code, fullSpan, *patternOpt)) {
        return false;
    }
    if (!extraPred(code, fullSpan)) {
        return false;
    }
    if (outSpan) *outSpan = fullSpan;
    return true;
}

// Fail-closed uniqueness gate: ALWAYS scans the ENTIRE [range.begin, range.end) range.
// Never breaks on the first match. Returns kOk iff matchCount == 1.
template <typename Predicate>
inline ResolveResult scanPdataRange(
    const PeImageView& view,
    PdataIndexRange range,
    const MaskedPattern* patternOpt,
    Predicate&& extraPred,
    size_t maxSpanBytes = kDefaultMaxChainedSpan) noexcept {
    const auto t0 = std::chrono::steady_clock::now();
    ResolveResult res{};
    if (!view.valid()) {
        res.status = ResolveStatus::kInvalidImage;
        return res;
    }
    if (range.begin >= range.end || range.end > view.pdataCount) {
        res.status = ResolveStatus::kNotFound;
        res.elapsedMs = detail::elapsedMsSince(t0);
        return res;
    }

    const uint32_t textStart = view.textStartRva;
    const uint32_t textEnd = view.textEndRva();
    const bool hasFastB0 = (patternOpt && patternOpt->bytes && patternOpt->mask &&
                            patternOpt->length >= 1u && patternOpt->mask[0] == 0xFFu);
    const bool hasFastB1 = (patternOpt && patternOpt->bytes && patternOpt->mask &&
                            patternOpt->length >= 2u && patternOpt->mask[1] == 0xFFu);
    const uint8_t fastB0 = hasFastB0 ? patternOpt->bytes[0] : 0u;
    const uint8_t fastB1 = hasFastB1 ? patternOpt->bytes[1] : 0u;
    const size_t minPatBytes = (patternOpt && patternOpt->bytes && patternOpt->mask)
        ? static_cast<size_t>(patternOpt->length)
        : 0u;

    uint32_t lastRva = 0u;
    size_t lastSpan = 0u;

    for (size_t i = range.begin; i < range.end; ++i) {
        ++res.scannedEntries;
        const RuntimeFunctionEntry& entry = view.pdata[i];
        const uint32_t beginRva = entry.beginAddress;
        const uint32_t endRva = entry.endAddress;
        if (beginRva < textStart || endRva <= beginRva || beginRva >= textEnd || endRva > textEnd) {
            continue;
        }
        if (minPatBytes != 0u && static_cast<size_t>(textEnd - beginRva) < minPatBytes) {
            continue;
        }

        const uint8_t* code = view.imageBase + beginRva;
        // Fast fixed-byte prefilter avoids reading .rdata UNWIND_INFO for non-matching entries.
        if (hasFastB0) {
            if (!isReadableRvaSpan(view, beginRva, hasFastB1 ? 2u : 1u)) continue;
            if (code[0] != fastB0) continue;
            if (hasFastB1 && code[1] != fastB1) continue;
        }

        // Skip UNW_FLAG_CHAININFO tail chunks; only primary function entries are valid hooks.
        bool unwindReadable = false;
        const bool chained = isChainedUnwindEntry(view, entry.unwindInfoAddress, &unwindReadable);
        if (!unwindReadable || chained) {
            continue;
        }

        const size_t fullSpan = resolveChainedFunctionSpan(view, i, maxSpanBytes);
        if (fullSpan == 0u || !isReadableRvaSpan(view, beginRva, fullSpan)) {
            continue;
        }
        if (patternOpt && !matchMaskedPattern(code, fullSpan, *patternOpt)) {
            continue;
        }
        if (!extraPred(code, fullSpan)) {
            continue;
        }

        ++res.matchCount;
        lastRva = beginRva;
        lastSpan = fullSpan;
    }

    if (res.matchCount == 1u) {
        res.status = ResolveStatus::kOk;
        res.rva = lastRva;
        res.funcSpan = lastSpan;
    } else if (res.matchCount >= 2u) {
        res.status = ResolveStatus::kAmbiguous;
        res.rva = 0u;
        res.funcSpan = 0u;
    } else {
        res.status = ResolveStatus::kNotFound;
    }
    res.elapsedMs = detail::elapsedMsSince(t0);
    return res;
}

template <typename Predicate>
inline ResolveResult resolveFunction(
    const PeImageView& view,
    uint32_t cachedRva,
    const uint32_t* knownRvas,
    size_t knownRvaCount,
    uint32_t windowAnchorRva,
    const MaskedPattern* patternOpt,
    Predicate&& extraPred,
    bool allowRuntimeScan,
    uint32_t windowBytes = kDefaultWindowBytes,
    size_t maxSpanBytes = kDefaultMaxChainedSpan) noexcept {
    const auto t0 = std::chrono::steady_clock::now();
    ResolveResult res{};
    if (!view.valid()) {
        res.status = ResolveStatus::kInvalidImage;
        return res;
    }

    // Tier 0: Disk cache hint (ALWAYS re-verified against live PE bytes + pattern)
    if (allowRuntimeScan && cachedRva != 0u) {
        size_t span = 0u;
        if (verifyCandidateAtRva(view, cachedRva, patternOpt, extraPred, &span, maxSpanBytes)) {
            res.status = ResolveStatus::kOk;
            res.tier = ResolveTier::kTier0Cache;
            res.rva = cachedRva;
            res.funcSpan = span;
            res.matchCount = 1u;
            res.scannedEntries = 1u;
            res.elapsedMs = detail::elapsedMsSince(t0);
            return res;
        }
    }

    // Tier 1: Built-in verified build profile RVAs
    if (knownRvas && knownRvaCount > 0u) {
        for (size_t i = 0; i < knownRvaCount; ++i) {
            if (knownRvas[i] == 0u) continue;
            size_t span = 0u;
            if (verifyCandidateAtRva(view, knownRvas[i], patternOpt, extraPred, &span, maxSpanBytes)) {
                res.status = ResolveStatus::kOk;
                res.tier = ResolveTier::kTier1Profile;
                res.rva = knownRvas[i];
                res.funcSpan = span;
                res.matchCount = 1u;
                res.scannedEntries = i + 1u;
                res.elapsedMs = detail::elapsedMsSince(t0);
                return res;
            }
        }
    }

    if (!allowRuntimeScan) {
        res.status = ResolveStatus::kScanDisabled;
        res.tier = ResolveTier::kTier1Profile;
        res.elapsedMs = detail::elapsedMsSince(t0);
        return res;
    }

    // Tier 2: Local .pdata window ([anchor - windowBytes, anchor + windowBytes])
    if (windowAnchorRva != 0u) {
        const PdataIndexRange win = findPdataWindow(view, windowAnchorRva, windowBytes);
        if (win.begin < win.end) {
            ResolveResult winRes = scanPdataRange(view, win, patternOpt, extraPred, maxSpanBytes);
            winRes.tier = ResolveTier::kTier2Window;
            winRes.elapsedMs = detail::elapsedMsSince(t0);
            if (winRes.status == ResolveStatus::kOk || winRes.status == ResolveStatus::kAmbiguous) {
                return winRes;
            }
        }
    }

    // Tier 3: Full .pdata table scan within .text
    const PdataIndexRange full = { 0u, view.pdataCount };
    ResolveResult fullRes = scanPdataRange(view, full, patternOpt, extraPred, maxSpanBytes);
    fullRes.tier = ResolveTier::kTier3Full;
    fullRes.elapsedMs = detail::elapsedMsSince(t0);
    return fullRes;
}

// ============================================================================
// Pure StationOpt Cluster Sanity-Check & Atomic 8-Hook Resolver
// ============================================================================

inline bool checkPadReaderCluster(
    uint32_t r1,
    uint32_t r2,
    uint32_t r3,
    uint32_t maxSpread = kPadClusterMaxSpread,
    uint32_t* outSpread = nullptr) noexcept {
    if (r1 == 0u || r2 == 0u || r3 == 0u) {
        if (outSpread) *outSpread = 0u;
        return false;
    }
    const uint32_t lo = (std::min)({ r1, r2, r3 });
    const uint32_t hi = (std::max)({ r1, r2, r3 });
    const uint32_t spread = hi - lo;
    if (outSpread) *outSpread = spread;
    return spread <= maxSpread;
}

struct StationOptHookSpec {
    const char* name = "";
    uint32_t anchorRva = 0u;
    MaskedPattern pattern{};
    bool (*extraVerify)(const uint8_t* code, size_t span) noexcept = nullptr;
};

struct StationOptProfile {
    uint32_t buildNumber = 0u;
    StationOptRvaSet rvas{};
};

struct StationOptResolveResult {
    ResolveStatus status = ResolveStatus::kNotFound;
    ResolveTier tier = ResolveTier::kNone;
    uint32_t matchedBuild = 0u;
    StationOptRvaSet rvas{};
    bool clusterFailed = false;
    uint32_t clusterSpread = 0u;
    int failedHookIndex = -1;
    const char* failedHookName = nullptr;
    ResolveResult failedHookResult{};
    double elapsedMs = 0.0;
};

inline StationOptResolveResult resolveStationOptAtomic(
    const PeImageView& view,
    const StationOptRvaSet* cachedSetOpt,
    const StationOptProfile* profiles,
    size_t profileCount,
    const std::array<StationOptHookSpec, 8>& specs,
    bool allowRuntimeScan,
    bool tier1RequireMaskedPatterns = false,
    uint32_t windowBytes = kDefaultWindowBytes,
    size_t maxSpanBytes = kDefaultMaxChainedSpan) noexcept {
    const auto t0 = std::chrono::steady_clock::now();
    StationOptResolveResult out{};
    if (!view.valid()) {
        out.status = ResolveStatus::kInvalidImage;
        return out;
    }

    auto verifySet = [&](const StationOptRvaSet& set, bool requirePattern, int* outFailIdx) -> bool {
        if (!set.allNonZero()) {
            if (outFailIdx) *outFailIdx = 0;
            return false;
        }
        for (size_t i = 0; i < 8u; ++i) {
            const uint32_t rva = set.at(i);
            const MaskedPattern* patPtr = (requirePattern && specs[i].pattern.length > 0u)
                ? &specs[i].pattern
                : nullptr;
            auto pred = [&](const uint8_t* code, size_t span) noexcept -> bool {
                return specs[i].extraVerify ? specs[i].extraVerify(code, span) : true;
            };
            if (!verifyCandidateAtRva(view, rva, patPtr, pred, nullptr, maxSpanBytes)) {
                if (outFailIdx) *outFailIdx = static_cast<int>(i);
                return false;
            }
        }
        uint32_t spread = 0u;
        if (!checkPadReaderCluster(set.padReader[1], set.padReader[2], set.padReader[3],
                                   kPadClusterMaxSpread, &spread)) {
            if (outFailIdx) *outFailIdx = -2;
            return false;
        }
        return true;
    };

    // Tier 0: Disk cache hint (strictly re-verified with full MaskedPatterns + verifiers + cluster)
    if (allowRuntimeScan && cachedSetOpt && cachedSetOpt->allNonZero()) {
        int failIdx = -1;
        if (verifySet(*cachedSetOpt, true, &failIdx)) {
            uint32_t spread = 0u;
            checkPadReaderCluster(cachedSetOpt->padReader[1], cachedSetOpt->padReader[2],
                                  cachedSetOpt->padReader[3], kPadClusterMaxSpread, &spread);
            out.status = ResolveStatus::kOk;
            out.tier = ResolveTier::kTier0Cache;
            out.rvas = *cachedSetOpt;
            out.clusterSpread = spread;
            out.elapsedMs = detail::elapsedMsSince(t0);
            return out;
        }
    }

    // Tier 1: Built-in verified build profiles
    if (profiles && profileCount > 0u) {
        for (size_t p = 0; p < profileCount; ++p) {
            int failIdx = -1;
            if (verifySet(profiles[p].rvas, tier1RequireMaskedPatterns, &failIdx)) {
                uint32_t spread = 0u;
                checkPadReaderCluster(profiles[p].rvas.padReader[1],
                                      profiles[p].rvas.padReader[2],
                                      profiles[p].rvas.padReader[3],
                                      kPadClusterMaxSpread, &spread);
                out.status = ResolveStatus::kOk;
                out.tier = ResolveTier::kTier1Profile;
                out.matchedBuild = profiles[p].buildNumber;
                out.rvas = profiles[p].rvas;
                out.clusterSpread = spread;
                out.elapsedMs = detail::elapsedMsSince(t0);
                return out;
            }
        }
    }

    if (!allowRuntimeScan) {
        out.status = ResolveStatus::kScanDisabled;
        out.tier = ResolveTier::kTier1Profile;
        out.elapsedMs = detail::elapsedMsSince(t0);
        return out;
    }

    // Tier 2 -> Tier 3: All-or-nothing atomic resolution for all 8 hooks
    StationOptRvaSet resolved{};
    ResolveTier maxTier = ResolveTier::kTier2Window;
    for (size_t i = 0; i < 8u; ++i) {
        const MaskedPattern* patPtr = (specs[i].pattern.length > 0u) ? &specs[i].pattern : nullptr;
        auto pred = [&](const uint8_t* code, size_t span) noexcept -> bool {
            return specs[i].extraVerify ? specs[i].extraVerify(code, span) : true;
        };
        // Skip Tier 0/1 inside per-hook scan since whole-profile Tier 0/1 already ran above.
        const ResolveResult r = resolveFunction(
            view, 0u, nullptr, 0u, specs[i].anchorRva, patPtr, pred,
            /*allowRuntimeScan=*/true, windowBytes, maxSpanBytes);
        if (r.status != ResolveStatus::kOk) {
            out.status = r.status;
            out.tier = r.tier;
            out.rvas = {};
            out.failedHookIndex = static_cast<int>(i);
            out.failedHookName = specs[i].name;
            out.failedHookResult = r;
            out.elapsedMs = detail::elapsedMsSince(t0);
            return out;
        }
        resolved.setAt(i, r.rva);
        if (static_cast<uint8_t>(r.tier) > static_cast<uint8_t>(maxTier)) {
            maxTier = r.tier;
        }
    }

    uint32_t spread = 0u;
    if (!checkPadReaderCluster(resolved.padReader[1], resolved.padReader[2], resolved.padReader[3],
                               kPadClusterMaxSpread, &spread)) {
        out.status = ResolveStatus::kNotFound;
        out.tier = maxTier;
        out.rvas = {};
        out.clusterFailed = true;
        out.clusterSpread = spread;
        out.elapsedMs = detail::elapsedMsSince(t0);
        return out;
    }

    out.status = ResolveStatus::kOk;
    out.tier = maxTier;
    out.rvas = resolved;
    out.clusterSpread = spread;
    out.elapsedMs = detail::elapsedMsSince(t0);
    return out;
}

// ============================================================================
// Pure RenderScale Atomic 2-Hook Resolver (ENG-01)
// ============================================================================

inline constexpr size_t kRenderScaleMaxChainedSpan = 0x3000u; // RenderFrame is 0x17E2 bytes

struct RenderScaleHookSpec {
    const char* name = "";
    uint32_t anchorRva = 0u;
    MaskedPattern pattern{};
    bool (*extraVerify)(const uint8_t* code, size_t span) noexcept = nullptr;
};

struct RenderScaleProfile {
    uint32_t buildNumber = 0u;
    RenderScaleRvaSet rvas{};
};

struct RenderScaleResolveResult {
    ResolveStatus status = ResolveStatus::kNotFound;
    ResolveTier tier = ResolveTier::kNone;
    uint32_t matchedBuild = 0u;
    RenderScaleRvaSet rvas{};
    int failedHookIndex = -1;
    const char* failedHookName = nullptr;
    ResolveResult failedHookResult{};
    double elapsedMs = 0.0;
};

inline RenderScaleResolveResult resolveRenderScaleAtomic(
    const PeImageView& view,
    const RenderScaleRvaSet* cachedSetOpt,
    const RenderScaleProfile* profiles,
    size_t profileCount,
    const std::array<RenderScaleHookSpec, 2>& specs,
    bool allowRuntimeScan,
    bool tier1RequireMaskedPatterns = true,
    uint32_t windowBytes = kDefaultWindowBytes,
    size_t maxSpanBytes = kRenderScaleMaxChainedSpan) noexcept {
    const auto t0 = std::chrono::steady_clock::now();
    RenderScaleResolveResult out{};
    if (!view.valid()) {
        out.status = ResolveStatus::kInvalidImage;
        return out;
    }

    auto verifySet = [&](const RenderScaleRvaSet& set, bool requirePattern, int* outFailIdx) -> bool {
        if (!set.allNonZero()) {
            if (outFailIdx) *outFailIdx = 0;
            return false;
        }
        for (size_t i = 0; i < 2u; ++i) {
            const uint32_t rva = set.at(i);
            const MaskedPattern* patPtr = (requirePattern && specs[i].pattern.length > 0u)
                ? &specs[i].pattern
                : nullptr;
            auto pred = [&](const uint8_t* code, size_t span) noexcept -> bool {
                return specs[i].extraVerify ? specs[i].extraVerify(code, span) : true;
            };
            if (!verifyCandidateAtRva(view, rva, patPtr, pred, nullptr, maxSpanBytes)) {
                if (outFailIdx) *outFailIdx = static_cast<int>(i);
                return false;
            }
        }
        return true;
    };

    // Tier 0: Disk cache hint (strictly re-verified with full MaskedPatterns + verifiers)
    if (allowRuntimeScan && cachedSetOpt && cachedSetOpt->allNonZero()) {
        int failIdx = -1;
        if (verifySet(*cachedSetOpt, true, &failIdx)) {
            out.status = ResolveStatus::kOk;
            out.tier = ResolveTier::kTier0Cache;
            out.rvas = *cachedSetOpt;
            out.elapsedMs = detail::elapsedMsSince(t0);
            return out;
        }
    }

    // Tier 1: Built-in verified build profiles
    if (profiles && profileCount > 0u) {
        for (size_t p = 0; p < profileCount; ++p) {
            int failIdx = -1;
            if (verifySet(profiles[p].rvas, tier1RequireMaskedPatterns, &failIdx)) {
                out.status = ResolveStatus::kOk;
                out.tier = ResolveTier::kTier1Profile;
                out.matchedBuild = profiles[p].buildNumber;
                out.rvas = profiles[p].rvas;
                out.elapsedMs = detail::elapsedMsSince(t0);
                return out;
            }
        }
    }

    if (!allowRuntimeScan) {
        out.status = ResolveStatus::kScanDisabled;
        out.tier = ResolveTier::kTier1Profile;
        out.elapsedMs = detail::elapsedMsSince(t0);
        return out;
    }

    // Tier 2 -> Tier 3: All-or-nothing atomic resolution for both RenderScale hooks
    RenderScaleRvaSet resolved{};
    ResolveTier maxTier = ResolveTier::kTier2Window;
    for (size_t i = 0; i < 2u; ++i) {
        const MaskedPattern* patPtr = (specs[i].pattern.length > 0u) ? &specs[i].pattern : nullptr;
        auto pred = [&](const uint8_t* code, size_t span) noexcept -> bool {
            return specs[i].extraVerify ? specs[i].extraVerify(code, span) : true;
        };
        const ResolveResult r = resolveFunction(
            view, 0u, nullptr, 0u, specs[i].anchorRva, patPtr, pred,
            /*allowRuntimeScan=*/true, windowBytes, maxSpanBytes);
        if (r.status != ResolveStatus::kOk) {
            out.status = r.status;
            out.tier = r.tier;
            out.rvas = {};
            out.failedHookIndex = static_cast<int>(i);
            out.failedHookName = specs[i].name;
            out.failedHookResult = r;
            out.elapsedMs = detail::elapsedMsSince(t0);
            return out;
        }
        resolved.setAt(i, r.rva);
        if (static_cast<uint8_t>(r.tier) > static_cast<uint8_t>(maxTier)) {
            maxTier = r.tier;
        }
    }

    out.status = ResolveStatus::kOk;
    out.tier = maxTier;
    out.rvas = resolved;
    out.elapsedMs = detail::elapsedMsSince(t0);
    return out;
}

// ============================================================================
// Pure Disk Cache Serialization (edpe_rva_cache.ini)
// ============================================================================

std::string serializeRvaCache(const RvaCacheData& cache);
bool parseRvaCache(const std::string& text, const PeIdentity& expectedIdentity, RvaCacheData* outCache) noexcept;

// ============================================================================
// Runtime Win32 Helpers (Implemented in src/rva_resolver.cpp)
// ============================================================================

bool getCurrentExecutablePeView(PeImageView* outView) noexcept;
std::filesystem::path getDefaultRvaCachePath();
bool loadRvaCacheFile(const std::filesystem::path& path, const PeIdentity& expectedId, RvaCacheData* outCache);
bool saveRvaCacheFile(const std::filesystem::path& path, const RvaCacheData& cache);
bool loadDefaultRvaCache(const PeIdentity& expectedId, RvaCacheData* outCache);
bool updateDefaultRvaCacheCobraCamera(const PeIdentity& id, uint32_t rva, bool cameraInR8);
bool updateDefaultRvaCacheStationOpt(const PeIdentity& id, const StationOptRvaSet& set);
bool updateDefaultRvaCacheRenderScale(const PeIdentity& id, const RenderScaleRvaSet& set);

} // namespace edpe::rva_resolver
