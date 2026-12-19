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
    ShadowedSpotPs = 0,
    ShadowedRectPs = 1,
    TubeLightPs = 2,
    VolumetricSpotPs = 3,
    DeinterleavedSsaoCs = 4,
    Count = 5,
};

enum class ShaderOptGroup : uint8_t {
    DeferredLightCulling = 0,
    FastVolumetricSpots = 1,
    FastSsao = 2,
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
    {ShaderOptSlot::ShadowedSpotPs,      ShaderDumpStage::Pixel,   ShaderOptGroup::DeferredLightCulling, 0x1A53D2791C12CE92ULL, "DefLight_ShadowedSpot_BackfaceCull", "ps_5_0", "main"},
    {ShaderOptSlot::ShadowedRectPs,      ShaderDumpStage::Pixel,   ShaderOptGroup::DeferredLightCulling, 0xD3891373E13BAD40ULL, "DefLight_ShadowedRect_HorizonCull",  "ps_5_0", "main"},
    {ShaderOptSlot::TubeLightPs,         ShaderDumpStage::Pixel,   ShaderOptGroup::DeferredLightCulling, 0x2DB678B6B558B604ULL, "DefLight_TubeLight_HorizonCull",     "ps_5_0", "main"},
    {ShaderOptSlot::VolumetricSpotPs,    ShaderDumpStage::Pixel,   ShaderOptGroup::FastVolumetricSpots,  0xA06033D8A3015744ULL, "DefLight_VolumetricSpot_4Step",      "ps_5_0", "main"},
    {ShaderOptSlot::DeinterleavedSsaoCs, ShaderDumpStage::Compute, ShaderOptGroup::FastSsao,             0x9347F8FC2DCE0248ULL, "SSAO_Deinterleaved_12Tap",           "cs_5_0", "main"},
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

void setEnabled(bool deferredLightCulling, bool fastVolumetricSpots, bool fastSsao) noexcept;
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
