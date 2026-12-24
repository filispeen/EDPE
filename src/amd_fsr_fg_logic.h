#pragma once

// Pure, header-only logic for AMD FidelityFX Frame Generation provider version negotiation
// and persistent evaluate-failure gating (no D3D, no FidelityFX SDK, no Windows headers), so it
// can be unit tested on the CPU without a GPU or mismatched driver DLLs.

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

namespace edpe {
namespace fg_logic {

// Disable FG (until reselected) after this many active evaluations in a row fail.
constexpr uint32_t kMaxConsecutiveEvalFailures = 3;

struct FgVersion {
    uint32_t major = 0;
    uint32_t minor = 0;
    uint32_t patch = 0;
    bool isDriverOverride = false;
};

// Matches FFX_FRAMEGENERATION_MAKE_VERSION / FFX_FRAMEGENERATION_SWAPCHAIN_DX12_MAKE_VERSION.
constexpr uint32_t encodeFfxVersion(uint32_t major, uint32_t minor, uint32_t patch) {
    return (major << 22) | (minor << 12) | patch;
}

inline void decodeFfxVersion(uint32_t encoded, uint32_t* outMajor, uint32_t* outMinor, uint32_t* outPatch) {
    if (outMajor) *outMajor = (encoded >> 22) & 0x3FFu;
    if (outMinor) *outMinor = (encoded >> 12) & 0x3FFu;
    if (outPatch) *outPatch = encoded & 0xFFFu;
}

// Parses "major.minor.patch" (with optional leading whitespace and optional trailing " *" driver tag).
inline bool parseFgVersion(const char* text, FgVersion* out) {
    if (!text) return false;
    while (*text && std::isspace(static_cast<unsigned char>(*text))) {
        ++text;
    }
    unsigned maj = 0, min = 0, pat = 0;
    int consumed = 0;
    if (std::sscanf(text, "%u.%u.%u%n", &maj, &min, &pat, &consumed) != 3) {
        return false;
    }
    bool driverOverride = false;
    for (const char* p = text + consumed; *p; ++p) {
        if (*p == '*') {
            driverOverride = true;
            break;
        }
    }
    if (out) {
        out->major = maj;
        out->minor = min;
        out->patch = pat;
        out->isDriverOverride = driverOverride;
    }
    return true;
}

inline bool fgVersionLess(const FgVersion& a, const FgVersion& b) {
    if (a.major != b.major) return a.major < b.major;
    if (a.minor != b.minor) return a.minor < b.minor;
    return a.patch < b.patch;
}

inline std::string formatFgProviderList(const std::vector<std::string>& names) {
    std::string text;
    for (size_t i = 0; i < names.size(); ++i) {
        if (i) text += ", ";
        FgVersion v{};
        if (parseFgVersion(names[i].c_str(), &v)) {
            char buf[48]{};
            std::snprintf(buf, sizeof(buf), "%u.%u.%u%s",
                          v.major, v.minor, v.patch, v.isDriverOverride ? " *" : "");
            text += buf;
        } else if (names[i].empty()) {
            text += "?";
        } else {
            text += names[i].substr(0, 24);
        }
    }
    return text;
}

struct FgCreateAttempt {
    uint64_t overrideVersionId = 0;
    uint32_t apiVersion = 0;
    bool includeVersionDesc = true;
};

// Builds a deduplicated, descending list of FrameGeneration context-creation attempts.
// Clamping the requested API version to the highest offered provider prevents driver/older
// runtimes (e.g. 4.0.1 * when EDPE compiled against 4.0.2) from rejecting version > provider.
inline std::vector<FgCreateAttempt> buildFgContextAttempts(
    uint32_t compiledVersion,
    const std::vector<uint64_t>& offeredIds,
    const std::vector<std::string>& offeredNames) {
    std::vector<FgCreateAttempt> attempts;
    auto pushUnique = [&](uint64_t overrideId, uint32_t apiVer, bool includeVer) {
        for (const auto& existing : attempts) {
            if (existing.overrideVersionId == overrideId &&
                existing.includeVersionDesc == includeVer &&
                (!includeVer || existing.apiVersion == apiVer)) {
                return;
            }
        }
        attempts.push_back(FgCreateAttempt{overrideId, includeVer ? apiVer : 0u, includeVer});
    };

    struct ParsedEntry {
        size_t index = 0;
        FgVersion ver{};
        uint32_t encoded = 0;
    };
    std::vector<ParsedEntry> parsed;
    parsed.reserve(offeredNames.size());
    bool anyDriverOverride = false;
    for (size_t i = 0; i < offeredNames.size(); ++i) {
        FgVersion v{};
        if (parseFgVersion(offeredNames[i].c_str(), &v)) {
            if (v.isDriverOverride) anyDriverOverride = true;
            parsed.push_back(ParsedEntry{i, v, encodeFfxVersion(v.major, v.minor, v.patch)});
        }
    }

    if (!parsed.empty()) {
        std::vector<ParsedEntry> sorted = parsed;
        std::sort(sorted.begin(), sorted.end(), [](const ParsedEntry& a, const ParsedEntry& b) {
            return fgVersionLess(b.ver, a.ver);
        });
        const uint32_t maxClamped = (std::min)(compiledVersion, sorted.front().encoded);
        pushUnique(0, maxClamped, true);
        for (const auto& e : sorted) {
            if (e.encoded <= compiledVersion) {
                pushUnique(0, e.encoded, true);
            }
        }
    } else if (compiledVersion != 0) {
        pushUnique(0, compiledVersion, true);
    }

    static constexpr uint32_t kFallbackLadder[] = {
        encodeFfxVersion(4, 0, 2),
        encodeFfxVersion(4, 0, 1),
        encodeFfxVersion(4, 0, 0),
        encodeFfxVersion(3, 1, 6),
        encodeFfxVersion(3, 1, 5),
    };
    for (const uint32_t v : kFallbackLadder) {
        if (compiledVersion == 0 || v <= compiledVersion) {
            pushUnique(0, v, true);
        }
    }

    pushUnique(0, 0, false);

    // If a driver override (*) exists alongside an explicit bundled DLL provider ID, add a fallback
    // to the highest-version bundled provider via ffxOverrideVersion in case the driver provider fails.
    if (anyDriverOverride && offeredIds.size() == offeredNames.size()) {
        const ParsedEntry* bestBundled = nullptr;
        for (const auto& e : parsed) {
            if (!e.ver.isDriverOverride && offeredIds[e.index] != 0) {
                if (!bestBundled || fgVersionLess(bestBundled->ver, e.ver)) {
                    bestBundled = &e;
                }
            }
        }
        if (bestBundled) {
            const uint64_t bundledId = offeredIds[bestBundled->index];
            const uint32_t bundledApi = (compiledVersion != 0)
                                            ? (std::min)(compiledVersion, bestBundled->encoded)
                                            : bestBundled->encoded;
            pushUnique(bundledId, bundledApi, true);
            pushUnique(bundledId, 0, false);
        }
    }

    return attempts;
}

// Builds deduplicated descending API versions for SwapChainWrapDX12 creation, ending in 0 (omit verDesc).
inline std::vector<uint32_t> buildSwapChainVersionCandidates(uint32_t compiledVersion) {
    std::vector<uint32_t> candidates;
    auto pushUnique = [&](uint32_t ver) {
        for (uint32_t existing : candidates) {
            if (existing == ver) return;
        }
        candidates.push_back(ver);
    };
    if (compiledVersion != 0) {
        pushUnique(compiledVersion);
    }
    static constexpr uint32_t kScLadder[] = {
        encodeFfxVersion(4, 0, 0),
        encodeFfxVersion(3, 1, 7),
        encodeFfxVersion(3, 1, 6),
        encodeFfxVersion(3, 1, 5),
    };
    for (const uint32_t v : kScLadder) {
        if (compiledVersion == 0 || v <= compiledVersion) {
            pushUnique(v);
        }
    }
    pushUnique(0);
    return candidates;
}

struct PersistentEvalFailureGate {
    uint32_t consecutive = 0;

