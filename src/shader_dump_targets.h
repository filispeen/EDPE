#pragma once

#include <array>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <string>
#include <string_view>
#include <vector>

namespace edpe {

enum class ShaderDumpStage : uint8_t {
    Pixel = 0,
    Compute = 1,
    Vertex = 2,
};

struct ShaderDumpTarget {
    ShaderDumpStage stage;
    uint64_t hash;
    const char* label;
};

// Optimization target shaders (Tier-1 verified GO + GPU-06 Phase 2 asteroid ring & cockpit glass).
// Used to give descriptive filename prefixes when dumping shaders in DEV mode.
inline constexpr std::array<ShaderDumpTarget, 8> kDevShaderDumpTargets = {{
    {ShaderDumpStage::Compute, 0x5998146D464F5C0EULL, "DefLight_CS"},
    {ShaderDumpStage::Pixel,   0x2DB678B6B558B604ULL, "DefLight_PS"},
    {ShaderDumpStage::Pixel,   0xA06033D8A3015744ULL, "DefLight_PS"},
    {ShaderDumpStage::Compute, 0x9347F8FC2DCE0248ULL, "SSAO_CS"},
    {ShaderDumpStage::Pixel,   0x17ED468598A11890ULL, "OthRas_PS"},
    {ShaderDumpStage::Pixel,   0x447F4426B84FDA59ULL, "DefLight_PS"},
    {ShaderDumpStage::Pixel,   0x59A23EE4E4F29063ULL, "DefLight_PS"},
    {ShaderDumpStage::Pixel,   0xF36532A719856B86ULL, "DefLight_PS"},
}};

inline constexpr const char* shaderDumpStageLabel(ShaderDumpStage stage) noexcept {
    switch (stage) {
        case ShaderDumpStage::Pixel:   return "PS";
        case ShaderDumpStage::Compute: return "CS";
        case ShaderDumpStage::Vertex:  return "VS";
    }
    return "SH";
}

inline constexpr int findShaderDumpTargetIndex(ShaderDumpStage stage, uint64_t hash) noexcept {
    for (size_t i = 0; i < kDevShaderDumpTargets.size(); ++i) {
        if (kDevShaderDumpTargets[i].stage == stage && kDevShaderDumpTargets[i].hash == hash) {
            return static_cast<int>(i);
        }
    }
    return -1;
}

inline std::string formatShaderDumpStem(const ShaderDumpTarget& target) {
    char buf[96];
    std::snprintf(buf, sizeof(buf), "%s_%016llX",
        target.label, static_cast<unsigned long long>(target.hash));
    return std::string(buf);
}

inline std::string formatShaderDumpStem(ShaderDumpStage stage, uint64_t hash) {
    const int idx = findShaderDumpTargetIndex(stage, hash);
    if (idx >= 0) {
        return formatShaderDumpStem(kDevShaderDumpTargets[static_cast<size_t>(idx)]);
    }
    char buf[64];
    std::snprintf(buf, sizeof(buf), "%s_%016llX",
        shaderDumpStageLabel(stage), static_cast<unsigned long long>(hash));
    return std::string(buf);
}

struct ShaderDumpFilter {
    bool dumpAllPixel = false;
    bool dumpAllCompute = false;
    bool dumpAllVertex = false;
    bool dumpKnownTargets = false;
    std::vector<uint64_t> explicitHashes;

