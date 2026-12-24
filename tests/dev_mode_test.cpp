#include "dev_mode.h"

#include <cstdio>

namespace {

int fail(int code, const char* msg) {
    std::fprintf(stderr, "dev_mode_test FAILED (%d): %s\n", code, msg);
    return code;
}

} // namespace

int main() {
    using namespace edpe;

    // 1. Strict ASCII parser checks
    if (parseDevModeValue(""))      return fail(1, "empty string must be false");
    if (parseDevModeValue("0"))     return fail(2, "\"0\" must be false");
    if (!parseDevModeValue("1"))    return fail(3, "\"1\" must be true");
    if (parseDevModeValue("2"))     return fail(4, "\"2\" must be false");
    if (parseDevModeValue("-1"))    return fail(5, "\"-1\" must be false");
    if (parseDevModeValue("true"))  return fail(6, "\"true\" must be false");
    if (parseDevModeValue("TRUE"))  return fail(7, "\"TRUE\" must be false");
    if (parseDevModeValue("1 "))    return fail(8, "\"1 \" with trailing space must be false");
    if (parseDevModeValue(" 1"))    return fail(9, "\" 1\" with leading space must be false");
    if (parseDevModeValue("1\n"))   return fail(10, "\"1\\n\" must be false");
    if (parseDevModeValue("10"))    return fail(11, "\"10\" must be false");
    if (parseDevModeValue("01"))    return fail(12, "\"01\" must be false");

    // 2. Strict wide-string parser checks
    if (parseDevModeValue(L""))     return fail(13, "L\"\" must be false");
    if (parseDevModeValue(L"0"))    return fail(14, "L\"0\" must be false");
    if (!parseDevModeValue(L"1"))   return fail(15, "L\"1\" must be true");
    if (parseDevModeValue(L"2"))    return fail(16, "L\"2\" must be false");
    if (parseDevModeValue(L"true")) return fail(17, "L\"true\" must be false");
    if (parseDevModeValue(L"1 "))   return fail(18, "L\"1 \" must be false");
    if (parseDevModeValue(L" 1"))   return fail(19, "L\" 1\" must be false");

    // 3. Centralized compile-time / runtime gate
#if defined(DEV) && (DEV == 1)
    if (!isDevModeEnabled(false))   return fail(20, "DEV=1 compile-time override must return true");
    if (!isDevModeEnabled(true))    return fail(21, "DEV=1 compile-time override with true must return true");
#else
    if (isDevModeEnabled(false))    return fail(22, "DEV=0/unset with configDevMode=false must return false");
    if (!isDevModeEnabled(true))    return fail(23, "configDevMode=true must return true");
#endif

    // 4. Tab visibility & active_tab fallback when DEV != 1
    if (!isUiTabVisible(kUiTabUpscaling, false))       return fail(24, "Upscaling tab must be visible when DEV=0");
    if (!isUiTabVisible(kUiTabHudVisuals, false))      return fail(25, "HUD & Visuals tab must be visible when DEV=0");
    if (!isUiTabVisible(kUiTabAppearance, false))      return fail(26, "Appearance tab must be visible when DEV=0");
    if (!isUiTabVisible(kUiTabNeuralRendering, false)) return fail(37, "Neural Rendering tab must be visible when DEV=0");
    if (isUiTabVisible(kUiTabDebug, false))            return fail(27, "Debug tab must be hidden when DEV=0");
    if (isUiTabVisible(kUiTabTuning, false))           return fail(28, "Tuning tab must be hidden when DEV=0");
    if (isUiTabVisible(-1, false))                     return fail(29, "Invalid tab -1 must be hidden");
    if (isUiTabVisible(99, false))                     return fail(30, "Invalid tab 99 must be hidden");

    if (sanitizeUiActiveTab(kUiTabDebug, false) != kUiTabUpscaling)
        return fail(31, "Active Debug tab must fall back to Upscaling when DEV=0");
    if (sanitizeUiActiveTab(kUiTabTuning, false) != kUiTabUpscaling)
        return fail(32, "Active Tuning tab must fall back to Upscaling when DEV=0");
    if (sanitizeUiActiveTab(kUiTabAppearance, false) != kUiTabAppearance)
        return fail(33, "Active Appearance tab must be preserved when DEV=0");
    if (sanitizeUiActiveTab(99, true) != kUiTabUpscaling)
        return fail(34, "Out-of-range tab must fall back to Upscaling even when DEV=1");

    // 5. Tab visibility when DEV == 1
    if (!isUiTabVisible(kUiTabDebug, true)) return fail(35, "Debug tab must be visible when DEV=1");
    if (sanitizeUiActiveTab(kUiTabDebug, true) != kUiTabDebug)
        return fail(36, "Active Debug tab must be preserved when DEV=1");

    // 6. Runtime debug feature & debug-view gating
    if (isDevFeatureActive(false, false))  return fail(38, "DEV=0 with opt=false must be false");
    if (isDevFeatureActive(false, true))   return fail(39, "DEV=0 with opt=true must stay false");
    if (isDevFeatureActive(true, false))   return fail(40, "DEV=1 with opt=false must be false");
    if (!isDevFeatureActive(true, true))   return fail(41, "DEV=1 with opt=true must be true");

    if (effectiveDevDebugView(false, 2, 4) != 0)  return fail(42, "DEV=0 must force debug view to 0");
    if (effectiveDevDebugView(true, 0, 4) != 0)   return fail(43, "DEV=1 with view=0 must return 0");
    if (effectiveDevDebugView(true, -1, 4) != 0)  return fail(44, "DEV=1 with negative view must return 0");
    if (effectiveDevDebugView(true, 3, 4) != 3)   return fail(45, "DEV=1 with view=3 must return 3");
    if (effectiveDevDebugView(true, 9, 4) != 4)   return fail(46, "DEV=1 with view>max must clamp to max");
    if (effectiveDevDebugView(true, 2, 0) != 0)   return fail(47, "maxView<=0 must return 0");
    if (effectiveDevDebugView(true, 2, -1) != 0)  return fail(48, "negative maxView must return 0");
    if (effectiveDevDebugView(false, 9, 4) != 0)  return fail(49, "DEV=0 with out-of-range view must return 0");

    std::printf("dev_mode_test PASSED\n");
    return 0;
}
