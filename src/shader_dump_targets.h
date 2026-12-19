#pragma once

#include <array>
#include <cstdint>
#include <cstdio>
#include <string>

namespace edpe {

enum class ShaderDumpStage : uint8_t {
    Pixel = 0,
    Compute = 1,
};

struct ShaderDumpTarget {
    ShaderDumpStage stage;
    uint64_t hash;
    const char* label;
};

// Top-7 heaviest concourse shaders identified via unclipped GPU-01 profiling
// (RTX 3060 1440p Native DLAA, ~7.9 ms combined, each executed in 1 span/frame).
inline constexpr std::array<ShaderDumpTarget, 7> kDevShaderDumpTargets = {{
    {ShaderDumpStage::Compute, 0x5998146D464F5C0EULL, "DefLight_CS"},
    {ShaderDumpStage::Pixel,   0x2DB678B6B558B604ULL, "DefLight_PS"},
    {ShaderDumpStage::Compute, 0x6FE04AF836BB1DBAULL, "OthCS_CS"},
    {ShaderDumpStage::Pixel,   0xA06033D8A3015744ULL, "DefLight_PS"},
    {ShaderDumpStage::Pixel,   0x1A53D2791C12CE92ULL, "DefLight_PS"},
    {ShaderDumpStage::Pixel,   0xD3891373E13BAD40ULL, "DefLight_PS"},
    {ShaderDumpStage::Compute, 0x9347F8FC2DCE0248ULL, "SSAO_CS"},
}};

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

} // namespace edpe
