#include "shader_dump_targets.h"

#include <cstdio>
#include <set>
#include <string>

static int g_failures = 0;

#define CHECK(cond)                                                              \
    do {                                                                         \
        if (!(cond)) {                                                           \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            ++g_failures;                                                        \
        }                                                                        \
    } while (0)

int main() {
    // 1. All 7 targets are present, unique, and match their exact stage + hash.
    CHECK(edpe::kDevShaderDumpTargets.size() == 7u);
    std::set<uint64_t> seenHashes;
    for (size_t i = 0; i < edpe::kDevShaderDumpTargets.size(); ++i) {
        const auto& t = edpe::kDevShaderDumpTargets[i];
        CHECK(seenHashes.insert(t.hash).second);
        CHECK(edpe::findShaderDumpTargetIndex(t.stage, t.hash) == static_cast<int>(i));

        // Wrong stage must not match.
        const auto otherStage = (t.stage == edpe::ShaderDumpStage::Pixel)
            ? edpe::ShaderDumpStage::Compute
            : edpe::ShaderDumpStage::Pixel;
        CHECK(edpe::findShaderDumpTargetIndex(otherStage, t.hash) == -1);
    }

    // 2. Unlisted hash returns -1 for both stages.
    CHECK(edpe::findShaderDumpTargetIndex(edpe::ShaderDumpStage::Pixel, 0xDEADBEEFCAFEBABEULL) == -1);
    CHECK(edpe::findShaderDumpTargetIndex(edpe::ShaderDumpStage::Compute, 0xDEADBEEFCAFEBABEULL) == -1);

    // 3. Stem formatting produces uppercase 16-hex-digit names with bucket_stage prefix.
    CHECK(edpe::formatShaderDumpStem(edpe::kDevShaderDumpTargets[0]) == "DefLight_CS_5998146D464F5C0E");
    CHECK(edpe::formatShaderDumpStem(edpe::kDevShaderDumpTargets[3]) == "DefLight_PS_A06033D8A3015744");
    CHECK(edpe::formatShaderDumpStem(edpe::kDevShaderDumpTargets[6]) == "SSAO_CS_9347F8FC2DCE0248");

    if (g_failures == 0) {
        std::printf("shader_dump_targets_test: PASS\n");
        return 0;
    }
    std::fprintf(stderr, "shader_dump_targets_test: %d failure(s)\n", g_failures);
    return 1;
}
