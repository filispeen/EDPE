#include "shader_opt.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string_view>

#ifdef _WIN32
#include <d3dcompiler.h>
#include <wrl/client.h>
#endif

namespace {

int g_failures = 0;

void check(bool cond, const char* msg) {
    if (!cond) {
        std::fprintf(stderr, "FAIL: %s\n", msg);
        ++g_failures;
    }
}

} // namespace

int main() {
    using namespace edpe;
    using namespace edpe::shader_opt;

    // 1. Verify registry matches verified GO dump targets and hashes are unique.
    check(kShaderOptEntries.size() == 4, "expected 4 shader opt entries");
    for (size_t i = 0; i < kShaderOptEntries.size(); ++i) {
        const auto& e = kShaderOptEntries[i];
        check(findShaderOptIndex(e.stage, e.hash) == static_cast<int>(i), "round-trip lookup");
        check(findShaderDumpTargetIndex(e.stage, e.hash) >= 0, "hash exists in kDevShaderDumpTargets");
        const char* src = getShaderOptHlslSource(e.slot);
        check(src != nullptr && std::strlen(src) > 200, "HLSL source non-empty");
        for (size_t j = i + 1; j < kShaderOptEntries.size(); ++j) {
            check(e.hash != kShaderOptEntries[j].hash, "hashes must be unique");
        }
    }

    // Wrong stage, dropped NO-GO hashes, or unknown hashes must miss.
    check(findShaderOptIndex(ShaderDumpStage::Pixel, 0x1A53D2791C12CE92ULL) == -1, "ShadowedSpot NO-GO must be excluded");
    check(findShaderOptIndex(ShaderDumpStage::Pixel, 0xD3891373E13BAD40ULL) == -1, "ShadowedRect NO-GO must be excluded");
    check(findShaderOptIndex(ShaderDumpStage::Compute, 0x2DB678B6B558B604ULL) == -1, "PS hash must not match CS");
    check(findShaderOptIndex(ShaderDumpStage::Pixel, 0x9347F8FC2DCE0248ULL) == -1, "CS hash must not match PS");
    check(findShaderOptIndex(ShaderDumpStage::Pixel, 0x5998146D464F5C0EULL) == -1, "IBL CS hash must not match PS");
    check(findShaderOptIndex(ShaderDumpStage::Compute, 0x6FE04AF836BB1DBAULL) == -1, "OthCS matrix mul must remain excluded");
    check(findShaderOptIndex(ShaderDumpStage::Pixel, 0xDEADBEEF12345678ULL) == -1, "unknown hash must miss");

    // 2. Verify live toggle group state.
    setEnabled(false, false, false, false);
    check(!isAnyPixelOptEnabled(), "all pixel opts off");
    check(!isAnyComputeOptEnabled(), "all compute opts off");

    setEnabled(true, false, false, false);
    check(isGroupEnabled(ShaderOptGroup::DeferredLightCulling), "deferred culling on");
    check(!isGroupEnabled(ShaderOptGroup::FastVolumetricSpots), "volumetric off");
    check(!isGroupEnabled(ShaderOptGroup::FastSsao), "ssao off");
    check(!isGroupEnabled(ShaderOptGroup::FastClusteredIbl), "clustered ibl off");
    check(isAnyPixelOptEnabled(), "pixel opt active");
    check(!isAnyComputeOptEnabled(), "compute opt inactive");

    setEnabled(false, true, false, false);
    check(isGroupEnabled(ShaderOptGroup::FastVolumetricSpots), "volumetric on");
    check(isAnyPixelOptEnabled(), "pixel opt active for volumetric");
    check(!isAnyComputeOptEnabled(), "compute opt still inactive");

    setEnabled(false, false, true, false);
    check(isGroupEnabled(ShaderOptGroup::FastSsao), "ssao on");
    check(!isAnyPixelOptEnabled(), "pixel opt inactive");
    check(isAnyComputeOptEnabled(), "compute opt active for ssao");

    setEnabled(false, false, false, true);
    check(isGroupEnabled(ShaderOptGroup::FastClusteredIbl), "clustered ibl on");
    check(!isAnyPixelOptEnabled(), "pixel opt inactive");
    check(isAnyComputeOptEnabled(), "compute opt active for clustered ibl");

    setEnabled(false, false, false, false);

    // 3. Structural HLSL checks (signatures, bindings, optimization invariants).
    {
        std::string_view tube(getShaderOptHlslSource(ShaderOptSlot::TubeLightPs));
        check(tube.find("TEXCOORD1") != std::string_view::npos &&
              tube.find("TEXCOORD5") != std::string_view::npos &&
              tube.find("dot(N, toA) + tubeRadius <= 0.0f") != std::string_view::npos,
              "TubeLightPs IO + horizon cull");
    }
    {
        std::string_view vol(getShaderOptHlslSource(ShaderOptSlot::VolumetricSpotPs));
        check(vol.find("register(b1)") != std::string_view::npos &&
              vol.find("register(b2)") != std::string_view::npos &&
              vol.find("step < 4") != std::string_view::npos &&
              vol.find("0.25f") != std::string_view::npos,
              "VolumetricSpotPs 4-step raymarch");
    }
    {
        std::string_view ssao(getShaderOptHlslSource(ShaderOptSlot::DeinterleavedSsaoCs));
        check(ssao.find("[numthreads(16, 16, 1)]") != std::string_view::npos &&
              ssao.find("RWTexture2DArray<float> u0 : register(u0)") != std::string_view::npos &&
              ssao.find("cb0[5].w * 2.0f") != std::string_view::npos,
              "DeinterleavedSsaoCs 12-tap kernel");
    }
    {
        std::string_view ibl(getShaderOptHlslSource(ShaderOptSlot::ClusteredIblCs));
        check(ibl.find("[numthreads(8, 8, 1)]") != std::string_view::npos &&
              ibl.find("RWTexture2D<float4> u0 : register(u0)") != std::string_view::npos &&
              ibl.find("RWTexture2D<float4> u1 : register(u1)") != std::string_view::npos &&
              ibl.find("TextureCubeArray<float4> t6 : register(t6)") != std::string_view::npos &&
              ibl.find("evalShNode") != std::string_view::npos,
              "ClusteredIblCs bindings + tetrahedral SH helper");
    }

#ifdef _WIN32
    // 4. On Windows, compile all 4 HLSL shaders via D3DCompile (SM 5.0) to guarantee
    // zero FXC syntax/type/binding errors before launching the game.
    for (const auto& e : kShaderOptEntries) {
        const char* src = getShaderOptHlslSource(e.slot);
        Microsoft::WRL::ComPtr<ID3DBlob> code;
        Microsoft::WRL::ComPtr<ID3DBlob> err;
        const HRESULT hr = D3DCompile(
            src, std::strlen(src), e.name, nullptr, nullptr,
            e.entryPoint, e.targetProfile, D3DCOMPILE_OPTIMIZATION_LEVEL3, 0,
            &code, &err);
        if (FAILED(hr) || !code || code->GetBufferSize() == 0) {
            const char* errText = (err && err->GetBufferPointer())
                ? static_cast<const char*>(err->GetBufferPointer()) : "no details";
            std::fprintf(stderr, "FAIL: D3DCompile(%s) hr=0x%08X: %s\n",
                e.name, static_cast<unsigned>(hr), errText);
            ++g_failures;
        }
    }
#endif

    if (g_failures > 0) {
        std::fprintf(stderr, "shader_opt_test: %d failure(s)\n", g_failures);
        return EXIT_FAILURE;
    }
    std::printf("shader_opt_test: OK\n");
    return EXIT_SUCCESS;
}
