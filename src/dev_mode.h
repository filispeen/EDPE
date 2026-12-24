#pragma once

#include <string_view>

namespace edpe {

// Single centralized UI tab IDs (kept stable for edpe::ui_theme::drawNavIcon).
inline constexpr int kUiTabUpscaling  = 0;
inline constexpr int kUiTabHudVisuals = 1;
inline constexpr int kUiTabAppearance = 2;
inline constexpr int kUiTabTuning     = 3;
inline constexpr int kUiTabDebug      = 4;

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

constexpr bool isUiTabVisible(int tabId, bool devModeEnabled, bool includeLegacyTuningTab = false) noexcept {
    switch (tabId) {
    case kUiTabUpscaling:
    case kUiTabHudVisuals:
    case kUiTabAppearance:
        return true;
    case kUiTabTuning:
        return includeLegacyTuningTab && devModeEnabled;
    case kUiTabDebug:
        return devModeEnabled;
    default:
        return false;
    }
}

constexpr int sanitizeUiActiveTab(int activeTab, bool devModeEnabled, bool includeLegacyTuningTab = false) noexcept {
    return isUiTabVisible(activeTab, devModeEnabled, includeLegacyTuningTab)
        ? activeTab
        : kUiTabUpscaling;
}

} // namespace edpe
