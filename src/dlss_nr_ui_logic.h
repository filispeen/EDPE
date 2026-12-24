#pragma once

#include "dlss_nr_availability_logic.h"

namespace edpe {

// Dedicated tab identifier for the "Neural Rendering" overlay tab.
// Chosen as 5 so it does not collide with tabs 0..4 across feat/phase-18 and feat/optimizations.
inline constexpr int kUiTabNeuralRendering = 5;

// Pure UI gating state for the "Neural Rendering" overlay tab.
struct DlssNrTabUiState {
    bool clickable = false;
    const char* disabledTooltip = nullptr;
};

// Evaluates whether the "Neural Rendering" tab can be opened and provides the tooltip text
// shown when hovering the disabled tab.
inline DlssNrTabUiState evaluateDlssNrTabUiState(const DlssNrAvailabilityInfo& avail) noexcept {
    DlssNrTabUiState st{};
    st.clickable = avail.available;
    if (!st.clickable) {
        st.disabledTooltip = (avail.unavailableReason[0] != '\0')
            ? avail.unavailableReason
            : "Neural Rendering unavailable: nvngx_dlssnr.dll not found. Place nvngx_dlssnr.dll beside EliteDangerous64.exe (or in dlssnr\\nvngx_dlssnr.dll) or set [NeuralRendering] LibraryPath in edpe.ini.";
    }
    return st;
}

// Safely falls back from the "Neural Rendering" tab to fallbackTab (default 0 = Upscaling & FPS)
// whenever nvngx_dlssnr.dll is unavailable, preventing focus/selection on a disabled tab.
inline int sanitizeActiveTabForNeuralRendering(int activeTab,
                                               bool neuralRenderingAvailable,
                                               int fallbackTab = 0) noexcept {
    if (activeTab == kUiTabNeuralRendering && !neuralRenderingAvailable) {
        return fallbackTab;
    }
    return activeTab;
}

} // namespace edpe
