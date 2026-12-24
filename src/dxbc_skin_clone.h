#pragma once

#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace edpe {

enum class CloneStatus : uint8_t {
    Ok = 0,
    MalformedDxbc,
    UnsupportedShaderStage,
    NoSkinningPalette,
    NoSvPosition,
    UnsupportedOpcode,
    SliceNotFound,
    SlotConflict,
    TempLimitExceeded,
    OutputLimitExceeded,
};

const char* cloneStatusName(CloneStatus status) noexcept;

struct SkinCloneConfig {
    uint32_t curPaletteSlot = 38u;      // t38 (current-frame bone palette SRV)
    uint32_t prevPaletteSlot = 108u;    // t108 (previous-frame bone palette SRV)
    uint32_t curJoinSlot = ~0u;         // optional join/index table SRV (disabled when ~0u)
    uint32_t prevJoinSlot = 109u;       // t109 (previous-frame join table SRV when curJoinSlot != ~0u)
    uint32_t maxTemps = 4096u;          // SM5 temp register limit
    const char* outputSemanticName = "EDPE_SKIN_DELTA";
    uint32_t outputSemanticIndex = 0u;
    bool verifyInputChecksum = true;
};

struct SkinCloneResult {
    CloneStatus status = CloneStatus::MalformedDxbc;
    std::vector<uint8_t> clonedDxbc;
    uint32_t paletteStrideBytes = 0u;   // 48 (float3x4) or 64 (float4x4)
    uint32_t outputRegister = 0u;       // allocated o[nextOut]
    uint32_t originalTempCount = 0u;
    uint32_t newTempCount = 0u;
    uint32_t clonedInstructionCount = 0u;
    std::string diagnostic;
};

// Fast check whether a DXBC vertex shader declares a structured bone palette SRV
// at curPaletteSlot (stride 48 or 64) and writes SV_Position.
bool hasSkinningPaletteSignature(std::span<const uint8_t> dxbc,
                                 uint32_t curPaletteSlot = 38u,
                                 uint32_t* outStrideBytes = nullptr) noexcept;

// Strict SM5 opcode whitelist for instructions inside the cloned skinning slice.
bool isWhitelistedSkinningOpcode(uint32_t opcode) noexcept;

// Pure CPU (no-GPU) DXBC vertex-shader skinning cloner.
// Clones the backward slice computing skinned position (before ViewProj),
// redirects curPaletteSlot -> prevPaletteSlot, computes delta = prevPos - curPos,
// and exports it into a new OSGN semantic (default EDPE_SKIN_DELTA).
CloneStatus cloneSkinningVertexShader(std::span<const uint8_t> dxbc,
                                      const SkinCloneConfig& cfg,
                                      SkinCloneResult& out);

} // namespace edpe