    void reset() { consecutive = 0; }

    // Returns true once consecutive failures reach kMaxConsecutiveEvalFailures.
    bool onFailure() { return ++consecutive >= kMaxConsecutiveEvalFailures; }
};

// Pre-dilation of motion vectors in EDPE is only valid for NVIDIA DLSS-G when explicitly enabled.
// AMD FSR FG 3.1.6 always runs its own 3x3 nearest-depth dilation inside PrepareV2
// (ReconstructAndDilate), so pre-dilating MVs in EDPE would double-dilate to a 5x5 halo
// mismatched against 3x3 depth dilation.
inline constexpr bool shouldPreDilateMotionVectorsForFg(
    bool configDilateMvec,
    bool isNvidiaDlssG,
    bool fgMotionNeeded,
    bool fgInitFailed,
    bool zeroMotionVectors) noexcept {
    return configDilateMvec && isNvidiaDlssG && fgMotionNeeded && !fgInitFailed && !zeroMotionVectors;
}

// Keep presentColor bit-identical to HUDLessColor on non-UI pixels when FG is active:
// post-upscale TPDF dither (+/-1 LSB sRGB) on dark 3D surfaces triggers a large relative
// linear-luminance delta in FSR FG CalculateStaticContentFactor, causing static UI
// extraction to blend the un-interpolated current frame over the interpolated result.
inline constexpr bool shouldApplyPostUpscaleOutputDither(
    bool bloomDitherEnabled,
    bool fgActive) noexcept {
    return bloomDitherEnabled && !fgActive;
}

// When Pass 52 main tonemap is dithered while s_visor_ldr_tex is rendered undithered,
// subtracting activeColorInputSrv from s_visor_ldr_tex injects +/-1 LSB noise across the
// whole frame. Rendering a separate undithered clean LDR keeps visorDelta == 0 outside HUD pixels.
inline constexpr bool shouldRenderSeparateVisorCleanLdr(
    bool mainTonemapDithered,
    bool hdrSlotResChanged,
    bool hdrDirtiedAfterVisor) noexcept {
    return mainTonemapDithered || hdrSlotResChanged || hdrDirtiedAfterVisor;
}

} // namespace fg_logic
} // namespace edpe