    bool isActive() const noexcept {
        return dumpAllPixel || dumpAllCompute || dumpAllVertex || dumpKnownTargets || !explicitHashes.empty();
    }
};

namespace detail {

inline bool parseHexHash64(std::string_view token, uint64_t& out) noexcept {
    if (token.size() >= 2 && token[0] == '0' && (token[1] == 'x' || token[1] == 'X')) {
        token.remove_prefix(2);
    }
    if (token.empty() || token.size() > 16) {
        return false;
    }
    uint64_t value = 0;
    for (char c : token) {
        uint64_t digit = 0;
        if (c >= '0' && c <= '9') {
            digit = static_cast<uint64_t>(c - '0');
        } else if (c >= 'a' && c <= 'f') {
            digit = static_cast<uint64_t>(10 + (c - 'a'));
        } else if (c >= 'A' && c <= 'F') {
            digit = static_cast<uint64_t>(10 + (c - 'A'));
        } else {
            return false;
        }
        value = (value << 4) | digit;
    }
    out = value;
    return true;
}

inline std::string toLowerAscii(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (unsigned char c : s) {
        out.push_back(static_cast<char>(std::tolower(c)));
    }
    return out;
}

} // namespace detail

// Parses [Overlay] DumpShaders filter specification (active only when DEV=1).
// Supported comma/semicolon/whitespace-separated tokens:
//   "" / "0" / "off" / "false" / "none" : disabled
//   "1" / "all" / "*"                   : dump all PS, CS, and VS shaders
//   "ps" / "pixel"                      : dump all Pixel shaders
//   "cs" / "compute"                    : dump all Compute shaders
//   "vs" / "vertex"                     : dump all Vertex shaders
//   "targets" / "known"                 : dump the 8 known optimization targets
//   <hex hash> (with or without 0x)     : dump specific shader hash(es)
inline ShaderDumpFilter parseShaderDumpFilter(std::string_view spec) {
    ShaderDumpFilter filter{};
    size_t pos = 0;
    while (pos < spec.size()) {
        while (pos < spec.size()) {
            const char c = spec[pos];
            if (c == ',' || c == ';' || std::isspace(static_cast<unsigned char>(c))) {
                ++pos;
            } else {
                break;
            }
        }
        const size_t start = pos;
        while (pos < spec.size()) {
            const char c = spec[pos];
            if (c == ',' || c == ';' || std::isspace(static_cast<unsigned char>(c))) {
                break;
            }
            ++pos;
        }
        if (pos <= start) {
            continue;
        }
        const std::string_view rawToken = spec.substr(start, pos - start);
        const std::string tok = detail::toLowerAscii(rawToken);
        if (tok == "0" || tok == "off" || tok == "false" || tok == "none") {
            continue;
        }
        if (tok == "1" || tok == "all" || tok == "*" || tok == "true") {
            filter.dumpAllPixel = true;
            filter.dumpAllCompute = true;
            filter.dumpAllVertex = true;
        } else if (tok == "ps" || tok == "pixel") {
            filter.dumpAllPixel = true;
        } else if (tok == "cs" || tok == "compute") {
            filter.dumpAllCompute = true;
        } else if (tok == "vs" || tok == "vertex") {
            filter.dumpAllVertex = true;
        } else if (tok == "targets" || tok == "known") {
            filter.dumpKnownTargets = true;
        } else {
            uint64_t hash = 0;
            if (detail::parseHexHash64(rawToken, hash)) {
                bool dup = false;
                for (uint64_t existing : filter.explicitHashes) {
                    if (existing == hash) {
                        dup = true;
                        break;
                    }
                }
                if (!dup) {
                    filter.explicitHashes.push_back(hash);
                }
            }
        }
    }
    return filter;
}

inline bool shouldDumpShader(const ShaderDumpFilter& filter,
    ShaderDumpStage stage, uint64_t hash) noexcept {
    if (stage == ShaderDumpStage::Pixel && filter.dumpAllPixel) return true;
    if (stage == ShaderDumpStage::Compute && filter.dumpAllCompute) return true;
    if (stage == ShaderDumpStage::Vertex && filter.dumpAllVertex) return true;
    if (filter.dumpKnownTargets && findShaderDumpTargetIndex(stage, hash) >= 0) return true;
    for (uint64_t targetHash : filter.explicitHashes) {
        if (targetHash == hash) {
            return true;
        }
    }
    return false;
}

} // namespace edpe
