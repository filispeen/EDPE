#pragma once

#include <string_view>

namespace edpe {

// Single centralized UI tab IDs (kept stable for edpe::ui_theme::drawNavIcon).
inline constexpr int kUiTabUpscaling  = 0;
inline constexpr int kUiTabHudVisuals = 1;
inline constexpr int kUiTabAppearance = 2;
inline constexpr int kUiTabTuning          = 3;
inline constexpr int kUiTabDebug           = 4;
inline constexpr int kUiTabNeuralRendering = 5;

// Strict parser for the DEV=1 flag: returns true ONLY for exact "1".
// Empty strings, "0", whitespace-padded values, "2", "true", etc. all return false.
constexpr bool parseDevModeValue(std::string_view raw) noexcept {
    return raw == "1";
}

constexpr bool parseDevModeValue(std::wstring_view raw) noexcept {
    return raw == L"1";
}

// Single centralized predicate for DEV=1 gating across UI and diagnostics.
// Supports optional compile-time override (-DDEV=1) alongside runtime [Overlay] DEV=1.
constexpr bool isDevModeEnabled(bool configDevMode) noexcept {
#if defined(DEV) && (DEV == 1)
    (void)configDevMode;
    return true;
#else
    return configDevMode;
#endif
}

constexpr bool isUiTabVisible(int tabId, bool devModeEnabled) noexcept {
    switch (tabId) {
    case kUiTabUpscaling:
    case kUiTabHudVisuals:
    case kUiTabAppearance:
    case kUiTabNeuralRendering:
        return true;
    case kUiTabDebug:
        return devModeEnabled;
    default:
        return false;
    }
}

constexpr int sanitizeUiActiveTab(int activeTab, bool devModeEnabled) noexcept {
    return isUiTabVisible(activeTab, devModeEnabled)
        ? activeTab
        : kUiTabUpscaling;
}

// Centralized runtime gate for DEV-only boolean toggles and debug views.
// Guarantees that debug modes stay strictly inactive when DEV != 1, even if
// legacy debug keys remain present in edpe.ini.
constexpr bool isDevFeatureActive(bool devModeEnabled, bool configuredEnabled) noexcept {
    return devModeEnabled && configuredEnabled;
}

constexpr int effectiveDevDebugView(bool devModeEnabled, int configuredView, int maxView) noexcept {
    if (!devModeEnabled || configuredView <= 0 || maxView <= 0) {
        return 0;
    }
    return (configuredView > maxView) ? maxView : configuredView;
}

} // namespace edpe
