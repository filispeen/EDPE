#include "config.h"
#include "space_dust_opt.h"

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <windows.h>

namespace {

int g_checks = 0;
int g_failures = 0;

#define CHECK(cond)                                                              \
    do {                                                                         \
        ++g_checks;                                                              \
        if (!(cond)) {                                                           \
            std::fprintf(stderr, "FAIL at line %d: %s\n", __LINE__, #cond);      \
            ++g_failures;                                                        \
        }                                                                        \
    } while (0)

void testSpaceDustClassifier() {
    using namespace edpe::space_dust;

    constexpr uint64_t kScVsLegacy = 0x9BFC7FD232328391ull;
    constexpr uint64_t kScVs45 = 0x72A645B0F8726E57ull;
    constexpr uint64_t kScPs = 0xDBF1725726018F52ull;

    constexpr uint64_t kNsVs = 0xE904D334BC8B11EAull;
    constexpr uint64_t kNsPs = 0x095030F27D2C362Aull;

    constexpr uint64_t kOrbitVsLegacy = 0xC7FA0C0F5DD49180ull;
    constexpr uint64_t kOrbitVs45 = 0x922068CF3AB866A7ull;
    constexpr uint64_t kOrbitPs = 0x6EEF165A350DA30Full;

    // 1. Both disabled -> never skip anything.
    CHECK(!shouldSkipSpaceDustDraw(kScVsLegacy, kScPs, false, false));
    CHECK(!shouldSkipSpaceDustDraw(kScVs45, kScPs, false, false));
    CHECK(!shouldSkipSpaceDustDraw(kNsVs, kNsPs, false, false));

    // 2. Only supercruise dust disabled -> skips SC dust only.
    CHECK(shouldSkipSpaceDustDraw(kScVsLegacy, kScPs, true, false));
    CHECK(shouldSkipSpaceDustDraw(kScVs45, kScPs, true, false));
    CHECK(!shouldSkipSpaceDustDraw(kNsVs, kNsPs, true, false));

    // 3. Only normal-space dust disabled -> skips normal-space dust only.
    CHECK(!shouldSkipSpaceDustDraw(kScVsLegacy, kScPs, false, true));
    CHECK(!shouldSkipSpaceDustDraw(kScVs45, kScPs, false, true));
    CHECK(shouldSkipSpaceDustDraw(kNsVs, kNsPs, false, true));

    // 4. Both disabled -> skips both verified pairs.
    CHECK(shouldSkipSpaceDustDraw(kScVsLegacy, kScPs, true, true));
    CHECK(shouldSkipSpaceDustDraw(kScVs45, kScPs, true, true));
    CHECK(shouldSkipSpaceDustDraw(kNsVs, kNsPs, true, true));

    // 5. Strict pair matching / fail-open on mismatched or unknown hashes.
    CHECK(!shouldSkipSpaceDustDraw(kScVs45, 0x1234567890ABCDEFull, true, true));
    CHECK(!shouldSkipSpaceDustDraw(0x1234567890ABCDEFull, kScPs, true, true));
    CHECK(!shouldSkipSpaceDustDraw(kNsVs, 0x1234567890ABCDEFull, true, true));
    CHECK(!shouldSkipSpaceDustDraw(0x1234567890ABCDEFull, kNsPs, true, true));
    CHECK(!shouldSkipSpaceDustDraw(kScVs45, kNsPs, true, true));
    CHECK(!shouldSkipSpaceDustDraw(kNsVs, kScPs, true, true));
    CHECK(!shouldSkipSpaceDustDraw(0ull, 0ull, true, true));

    // 6. Zero false skips on orbit lines and cockpit HUD shaders.
    CHECK(!isSpaceDustCandidateVs(kOrbitVsLegacy));
    CHECK(!isSpaceDustCandidateVs(kOrbitVs45));
    CHECK(!shouldSkipSpaceDustDraw(kOrbitVsLegacy, kOrbitPs, true, true));
    CHECK(!shouldSkipSpaceDustDraw(kOrbitVs45, kOrbitPs, true, true));
    CHECK(!shouldSkipSpaceDustDraw(0x81216C77F90DEDD6ull, 0xA2965EC200000000ull, true, true));
    CHECK(!shouldSkipSpaceDustDraw(0xA47A3315FFF5E2E4ull, 0x869FFF43E875906Eull, true, true));
}

void testConfigDefaultsAndIniRoundTrip() {
    auto& cfg = edpe::Config::instance();
    CHECK(!cfg.disableSupercruiseDust);
    CHECK(!cfg.disableNormalSpaceDust);

    const std::filesystem::path tmpPath =
        std::filesystem::temp_directory_path() / L"edpe_mem05_space_dust_test.ini";
    std::error_code ec;
    std::filesystem::remove(tmpPath, ec);

    // Loading empty INI keeps space-dust toggles default-off and other MEM-05 flags default-on.
    {
        std::ofstream f(tmpPath);
        f << "[Optimizations]\n";
    }
    cfg.loadFrom(tmpPath.wstring());
    CHECK(cfg.transientSurfacePoolEnabled);
    CHECK(cfg.cbUploadCacheEnabled);
    CHECK(cfg.localizedUiScissorEnabled);
    CHECK(cfg.renderScaleGuardrailsEnabled);
    CHECK(!cfg.disableSupercruiseDust);
    CHECK(!cfg.disableNormalSpaceDust);

    // Explicit opt-in values load cleanly.
    {
        std::ofstream f(tmpPath);
        f << "[Optimizations]\n"
          << "TransientSurfacePool=0\n"
          << "CbUploadCache=0\n"
          << "LocalizedUiScissor=0\n"
          << "RenderScaleGuardrails=0\n"
          << "DisableSupercruiseDust=1\n"
          << "DisableNormalSpaceDust=1\n";
    }
    cfg.loadFrom(tmpPath.wstring());
    CHECK(!cfg.transientSurfacePoolEnabled);
    CHECK(!cfg.cbUploadCacheEnabled);
    CHECK(!cfg.localizedUiScissorEnabled);
    CHECK(!cfg.renderScaleGuardrailsEnabled);
    CHECK(cfg.disableSupercruiseDust);
    CHECK(cfg.disableNormalSpaceDust);

    std::filesystem::remove(tmpPath, ec);
}

} // namespace

int main() {
    testSpaceDustClassifier();
    testConfigDefaultsAndIniRoundTrip();
    std::printf("space_dust_opt_test: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
