#include "shader_cache.h"

#include <wrl/client.h>
#include <cstdio>
#include <cstring>

int main() {
    static constexpr char kTestCs[] = R"(
RWTexture2D<float> gOut : register(u0);
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID) {
    gOut[id.xy] = 1.0f;
}
)";
    static constexpr char kTestCsAlt[] = R"(
RWTexture2D<float> gOut : register(u0);
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID) {
    gOut[id.xy] = 0.5f;
}
)";

    const D3D_SHADER_MACRO macrosA[] = {{"EDPE_TEST_VAL", "1"}, {nullptr, nullptr}};
    const D3D_SHADER_MACRO macrosB[] = {{"EDPE_TEST_VAL", "2"}, {nullptr, nullptr}};

    // 1. Key determinism & sensitivity checks
    const auto k1 = edpe::computeShaderCacheKey(kTestCs, sizeof(kTestCs) - 1, macrosA, "main", "cs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL1, 0, "win32");
    const auto k2 = edpe::computeShaderCacheKey(kTestCs, sizeof(kTestCs) - 1, macrosA, "main", "cs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL1, 0, "win32");
    if (k1 != k2) return 1;

    const auto kDiffSrc = edpe::computeShaderCacheKey(kTestCsAlt, sizeof(kTestCsAlt) - 1, macrosA, "main", "cs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL1, 0, "win32");
    if (k1 == kDiffSrc) return 2;

    const auto kDiffMacro = edpe::computeShaderCacheKey(kTestCs, sizeof(kTestCs) - 1, macrosB, "main", "cs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL1, 0, "win32");
    if (k1 == kDiffMacro) return 3;

    const auto kDiffFlags = edpe::computeShaderCacheKey(kTestCs, sizeof(kTestCs) - 1, macrosA, "main", "cs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, "win32");
    if (k1 == kDiffFlags) return 4;

    const auto kDiffRuntime = edpe::computeShaderCacheKey(kTestCs, sizeof(kTestCs) - 1, macrosA, "main", "cs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL1, 0, "wine:9.0");
    if (k1 == kDiffRuntime) return 5;

    // 2. Live compile + disk cache hit round-trip
    uint64_t hitsBefore = 0, missesBefore = 0;
    edpe::getShaderCacheStats(&hitsBefore, &missesBefore);

    Microsoft::WRL::ComPtr<ID3DBlob> blob1, blob2;
    const HRESULT hr1 = edpe::compileShaderCached(
        kTestCs, sizeof(kTestCs) - 1, "edpe_shader_cache_test",
        macrosA, nullptr, "main", "cs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL1, 0,
        &blob1, nullptr);
    if (FAILED(hr1) || !blob1 || blob1->GetBufferSize() < 16) return 6;

    const HRESULT hr2 = edpe::compileShaderCached(
        kTestCs, sizeof(kTestCs) - 1, "edpe_shader_cache_test",
        macrosA, nullptr, "main", "cs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL1, 0,
        &blob2, nullptr);
    if (FAILED(hr2) || !blob2) return 7;

    if (blob1->GetBufferSize() != blob2->GetBufferSize() ||
        std::memcmp(blob1->GetBufferPointer(), blob2->GetBufferPointer(), blob1->GetBufferSize()) != 0) {
        return 8;
    }

    uint64_t hitsAfter = 0, missesAfter = 0;
    edpe::getShaderCacheStats(&hitsAfter, &missesAfter);
    if (hitsAfter <= hitsBefore) {
        std::fprintf(stderr, "shader_cache_test: expected at least one cache hit (before=%llu after=%llu)\n",
                     static_cast<unsigned long long>(hitsBefore),
                     static_cast<unsigned long long>(hitsAfter));
        return 9;
    }

    return 0;
}
