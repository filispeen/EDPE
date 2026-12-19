#pragma once

#include "shader_dump_targets.h"

#include <array>
#include <cstdint>

#ifdef _WIN32
#include <d3d11.h>
#include <wrl/client.h>
#endif

namespace edpe::shader_opt {

enum class ShaderOptSlot : uint8_t {
    TubeLightPs = 0,
    VolumetricSpotPs = 1,
    DeinterleavedSsaoCs = 2,
    ClusteredIblCs = 3,
    RingVolumetricQuarterPs = 4,
    RingVolumetricFullPs = 5,
    RingDustSpritePs = 6,
    CockpitGlassPs = 7,
    Count = 8,
};

enum class ShaderOptGroup : uint8_t {
    DeferredLightCulling = 0,
    FastVolumetricSpots = 1,
    FastSsao = 2,
    FastClusteredIbl = 3,
    FastRingVolumetrics = 4,
    FastRingSprites = 5,
    FastCockpitGlass = 6,
};

struct ShaderOptEntry {
    ShaderOptSlot slot;
    ShaderDumpStage stage;
    ShaderOptGroup group;
    uint64_t hash;
    const char* name;
    const char* targetProfile;
    const char* entryPoint;
};

inline constexpr std::array<ShaderOptEntry, static_cast<size_t>(ShaderOptSlot::Count)> kShaderOptEntries = {{
    {ShaderOptSlot::TubeLightPs,             ShaderDumpStage::Pixel,   ShaderOptGroup::DeferredLightCulling, 0x2DB678B6B558B604ULL, "DefLight_TubeLight_HorizonCull",       "ps_5_0", "main"},
    {ShaderOptSlot::VolumetricSpotPs,        ShaderDumpStage::Pixel,   ShaderOptGroup::FastVolumetricSpots,  0xA06033D8A3015744ULL, "DefLight_VolumetricSpot_4Step",        "ps_5_0", "main"},
    {ShaderOptSlot::DeinterleavedSsaoCs,     ShaderDumpStage::Compute, ShaderOptGroup::FastSsao,             0x9347F8FC2DCE0248ULL, "SSAO_Deinterleaved_12Tap",             "cs_5_0", "main"},
    {ShaderOptSlot::ClusteredIblCs,          ShaderDumpStage::Compute, ShaderOptGroup::FastClusteredIbl,     0x5998146D464F5C0EULL, "DefLight_ClusteredIbl_TetraSH",        "cs_5_0", "main"},
    {ShaderOptSlot::RingVolumetricQuarterPs, ShaderDumpStage::Pixel,   ShaderOptGroup::FastRingVolumetrics,  0x17ED468598A11890ULL, "OthRas_RingVolumetric_Quarter",        "ps_5_0", "main"},
    {ShaderOptSlot::RingVolumetricFullPs,    ShaderDumpStage::Pixel,   ShaderOptGroup::FastRingVolumetrics,  0x447F4426B84FDA59ULL, "DefLight_RingVolumetric_Full",         "ps_5_0", "main"},
    {ShaderOptSlot::RingDustSpritePs,        ShaderDumpStage::Pixel,   ShaderOptGroup::FastRingSprites,      0x59A23EE4E4F29063ULL, "DefLight_RingDustSprite_EarlyDiscard", "ps_5_0", "main"},
    {ShaderOptSlot::CockpitGlassPs,          ShaderDumpStage::Pixel,   ShaderOptGroup::FastCockpitGlass,     0xF36532A719856B86ULL, "DefLight_CockpitGlass_BilinearMsm",    "ps_5_0", "main"},
}};

inline constexpr int findShaderOptIndex(ShaderDumpStage stage, uint64_t hash) noexcept {
    for (size_t i = 0; i < kShaderOptEntries.size(); ++i) {
        if (kShaderOptEntries[i].stage == stage && kShaderOptEntries[i].hash == hash) {
            return static_cast<int>(i);
        }
    }
    return -1;
}

const char* getShaderOptHlslSource(ShaderOptSlot slot) noexcept;

struct ShaderOptStats {
    uint32_t compiledMask = 0;
    uint32_t failedMask = 0;
    std::array<uint64_t, static_cast<size_t>(ShaderOptSlot::Count)> swaps{};
};

void setEnabled(bool deferredLightCulling, bool fastVolumetricSpots, bool fastSsao, bool fastClusteredIbl,
    bool fastRingVolumetrics = false, bool fastRingSprites = false, bool fastCockpitGlass = false) noexcept;
bool isGroupEnabled(ShaderOptGroup group) noexcept;
bool isAnyPixelOptEnabled() noexcept;
bool isAnyComputeOptEnabled() noexcept;
ShaderOptStats getStats() noexcept;

#ifdef _WIN32
using RawCreatePixelShaderFn = HRESULT(STDMETHODCALLTYPE*)(
    ID3D11Device*, const void*, SIZE_T, ID3D11ClassLinkage*, ID3D11PixelShader**);
using RawCreateComputeShaderFn = HRESULT(STDMETHODCALLTYPE*)(
    ID3D11Device*, const void*, SIZE_T, ID3D11ClassLinkage*, ID3D11ComputeShader**);

void onPixelShaderCreated(ID3D11Device* device, uint64_t hash,
    ID3D11PixelShader* origPs, RawCreatePixelShaderFn rawCreatePs);
void onComputeShaderCreated(ID3D11Device* device, uint64_t hash,
    ID3D11ComputeShader* origCs, RawCreateComputeShaderFn rawCreateCs);

Microsoft::WRL::ComPtr<ID3D11PixelShader> resolvePixelShader(ID3D11PixelShader* origPs);
Microsoft::WRL::ComPtr<ID3D11ComputeShader> resolveComputeShader(ID3D11ComputeShader* origCs);
#endif

} // namespace edpe::shader_opt
