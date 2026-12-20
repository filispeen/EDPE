#include "amd_fsr_fg_logic.h"

#include <cstdio>
#include <string>
#include <vector>

namespace {

int g_failures = 0;

#define REQUIRE(cond)                                                              \
    do {                                                                           \
        if (!(cond)) {                                                             \
            std::fprintf(stderr, "FAIL (%s:%d): %s\n", __FILE__, __LINE__, #cond); \
            ++g_failures;                                                          \
        }                                                                          \
    } while (0)

bool containsAttempt(const std::vector<edpe::fg_logic::FgCreateAttempt>& attempts,
                     uint64_t overrideId,
                     uint32_t apiVer,
                     bool includeVer) {
    for (const auto& a : attempts) {
        if (a.overrideVersionId == overrideId && a.includeVersionDesc == includeVer &&
            (!includeVer || a.apiVersion == apiVer)) {
            return true;
        }
    }
    return false;
}

} // namespace

int main() {
    using namespace edpe::fg_logic;

    // 1. Version parsing & formatting
    {
        FgVersion v{};
        REQUIRE(parseFgVersion("4.0.1 *", &v));
        REQUIRE(v.major == 4 && v.minor == 0 && v.patch == 1 && v.isDriverOverride);

        REQUIRE(parseFgVersion("  4.0.2", &v));
        REQUIRE(v.major == 4 && v.minor == 0 && v.patch == 2 && !v.isDriverOverride);

        REQUIRE(parseFgVersion("3.1.6", &v));
        REQUIRE(v.major == 3 && v.minor == 1 && v.patch == 6 && !v.isDriverOverride);

        REQUIRE(!parseFgVersion("", &v));
        REQUIRE(!parseFgVersion("not-a-version", &v));

        const std::string list = formatFgProviderList({"4.0.1 *", "3.1.6", ""});
        REQUIRE(list == "4.0.1 *, 3.1.6, ?");
    }

    // 2. Compiled 4.0.2 against driver override 4.0.1 * + bundled 3.1.6
    {
        const uint32_t compiled = encodeFfxVersion(4, 0, 2);
        const auto attempts = buildFgContextAttempts(compiled, {0xAA01, 0xBB02}, {"4.0.1 *", "3.1.6"});
        REQUIRE(!attempts.empty());
        // Must clamp first attempt to 4.0.1, NOT 4.0.2 (which causes rc=6 on 4.0.1 runtimes).
        REQUIRE(attempts[0].overrideVersionId == 0);
        REQUIRE(attempts[0].includeVersionDesc);
        REQUIRE(attempts[0].apiVersion == encodeFfxVersion(4, 0, 1));

        REQUIRE(containsAttempt(attempts, 0, encodeFfxVersion(3, 1, 6), true));
        REQUIRE(containsAttempt(attempts, 0, 0, false));
        // Must append bundled override fallback targeting 3.1.6 (0xBB02).
        REQUIRE(containsAttempt(attempts, 0xBB02, encodeFfxVersion(3, 1, 6), true));
        REQUIRE(containsAttempt(attempts, 0xBB02, 0, false));
    }

    // 3. Compiled 4.0.2 against matching bundled 4.0.2 + 3.1.6 (no driver override)
    {
        const uint32_t compiled = encodeFfxVersion(4, 0, 2);
        const auto attempts = buildFgContextAttempts(compiled, {0xAA02, 0xBB02}, {"4.0.2", "3.1.6"});
        REQUIRE(!attempts.empty());
        REQUIRE(attempts[0].overrideVersionId == 0);
        REQUIRE(attempts[0].includeVersionDesc);
        REQUIRE(attempts[0].apiVersion == encodeFfxVersion(4, 0, 2));
        for (const auto& a : attempts) {
            REQUIRE(a.overrideVersionId == 0);
        }
    }

    // 4. Compiled 4.0.2 against 4.0.0 * only
    {
        const uint32_t compiled = encodeFfxVersion(4, 0, 2);
        const auto attempts = buildFgContextAttempts(compiled, {0xCC01}, {"4.0.0 *"});
        REQUIRE(!attempts.empty());
        REQUIRE(attempts[0].overrideVersionId == 0);
        REQUIRE(attempts[0].includeVersionDesc);
        REQUIRE(attempts[0].apiVersion == encodeFfxVersion(4, 0, 0));
    }

    // 5. Empty offered list descends from 4.0.2 -> 4.0.1 -> 4.0.0 -> 3.1.6 -> 3.1.5 -> omit
    {
        const uint32_t compiled = encodeFfxVersion(4, 0, 2);
        const auto attempts = buildFgContextAttempts(compiled, {}, {});
        REQUIRE(attempts.size() == 6);
        REQUIRE(attempts[0].apiVersion == encodeFfxVersion(4, 0, 2) && attempts[0].includeVersionDesc);
        REQUIRE(attempts[1].apiVersion == encodeFfxVersion(4, 0, 1) && attempts[1].includeVersionDesc);
        REQUIRE(attempts[2].apiVersion == encodeFfxVersion(4, 0, 0) && attempts[2].includeVersionDesc);
        REQUIRE(attempts[3].apiVersion == encodeFfxVersion(3, 1, 6) && attempts[3].includeVersionDesc);
        REQUIRE(attempts[4].apiVersion == encodeFfxVersion(3, 1, 5) && attempts[4].includeVersionDesc);
        REQUIRE(!attempts[5].includeVersionDesc);
    }

    // 6. SwapChainWrapDX12 version ladder
    {
        const auto sc = buildSwapChainVersionCandidates(encodeFfxVersion(4, 0, 0));
        REQUIRE(sc.size() == 5);
        REQUIRE(sc[0] == encodeFfxVersion(4, 0, 0));
        REQUIRE(sc[1] == encodeFfxVersion(3, 1, 7));
        REQUIRE(sc[2] == encodeFfxVersion(3, 1, 6));
        REQUIRE(sc[3] == encodeFfxVersion(3, 1, 5));
        REQUIRE(sc[4] == 0);
    }

    // 7. Persistent evaluate failure gate
    {
        PersistentEvalFailureGate gate;
        REQUIRE(!gate.onFailure());
        REQUIRE(!gate.onFailure());
        REQUIRE(gate.onFailure());
        gate.reset();
        REQUIRE(gate.consecutive == 0);
        REQUIRE(!gate.onFailure());
    }

    // 8. FG motion dilation, output dither, and visor clean-LDR separation policies
    {
        REQUIRE(!shouldPreDilateMotionVectorsForFg(true, false, true, false, false));
        REQUIRE(shouldPreDilateMotionVectorsForFg(true, true, true, false, false));
        REQUIRE(!shouldPreDilateMotionVectorsForFg(false, true, true, false, false));
        REQUIRE(!shouldPreDilateMotionVectorsForFg(true, true, false, false, false));
        REQUIRE(!shouldPreDilateMotionVectorsForFg(true, true, true, true, false));
        REQUIRE(!shouldPreDilateMotionVectorsForFg(true, true, true, false, true));

        REQUIRE(shouldApplyPostUpscaleOutputDither(true, false));
        REQUIRE(!shouldApplyPostUpscaleOutputDither(true, true));
        REQUIRE(!shouldApplyPostUpscaleOutputDither(false, false));
        REQUIRE(!shouldApplyPostUpscaleOutputDither(false, true));

        REQUIRE(!shouldRenderSeparateVisorCleanLdr(false, false, false));
        REQUIRE(shouldRenderSeparateVisorCleanLdr(true, false, false));
        REQUIRE(shouldRenderSeparateVisorCleanLdr(false, true, false));
        REQUIRE(shouldRenderSeparateVisorCleanLdr(false, false, true));
        REQUIRE(shouldRenderSeparateVisorCleanLdr(true, true, true));
    }

    if (g_failures != 0) {
        return 1;
    }
    std::printf("amd_fsr_fg_logic_test passed\n");
    return 0;
}
