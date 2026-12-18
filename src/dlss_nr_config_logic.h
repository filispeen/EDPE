#pragma once

#include "nvidia_dlss_nr_backend.h"

#include <cmath>
#include <cstdint>

namespace edpe {

// Pure, header-only clamping and conversion helpers for [NeuralRendering] edpe.ini keys.
// Keeps Win32 GetPrivateProfile* I/O decoupled from testable C++20 validation logic.
struct DlssNrConfigValues {
    bool enabled = false;
    int hookPoint = 0;       // 0 = Render (Pre-Upscale), 1 = Upscaled (Post-Upscale)
    int detailStability = 1; // 0 = Off, 1 = Auto, 2 = Always
    int style = 0;           // 0 = Default, 1 = Natural, 2 = Cinematic
    int preset = 0;          // 0..3
    float intensity = 1.0f;
    float localStructure = 1.0f;
    float localTone = 1.0f;
};

inline int clampDlssNrInt(int value, int lo, int hi, int fallback) noexcept {
    if (value < lo || value > hi) return fallback;
    return value;
}

inline float clampDlssNrFloat(float value, float lo, float hi, float fallback) noexcept {
    if (!std::isfinite(value)) return fallback;
    if (value < lo) return lo;
    if (value > hi) return hi;
    return value;
}

inline DlssNrConfigValues sanitizeDlssNrConfig(const DlssNrConfigValues& raw) noexcept {
    DlssNrConfigValues out{};
    out.enabled = raw.enabled;
    out.hookPoint = clampDlssNrInt(raw.hookPoint, 0, 1, 0);
    out.detailStability = clampDlssNrInt(raw.detailStability, 0, 2, 1);
    out.style = clampDlssNrInt(raw.style, 0, 2, 0);
    out.preset = clampDlssNrInt(raw.preset, 0, 3, 0);
    out.intensity = clampDlssNrFloat(raw.intensity, 0.0f, 2.0f, 1.0f);
    out.localStructure = clampDlssNrFloat(raw.localStructure, 0.0f, 2.0f, 1.0f);
    out.localTone = clampDlssNrFloat(raw.localTone, 0.0f, 2.0f, 1.0f);
    return out;
}

inline DlssNrRuntimeConfig buildDlssNrRuntimeConfig(const DlssNrConfigValues& raw,
                                                    const std::string& libraryPathUtf8,
                                                    bool isWineOrProton) {
    const DlssNrConfigValues clean = sanitizeDlssNrConfig(raw);
    DlssNrRuntimeConfig out{};
    out.enabled = clean.enabled;
    out.libraryPath = libraryPathUtf8;
    out.isWineOrProton = isWineOrProton;
    out.useManualHooking = true;
    out.hookPoint = (clean.hookPoint == 1) ? DlssNrHookPoint::Upscaled : DlssNrHookPoint::Render;
    out.detailStability = (clean.detailStability == 0)
        ? DlssNrDetailStability::Off
        : (clean.detailStability == 2 ? DlssNrDetailStability::Always : DlssNrDetailStability::Auto);
    out.passes = 1u;
    out.style = (clean.style == 1)
        ? DlssNrStyle::Natural
        : (clean.style == 2 ? DlssNrStyle::Cinematic : DlssNrStyle::Default);
    out.preset = static_cast<uint32_t>(clean.preset);
    out.intensity = clean.intensity;
    out.localStructureStrength = clean.localStructure;
    out.localToneStrength = clean.localTone;
    out.skinStructureStrength = -1.0f;
    out.useAutoMask = true;
    return out;
}

} // namespace edpe
