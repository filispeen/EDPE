// CPU unit tests for Intel XeSS logic helpers and fail-open engine lifecycle (Phase 16A).
#include "xess_logic.h"
#include "intel_xess_engine.h"
#include "temporal_inputs.h"

#include <cmath>
#include <cstdio>
#include <cstring>

int main() {
    using namespace edpe::xess;

    // 1. Quality setting selection (legacy scale grid: 1.0x / 1.3x / 1.5x / 1.7x / 2.0x / 3.0x)
    if (selectQualitySetting(2560, 2560) != QUALITY_AA) return 1;
    if (selectQualitySetting(2176, 2560) != QUALITY_ULTRA_QUALITY_PLUS) return 2; // 85%
    if (selectQualitySetting(1706, 2560) != QUALITY_QUALITY) return 3;            // 66.7%
    if (selectQualitySetting(1484, 2560) != QUALITY_BALANCED) return 4;           // 58%
    if (selectQualitySetting(1280, 2560) != QUALITY_PERFORMANCE) return 5;        // 50%
    if (selectQualitySetting(854, 2560) != QUALITY_ULTRA_PERFORMANCE) return 6;   // 33.3%

    // 2. Init flags matrix (LDR vs HDR, inverted depth, MV conventions, no responsive mask)
    const uint32_t ldrFlags = buildInitFlags(/*depthInverted=*/true, /*colorIsHdr=*/false,
                                             /*motionIsLowRes=*/true, /*motionJittered=*/false);
    if ((ldrFlags & INIT_FLAG_INVERTED_DEPTH) == 0) return 10;
    if ((ldrFlags & INIT_FLAG_LDR_INPUT_COLOR) == 0) return 11;
    if ((ldrFlags & INIT_FLAG_ENABLE_AUTOEXPOSURE) != 0) return 12;
    if ((ldrFlags & INIT_FLAG_HIGH_RES_MV) != 0) return 13;
    if ((ldrFlags & INIT_FLAG_USE_NDC_VELOCITY) != 0) return 14;
    if ((ldrFlags & INIT_FLAG_RESPONSIVE_PIXEL_MASK) != 0) return 15;

    const uint32_t hdrFlags = buildInitFlags(/*depthInverted=*/true, /*colorIsHdr=*/true,
                                             /*motionIsLowRes=*/true, /*motionJittered=*/false);
    if ((hdrFlags & INIT_FLAG_LDR_INPUT_COLOR) != 0) return 16;
    if ((hdrFlags & INIT_FLAG_ENABLE_AUTOEXPOSURE) == 0) return 17;

    // 3. Provider label formatting
    const Version v{2, 0, 1, 0};
    if (formatProviderLabel(v, true) != "XeSS 2.0.1 (XMX/Intel)") return 20;
    if (formatProviderLabel(v, false) != "XeSS 2.0.1 (DP4a)") return 21;
    if (formatProviderLabel(Version{}, false) != "XeSS (DP4a)") return 22;

    // 4. Result string mapping
    if (std::wcscmp(resultToString(RESULT_SUCCESS), L"SUCCESS") != 0) return 23;
    if (std::wcscmp(resultToString(RESULT_ERROR_UNSUPPORTED_DEVICE), L"ERROR_UNSUPPORTED_DEVICE") != 0) return 24;

    // 5. Fail-open engine behavior with null device / uninitialized state
    edpe::IntelXessEngine engine;
    if (engine.isReady()) return 30;
    if (engine.initialize(nullptr)) return 31;
    edpe::TemporalFrameInputs dummy{};
    if (engine.evaluate(nullptr, dummy, nullptr)) return 32;
    engine.shutdown();

    std::printf("xess_logic_test: PASS\n");
    return 0;
}
