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
    using edpe::ShaderDumpStage;

    // 1. All 8 known targets (4 Tier-1 + 4 GPU-06 Phase 2) are in kDevShaderDumpTargets; hashes are unique.
    CHECK(edpe::kDevShaderDumpTargets.size() == 8u);
    std::set<uint64_t> seenHashes;
    for (size_t i = 0; i < edpe::kDevShaderDumpTargets.size(); ++i) {
        const auto& t = edpe::kDevShaderDumpTargets[i];
        CHECK(seenHashes.insert(t.hash).second);
        CHECK(edpe::findShaderDumpTargetIndex(t.stage, t.hash) == static_cast<int>(i));

        // Wrong stage must not match.
        const auto otherStage = (t.stage == ShaderDumpStage::Pixel)
            ? ShaderDumpStage::Compute
            : ShaderDumpStage::Pixel;
        CHECK(edpe::findShaderDumpTargetIndex(otherStage, t.hash) == -1);
    }

    // 2. Dropped NO-GO hashes and unknown hashes must not be in kDevShaderDumpTargets.
    CHECK(edpe::findShaderDumpTargetIndex(ShaderDumpStage::Compute, 0x6FE04AF836BB1DBAULL) == -1);
    CHECK(edpe::findShaderDumpTargetIndex(ShaderDumpStage::Pixel,   0x1A53D2791C12CE92ULL) == -1);
    CHECK(edpe::findShaderDumpTargetIndex(ShaderDumpStage::Pixel,   0xD3891373E13BAD40ULL) == -1);
    CHECK(edpe::findShaderDumpTargetIndex(ShaderDumpStage::Pixel,   0xDEADBEEFCAFEBABEULL) == -1);
    CHECK(edpe::findShaderDumpTargetIndex(ShaderDumpStage::Compute, 0xDEADBEEFCAFEBABEULL) == -1);
    // Non-goals: HUD/radar shaders and internal depth-seed shader must remain excluded.
    CHECK(edpe::findShaderDumpTargetIndex(ShaderDumpStage::Pixel,   0xAB82734FE19EFB9DULL) == -1);
    CHECK(edpe::findShaderDumpTargetIndex(ShaderDumpStage::Pixel,   0x8DEF46452FA459F5ULL) == -1);
    CHECK(edpe::findShaderDumpTargetIndex(ShaderDumpStage::Pixel,   0x109EC520C264F17AULL) == -1);
    CHECK(edpe::findShaderDumpTargetIndex(ShaderDumpStage::Pixel,   0xC35DCD932351F64FULL) == -1);
    CHECK(edpe::findShaderDumpTargetIndex(ShaderDumpStage::Pixel,   0xCD3259C11620D76EULL) == -1);

    // 3. Stem formatting: known targets keep descriptive prefix, arbitrary shaders use stage prefix.
    CHECK(edpe::formatShaderDumpStem(ShaderDumpStage::Compute, 0x5998146D464F5C0EULL) == "DefLight_CS_5998146D464F5C0E");
    CHECK(edpe::formatShaderDumpStem(ShaderDumpStage::Pixel,   0xA06033D8A3015744ULL) == "DefLight_PS_A06033D8A3015744");
    CHECK(edpe::formatShaderDumpStem(ShaderDumpStage::Compute, 0x9347F8FC2DCE0248ULL) == "SSAO_CS_9347F8FC2DCE0248");
    CHECK(edpe::formatShaderDumpStem(ShaderDumpStage::Pixel,   0x17ED468598A11890ULL) == "OthRas_PS_17ED468598A11890");
    CHECK(edpe::formatShaderDumpStem(ShaderDumpStage::Pixel,   0x447F4426B84FDA59ULL) == "DefLight_PS_447F4426B84FDA59");
    CHECK(edpe::formatShaderDumpStem(ShaderDumpStage::Pixel,   0x59A23EE4E4F29063ULL) == "DefLight_PS_59A23EE4E4F29063");
    CHECK(edpe::formatShaderDumpStem(ShaderDumpStage::Pixel,   0xF36532A719856B86ULL) == "DefLight_PS_F36532A719856B86");
    CHECK(edpe::formatShaderDumpStem(ShaderDumpStage::Pixel,   0xDEADBEEFCAFEBABEULL) == "PS_DEADBEEFCAFEBABE");
    CHECK(edpe::formatShaderDumpStem(ShaderDumpStage::Compute, 0x0123456789ABCDEFULL) == "CS_0123456789ABCDEF");
    CHECK(edpe::formatShaderDumpStem(ShaderDumpStage::Vertex,  0x0000000000000042ULL) == "VS_0000000000000042");

    // 4. Universal filter: disabled specs.
    for (const char* spec : {"", "0", "off", "OFF", "false", "none", "  , ; "}) {
        const auto f = edpe::parseShaderDumpFilter(spec);
        CHECK(!f.isActive());
        CHECK(!edpe::shouldDumpShader(f, ShaderDumpStage::Pixel,   0x2DB678B6B558B604ULL));
        CHECK(!edpe::shouldDumpShader(f, ShaderDumpStage::Compute, 0x5998146D464F5C0EULL));
        CHECK(!edpe::shouldDumpShader(f, ShaderDumpStage::Vertex,  0x1234ULL));
    }

    // 5. Universal filter: all / * / 1 dumps PS, CS, and VS for any hash.
    for (const char* spec : {"all", "ALL", "*", "1"}) {
        const auto f = edpe::parseShaderDumpFilter(spec);
        CHECK(f.isActive());
        CHECK(edpe::shouldDumpShader(f, ShaderDumpStage::Pixel,   0xDEADBEEFCAFEBABEULL));
        CHECK(edpe::shouldDumpShader(f, ShaderDumpStage::Compute, 0x0123456789ABCDEFULL));
        CHECK(edpe::shouldDumpShader(f, ShaderDumpStage::Vertex,  0x0000000000000001ULL));
    }

    // 6. Stage-scoped filters.
    {
        const auto f = edpe::parseShaderDumpFilter("ps, cs");
        CHECK(edpe::shouldDumpShader(f, ShaderDumpStage::Pixel,   0x1111ULL));
        CHECK(edpe::shouldDumpShader(f, ShaderDumpStage::Compute, 0x2222ULL));
        CHECK(!edpe::shouldDumpShader(f, ShaderDumpStage::Vertex, 0x3333ULL));
    }
    {
        const auto f = edpe::parseShaderDumpFilter("vs");
        CHECK(!edpe::shouldDumpShader(f, ShaderDumpStage::Pixel,   0x1111ULL));
        CHECK(!edpe::shouldDumpShader(f, ShaderDumpStage::Compute, 0x2222ULL));
        CHECK(edpe::shouldDumpShader(f, ShaderDumpStage::Vertex,   0x3333ULL));
    }

    // 7. Known targets filter matches all 8 known targets.
    {
        const auto f = edpe::parseShaderDumpFilter("targets");
        CHECK(edpe::shouldDumpShader(f, ShaderDumpStage::Compute, 0x5998146D464F5C0EULL));
        CHECK(edpe::shouldDumpShader(f, ShaderDumpStage::Pixel,   0x2DB678B6B558B604ULL));
        CHECK(edpe::shouldDumpShader(f, ShaderDumpStage::Pixel,   0x17ED468598A11890ULL));
        CHECK(edpe::shouldDumpShader(f, ShaderDumpStage::Pixel,   0xF36532A719856B86ULL));
        CHECK(!edpe::shouldDumpShader(f, ShaderDumpStage::Pixel,  0x1A53D2791C12CE92ULL));
        CHECK(!edpe::shouldDumpShader(f, ShaderDumpStage::Pixel,  0xDEADBEEFCAFEBABEULL));
    }

    // 8. Explicit hex hashes (with and without 0x) and combined stage + hash.
    {
        const auto f = edpe::parseShaderDumpFilter("0xC6E6E419DA9F6FAD; 222188632125D14B, 0xC6E6E419DA9F6FAD");
        CHECK(f.explicitHashes.size() == 2u);
        CHECK(edpe::shouldDumpShader(f, ShaderDumpStage::Pixel,   0xC6E6E419DA9F6FADULL));
        CHECK(edpe::shouldDumpShader(f, ShaderDumpStage::Compute, 0x222188632125D14BULL));
        CHECK(!edpe::shouldDumpShader(f, ShaderDumpStage::Pixel,  0x1234567890ABCDEFULL));
    }
    {
        const auto f = edpe::parseShaderDumpFilter("cs, 0xC6E6E419DA9F6FAD");
        CHECK(edpe::shouldDumpShader(f, ShaderDumpStage::Compute, 0x9999999999999999ULL));
        CHECK(edpe::shouldDumpShader(f, ShaderDumpStage::Pixel,   0xC6E6E419DA9F6FADULL));
        CHECK(!edpe::shouldDumpShader(f, ShaderDumpStage::Pixel,  0x9999999999999999ULL));
    }

    if (g_failures == 0) {
        std::printf("shader_dump_targets_test: PASS\n");
        return 0;
    }
    std::fprintf(stderr, "shader_dump_targets_test: %d failure(s)\n", g_failures);
    return 1;
}
