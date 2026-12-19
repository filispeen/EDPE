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

    // 1. Verify registry matches dump targets and hashes are unique.
    check(kShaderOptEntries.size() == 8, "expected 8 shader opt entries");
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
    check(findShaderOptIndex(ShaderDumpStage::Compute, 0x17ED468598A11890ULL) == -1, "RingVolumetricQuarter PS must not match CS");
    check(findShaderOptIndex(ShaderDumpStage::Compute, 0x447F4426B84FDA59ULL) == -1, "RingVolumetricFull PS must not match CS");
    check(findShaderOptIndex(ShaderDumpStage::Compute, 0x59A23EE4E4F29063ULL) == -1, "RingDustSprite PS must not match CS");
    check(findShaderOptIndex(ShaderDumpStage::Compute, 0xF36532A719856B86ULL) == -1, "CockpitGlass PS must not match CS");
    check(findShaderOptIndex(ShaderDumpStage::Pixel, 0xAB82734FE19EFB9DULL) == -1, "HUD/radar shader must remain excluded");
    check(findShaderOptIndex(ShaderDumpStage::Pixel, 0x8DEF46452FA459F5ULL) == -1, "HUD/radar shader must remain excluded");
    check(findShaderOptIndex(ShaderDumpStage::Pixel, 0x109EC520C264F17AULL) == -1, "HUD/radar shader must remain excluded");
    check(findShaderOptIndex(ShaderDumpStage::Pixel, 0xC35DCD932351F64FULL) == -1, "HUD/radar shader must remain excluded");
    check(findShaderOptIndex(ShaderDumpStage::Pixel, 0xCD3259C11620D76EULL) == -1, "internal depth-seed shader must remain excluded");

    // 2. Verify live toggle group state and strict isolation across all 7 groups.
    setEnabled(false, false, false, false, false, false, false);
    check(!isAnyPixelOptEnabled(), "all pixel opts off");
    check(!isAnyComputeOptEnabled(), "all compute opts off");

    const std::array<ShaderOptGroup, 7> allGroups = {{
        ShaderOptGroup::DeferredLightCulling,
        ShaderOptGroup::FastVolumetricSpots,
        ShaderOptGroup::FastSsao,
        ShaderOptGroup::FastClusteredIbl,
        ShaderOptGroup::FastRingVolumetrics,
        ShaderOptGroup::FastRingSprites,
        ShaderOptGroup::FastCockpitGlass,
    }};
    const std::array<bool, 7> groupIsPixel = {{true, true, false, false, true, true, true}};
    for (size_t g = 0; g < allGroups.size(); ++g) {
        setEnabled(g == 0, g == 1, g == 2, g == 3, g == 4, g == 5, g == 6);
        for (size_t j = 0; j < allGroups.size(); ++j) {
            check(isGroupEnabled(allGroups[j]) == (g == j), "group isolation");
        }
        check(isAnyPixelOptEnabled() == groupIsPixel[g], "isAnyPixelOptEnabled matches group stage");
        check(isAnyComputeOptEnabled() == !groupIsPixel[g], "isAnyComputeOptEnabled matches group stage");
    }

    setEnabled(false, false, false, false, false, false, false);
    check(!isAnyPixelOptEnabled(), "all pixel opts reset off");
    check(!isAnyComputeOptEnabled(), "all compute opts reset off");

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
    {
        std::string_view rq(getShaderOptHlslSource(ShaderOptSlot::RingVolumetricQuarterPs));
        check(rq.find("register(b1)") != std::string_view::npos &&
              rq.find("register(b2)") != std::string_view::npos &&
              rq.find("register(t0)") != std::string_view::npos &&
              rq.find("register(t5)") != std::string_view::npos &&
              rq.find("register(s0)") != std::string_view::npos &&
              rq.find("register(s4)") != std::string_view::npos &&
              rq.find("SV_TARGET0") != std::string_view::npos &&
              rq.find("SV_TARGET1") != std::string_view::npos &&
              rq.find("SV_TARGET2") != std::string_view::npos &&
              rq.find("kHalton5") != std::string_view::npos &&
              rq.find("if (!hit)") != std::string_view::npos &&
              rq.find("stepDensity > 1e-4f") != std::string_view::npos &&
              rq.find("transmittance < 0.005f") != std::string_view::npos &&
              rq.find("t0.GatherRed(s0,") != std::string_view::npos &&
              rq.find("0.479167") == std::string_view::npos,
              "RingVolumetricQuarterPs bindings + 5 optimizations");
    }
    {
        std::string_view rf(getShaderOptHlslSource(ShaderOptSlot::RingVolumetricFullPs));
        check(rf.find("register(b1)") != std::string_view::npos &&
              rf.find("register(b2)") != std::string_view::npos &&
              rf.find("register(t0)") != std::string_view::npos &&
              rf.find("register(t5)") != std::string_view::npos &&
              rf.find("register(s0)") != std::string_view::npos &&
              rf.find("register(s4)") != std::string_view::npos &&
              rf.find("SV_TARGET0") != std::string_view::npos &&
              rf.find("SV_TARGET1") == std::string_view::npos &&
              rf.find("kHalton5") == std::string_view::npos &&
              rf.find("if (!hit)") != std::string_view::npos &&
              rf.find("stepDensity > 1e-4f") != std::string_view::npos &&
              rf.find("transmittance < 0.005f") != std::string_view::npos &&
              rf.find("t0.GatherRed(s0,") != std::string_view::npos &&
              rf.find("0.479167") == std::string_view::npos,
              "RingVolumetricFullPs bindings + 4 optimizations");
    }
    {
        std::string_view sp(getShaderOptHlslSource(ShaderOptSlot::RingDustSpritePs));
        const size_t posT2 = sp.find("t2.Sample");
        const size_t posDiscard = sp.find("discard;");
        const size_t posT1 = sp.find("t1.Sample");
        const size_t posT0 = sp.find("t0.Sample");
        const size_t posT3 = sp.find("t3.Sample");
        check(sp.find("register(b1)") != std::string_view::npos &&
              sp.find("register(b2)") != std::string_view::npos &&
              sp.find("TEXCOORD7") != std::string_view::npos &&
              posT2 != std::string_view::npos &&
              posDiscard != std::string_view::npos &&
              posT1 != std::string_view::npos &&
              posT0 != std::string_view::npos &&
              posT3 != std::string_view::npos &&
              posT2 < posDiscard &&
              posDiscard < posT1 &&
              posDiscard < posT0 &&
              posDiscard < posT3,
              "RingDustSpritePs early discard hoisted before t1/t0/t3");
    }
    {
        std::string_view cg(getShaderOptHlslSource(ShaderOptSlot::CockpitGlassPs));
        check(cg.find("ByteAddressBuffer t0 : register(t0)") != std::string_view::npos &&
              cg.find("__USER_KEY_COCKPITGLASSMASKS") != std::string_view::npos &&
              cg.find("nointerpolation uint") != std::string_view::npos &&
              cg.find("sampleMsmShadowBilinear") != std::string_view::npos &&
              cg.find("t1.GatherRed(s1,") != std::string_view::npos &&
              cg.find("cb1[244].y") != std::string_view::npos &&
              cg.find("0.479167") == std::string_view::npos,
              "CockpitGlassPs bindings + bilinear MSM + light loop");
    }

#ifdef _WIN32
    // 4. On Windows, compile all 8 HLSL shaders via D3DCompile (SM 5.0) to guarantee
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
