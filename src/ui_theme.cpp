#include "ui_theme.h"
#include "config.h"

#include <imgui_internal.h>
#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>

namespace edpe::ui_theme {

namespace {

constexpr PresetMeta kPresets[static_cast<int>(UiPreset::Count)] = {
    // 0: 1. SiG Hybrid
    {
        UiPreset::SiGHybrid,
        "1. SiG Hybrid",
        "SiG Hybrid",
        "Sidebar Rail + Cockpit Holo chamfered borders + Minimal Glass (frost toggleable) + Pill FPS HUD in ED Orange.",
        UiColorTheme::Amber,
        2,      // Top-Right
        635.0f, // Menu width
        490.0f, // Menu height
        46.0f,  // Graph height
        1.65f,  // HUD FPS scale
        true,   // uppercaseHeaders
        false,  // pillSegmentedTabs
        false,  // topAccentBarHud
        true,   // hudHeaderDivider
        true,   // hudGraphBorder

        MenuLayout::Sidebar,
        CornerShape::Chamfer,
        14.0f,
        BorderStyle::Accent,
        UiFontKind::Tactical,
        CardStyle::AccentBar,
        true,   // menuScanlines
        true,   // useSwitches

        HudLayout::Pill,
        CornerShape::Chamfer,
        10.0f,
        BorderStyle::Accent,
        UiFontKind::Tactical,
        true,   // hudScanlines
        false,  // hudModHeader
        false,  // hudModFt
        true,   // hudModGraph
        false,  // hudModSpecs
        false,  // hudModMeters

        true,   // defaultFrostEnabled
        20      // defaultFrostRadius
    },
    // 1: 2. Minimal Glass
    {
        UiPreset::MinimalGlass,
        "2. Minimal Glass",
        "Minimal Glass",
        "Frosted glass cards, pill-segmented tabs, hairline dividers, toggle switches & clean vertical HUD.",
        UiColorTheme::Slate,
        2,      // Top-Right
        448.0f,
        520.0f,
        66.0f,
        1.70f,
        false,
        true,   // pillSegmentedTabs
        false,
        false,  // hudHeaderDivider
        false,  // hudGraphBorder

        MenuLayout::TopTabs,
        CornerShape::Rounded,
        16.0f,
        BorderStyle::Subtle,
        UiFontKind::Sans,
        CardStyle::Flat,
        false,
        true,

        HudLayout::Vertical,
        CornerShape::Rounded,
        16.0f,
        BorderStyle::Subtle,
        UiFontKind::Sans,
        false,
        true,
        true,
        true,
        true,
        false,

        true,
        22
    },
    // 2: 3. Cockpit Hologram
    {
        UiPreset::CockpitHolo,
        "3. Cockpit Hologram",
        "Cockpit Holo",
        "Diegetic Elite Dangerous 45° chamfered corners, subtle scanlines, uppercase headers & load bars.",
        UiColorTheme::Slate,
        2,      // Top-Right
        490.0f,
        520.0f,
        74.0f,
        1.70f,
        true,
        false,
        false,
        true,   // hudHeaderDivider
        true,   // hudGraphBorder

        MenuLayout::TopTabs,
        CornerShape::Chamfer,
        14.0f,
        BorderStyle::Accent,
        UiFontKind::Tactical,
        CardStyle::AccentBar,
        true,
        false,

        HudLayout::Vertical,
        CornerShape::Chamfer,
        12.0f,
        BorderStyle::Accent,
        UiFontKind::Tactical,
        true,
        true,
        true,
        true,
        true,
        true,

        true,
        14
    },
    // 3: 4. Tactical RTSS
    {
        UiPreset::TacticalRtss,
        "4. Tactical RTSS",
        "Tactical RTSS",
        "High-density monospace telemetry layout, sharp 2px edges, taller frametime graph & bar meters.",
        UiColorTheme::Slate,
        2,      // Top-Right
        468.0f,
        520.0f,
        88.0f,
        1.95f,
        false,
        false,
        true,   // topAccentBarHud
        true,   // hudHeaderDivider
        true,   // hudGraphBorder

        MenuLayout::TopTabs,
        CornerShape::Sharp,
        2.0f,
        BorderStyle::Subtle,
        UiFontKind::Mono,
        CardStyle::AccentBar,
        false,
        false,

        HudLayout::Vertical,
        CornerShape::Sharp,
        2.0f,
        BorderStyle::Subtle,
        UiFontKind::Mono,
        false,
        true,
        true,
        true,
        true,
        true,

        true,
        14
    },
    // 4: 5. Sidebar Rail + Bar HUD
    {
        UiPreset::SidebarBarHud,
        "5. Sidebar Rail + Bar HUD",
        "Sidebar + Bar",
        "Wide studio window with left vertical icon rail + low horizontal bottom strip HUD.",
        UiColorTheme::Slate,
        6,      // Bottom
        635.0f,
        475.0f,
        54.0f,
        1.70f,
        false,
        false,
        false,
        true,   // hudHeaderDivider
        true,   // hudGraphBorder

        MenuLayout::Sidebar,
        CornerShape::Rounded,
        8.0f,
        BorderStyle::Subtle,
        UiFontKind::Sans,
        CardStyle::Elevated,
        false,
        false,

        HudLayout::BarBottom,
        CornerShape::Rounded,
        8.0f,
        BorderStyle::Subtle,
        UiFontKind::Sans,
        false,
        false,
        true,
        true,
        true,
        false,

        true,
        14
    },
};

ImVec4 shadeRgb(uint32_t rgb, int delta, float alpha) {
    const int r = std::clamp(static_cast<int>((rgb >> 16) & 0xFFu) + delta, 0, 255);
    const int g = std::clamp(static_cast<int>((rgb >> 8) & 0xFFu) + delta, 0, 255);
    const int b = std::clamp(static_cast<int>(rgb & 0xFFu) + delta, 0, 255);
    return ImVec4(r / 255.0f, g / 255.0f, b / 255.0f, alpha);
}

ColorPalette makeBasePalette(UiColorTheme theme) {
    ColorPalette p{};
    if (theme == UiColorTheme::Amber) {
        p.surfaceBase      = ImVec4(18 / 255.f, 14 / 255.f, 10 / 255.f, 0.94f);
        p.surfaceHud       = ImVec4(18 / 255.f, 13 / 255.f, 9 / 255.f, 0.87f);
        p.surfaceRaised    = ImVec4(31 / 255.f, 23 / 255.f, 16 / 255.f, 0.92f);
        p.surfaceRecessed  = ImVec4(10 / 255.f, 7 / 255.f, 5 / 255.f, 0.94f);
        p.surfaceHover     = ImVec4(46 / 255.f, 34 / 255.f, 22 / 255.f, 0.95f);
        p.surfaceTitlebar  = ImVec4(26 / 255.f, 19 / 255.f, 13 / 255.f, 0.98f);
        p.borderSubtle     = ImVec4(1.0f, 162 / 255.f, 66 / 255.f, 0.18f);
        p.borderControl    = ImVec4(1.0f, 178 / 255.f, 96 / 255.f, 0.50f);
        p.borderStrong     = ImVec4(1.0f, 178 / 255.f, 96 / 255.f, 0.52f);
        p.trackBg          = ImVec4(128 / 255.f, 102 / 255.f, 77 / 255.f, 0.90f);
        p.cardAccentFill   = ImVec4(31 / 255.f, 23 / 255.f, 16 / 255.f, 0.45f);
        p.scanlineCol      = ImVec4(1.0f, 162 / 255.f, 66 / 255.f, 0.035f);
        p.textShadow       = ImVec4(0.0f, 0.0f, 0.0f, 0.92f);
        p.swatchRingActive = ImVec4(1.0f, 1.0f, 1.0f, 0.94f);
        p.textPrimary      = rgbToImVec4(0xF3ECE4u);
        p.textSecondary    = rgbToImVec4(0xD4C0AAu);
        p.textMuted        = rgbToImVec4(0xAE9984u);
        p.textOnAccent     = rgbToImVec4(0x1A0E04u);
        p.accentPrimary    = rgbToImVec4(0xFF8C24u);
        p.accentHover      = rgbToImVec4(0xFFA652u);
        p.accentMuted      = ImVec4(1.0f, 140 / 255.f, 36 / 255.f, 0.16f);
        p.accentBorder     = ImVec4(1.0f, 140 / 255.f, 36 / 255.f, 0.48f);
        p.statusGood       = rgbToImVec4(0x52D17Au);
        p.statusGoodBg     = ImVec4(82 / 255.f, 209 / 255.f, 122 / 255.f, 0.13f);
        p.statusWarn       = rgbToImVec4(0xFBBF24u);
        p.statusWarnBg     = ImVec4(251 / 255.f, 191 / 255.f, 36 / 255.f, 0.15f);
        p.statusCrit       = rgbToImVec4(0xF87171u);
        p.statusCritBg     = ImVec4(248 / 255.f, 113 / 255.f, 113 / 255.f, 0.16f);
        p.chartTotal       = rgbToImVec4(0xFF8C24u);
        p.chartGame        = rgbToImVec4(0xF3ECE4u);
        p.chartUpscaler    = rgbToImVec4(0x38BDF8u);
        p.chartGrid        = ImVec4(1.0f, 162 / 255.f, 66 / 255.f, 0.14f);
        p.chartFillTop     = ImVec4(p.chartTotal.x, p.chartTotal.y, p.chartTotal.z, 0.24f);
        p.chartFillBottom  = ImVec4(p.chartTotal.x, p.chartTotal.y, p.chartTotal.z, 0.0f);
    } else if (theme == UiColorTheme::HighContrast) {
        p.surfaceBase      = ImVec4(5 / 255.f, 6 / 255.f, 8 / 255.f, 0.98f);
        p.surfaceHud       = ImVec4(4 / 255.f, 5 / 255.f, 7 / 255.f, 0.96f);
        p.surfaceRaised    = ImVec4(18 / 255.f, 20 / 255.f, 24 / 255.f, 0.98f);
        p.surfaceRecessed  = ImVec4(0.0f, 0.0f, 0.0f, 1.0f);
        p.surfaceHover     = ImVec4(38 / 255.f, 44 / 255.f, 54 / 255.f, 0.98f);
        p.surfaceTitlebar  = rgbToImVec4(0x0D0F14u);
        p.borderSubtle     = ImVec4(1.0f, 1.0f, 1.0f, 0.34f);
        p.borderControl    = ImVec4(1.0f, 1.0f, 1.0f, 0.68f);
        p.borderStrong     = ImVec4(1.0f, 1.0f, 1.0f, 0.72f);
        p.trackBg          = ImVec4(92 / 255.f, 102 / 255.f, 118 / 255.f, 0.95f);
        p.cardAccentFill   = ImVec4(18 / 255.f, 20 / 255.f, 24 / 255.f, 0.55f);
        p.scanlineCol      = ImVec4(1.0f, 1.0f, 1.0f, 0.04f);
        p.textShadow       = ImVec4(0.0f, 0.0f, 0.0f, 0.96f);
        p.swatchRingActive = ImVec4(1.0f, 1.0f, 1.0f, 1.0f);
        p.textPrimary      = rgbToImVec4(0xFFFFFFu);
        p.textSecondary    = rgbToImVec4(0xDCE4EEu);
        p.textMuted        = rgbToImVec4(0xB2BCCBu);
        p.textOnAccent     = rgbToImVec4(0x000000u);
        p.accentPrimary    = rgbToImVec4(0x38BDF8u);
        p.accentHover      = rgbToImVec4(0x7DD3FCu);
        p.accentMuted      = ImVec4(56 / 255.f, 189 / 255.f, 248 / 255.f, 0.25f);
        p.accentBorder     = rgbToImVec4(0x38BDF8u);
        p.statusGood       = rgbToImVec4(0x4ADE80u);
        p.statusGoodBg     = ImVec4(74 / 255.f, 222 / 255.f, 128 / 255.f, 0.22f);
        p.statusWarn       = rgbToImVec4(0xFACC15u);
        p.statusWarnBg     = ImVec4(250 / 255.f, 204 / 255.f, 21 / 255.f, 0.24f);
        p.statusCrit       = rgbToImVec4(0xFF5C5Cu);
        p.statusCritBg     = ImVec4(1.0f, 92 / 255.f, 92 / 255.f, 0.26f);
        p.chartTotal       = rgbToImVec4(0xFACC15u);
        p.chartGame        = rgbToImVec4(0xFFFFFFu);
        p.chartUpscaler    = rgbToImVec4(0x38BDF8u);
        p.chartGrid        = ImVec4(1.0f, 1.0f, 1.0f, 0.26f);
        p.chartFillTop     = ImVec4(p.chartTotal.x, p.chartTotal.y, p.chartTotal.z, 0.26f);
        p.chartFillBottom  = ImVec4(p.chartTotal.x, p.chartTotal.y, p.chartTotal.z, 0.0f);
    } else {
        // Slate
        p.surfaceBase      = ImVec4(14 / 255.f, 17 / 255.f, 23 / 255.f, 0.94f);
        p.surfaceHud       = ImVec4(14 / 255.f, 17 / 255.f, 23 / 255.f, 0.86f);
        p.surfaceRaised    = ImVec4(24 / 255.f, 30 / 255.f, 40 / 255.f, 0.92f);
        p.surfaceRecessed  = ImVec4(8 / 255.f, 10 / 255.f, 14 / 255.f, 0.92f);
        p.surfaceHover     = ImVec4(36 / 255.f, 45 / 255.f, 60 / 255.f, 0.95f);
        p.surfaceTitlebar  = ImVec4(18 / 255.f, 23 / 255.f, 32 / 255.f, 0.98f);
        p.borderSubtle     = ImVec4(1.0f, 1.0f, 1.0f, 0.11f);
        p.borderControl    = ImVec4(1.0f, 1.0f, 1.0f, 0.36f);
        p.borderStrong     = ImVec4(1.0f, 1.0f, 1.0f, 0.40f);
        p.trackBg          = ImVec4(92 / 255.f, 108 / 255.f, 132 / 255.f, 0.90f);
        p.cardAccentFill   = ImVec4(24 / 255.f, 30 / 255.f, 40 / 255.f, 0.45f);
        p.scanlineCol      = ImVec4(1.0f, 1.0f, 1.0f, 0.028f);
        p.textShadow       = ImVec4(0.0f, 0.0f, 0.0f, 0.92f);
        p.swatchRingActive = ImVec4(1.0f, 1.0f, 1.0f, 0.94f);
        p.textPrimary      = rgbToImVec4(0xE6EDF3u);
        p.textSecondary    = rgbToImVec4(0xB4C2D4u);
        p.textMuted        = rgbToImVec4(0x90A0B5u);
        p.textOnAccent     = rgbToImVec4(0x08121Au);
        p.accentPrimary    = rgbToImVec4(0x38BDF8u);
        p.accentHover      = rgbToImVec4(0x7DD3FCu);
        p.accentMuted      = ImVec4(56 / 255.f, 189 / 255.f, 248 / 255.f, 0.15f);
        p.accentBorder     = ImVec4(56 / 255.f, 189 / 255.f, 248 / 255.f, 0.42f);
        p.statusGood       = rgbToImVec4(0x4ADE80u);
        p.statusGoodBg     = ImVec4(74 / 255.f, 222 / 255.f, 128 / 255.f, 0.13f);
        p.statusWarn       = rgbToImVec4(0xFBBF24u);
        p.statusWarnBg     = ImVec4(251 / 255.f, 191 / 255.f, 36 / 255.f, 0.14f);
        p.statusCrit       = rgbToImVec4(0xF87171u);
        p.statusCritBg     = ImVec4(248 / 255.f, 113 / 255.f, 113 / 255.f, 0.16f);
        p.chartTotal       = rgbToImVec4(0xF59E0Bu);
        p.chartGame        = rgbToImVec4(0xE2E8F0u);
        p.chartUpscaler    = rgbToImVec4(0x38BDF8u);
        p.chartGrid        = ImVec4(1.0f, 1.0f, 1.0f, 0.10f);
        p.chartFillTop     = ImVec4(p.chartTotal.x, p.chartTotal.y, p.chartTotal.z, 0.24f);
        p.chartFillBottom  = ImVec4(p.chartTotal.x, p.chartTotal.y, p.chartTotal.z, 0.0f);
    }
    return p;
}

void applyCustomSurfaceColors(ColorPalette& p, uint32_t accentRgb, uint32_t bgRgb, int alphaPct, bool isHud) {
    const float a = std::clamp(alphaPct, 10, 100) / 100.0f;
    const float innerA = std::min(1.0f, a);
    const float cardA = std::max(0.06f, a * 0.85f);
    const bool lightBg = (wcagRelativeLuminance(bgRgb) > 0.35f);

    p.accentPrimary = rgbToImVec4(accentRgb, 1.0f);
    p.accentHover   = shadeRgb(accentRgb, lightBg ? -24 : 28, 1.0f);
    p.accentMuted   = rgbToImVec4(accentRgb, lightBg ? 0.22f : 0.16f);
    p.accentBorder  = rgbToImVec4(accentRgb, lightBg ? 0.65f : 0.44f);
    p.textOnAccent  = contrastTextForAccent(accentRgb);

    if (lightBg) {
        p.textPrimary      = rgbToImVec4(0x10141Au);
        p.textSecondary    = rgbToImVec4(0x334155u);
        p.textMuted        = rgbToImVec4(0x475569u);
        p.borderSubtle     = ImVec4(0.0f, 0.0f, 0.0f, 0.18f);
        p.borderControl    = ImVec4(0.0f, 0.0f, 0.0f, 0.45f);
        p.borderStrong     = ImVec4(0.0f, 0.0f, 0.0f, 0.58f);
        p.trackBg          = shadeRgb(bgRgb, -72, 0.90f);
        p.scanlineCol      = ImVec4(0.0f, 0.0f, 0.0f, 0.04f);
        p.textShadow       = ImVec4(1.0f, 1.0f, 1.0f, 0.75f);
        p.swatchRingActive = ImVec4(0.0f, 0.0f, 0.0f, 0.90f);
        p.chartGame        = rgbToImVec4(0x1E293Bu);
        p.chartGrid        = ImVec4(0.0f, 0.0f, 0.0f, 0.16f);
        p.statusGood       = rgbToImVec4(0x15803Du);
        p.statusWarn       = rgbToImVec4(0xB45309u);
        p.statusCrit       = rgbToImVec4(0xB91C1Cu);
    } else {
        p.trackBg = shadeRgb(bgRgb, 72, 0.90f);
    }

    if (isHud) {
        p.surfaceHud      = rgbToImVec4(bgRgb, a);
        p.surfaceBase     = p.surfaceHud;
        p.surfaceRecessed = shadeRgb(bgRgb, lightBg ? -24 : -8, innerA);
        p.chartUpscaler   = p.accentPrimary;
    } else {
        p.surfaceBase     = rgbToImVec4(bgRgb, a);
        p.surfaceRaised   = shadeRgb(bgRgb, lightBg ? -10 : 12, cardA);
        p.surfaceRecessed = shadeRgb(bgRgb, lightBg ? -24 : -8, innerA);
        p.surfaceTitlebar = shadeRgb(bgRgb, lightBg ? -12 : 6, innerA);
        p.surfaceHover    = shadeRgb(bgRgb, lightBg ? -20 : 22, std::min(1.0f, cardA + 0.06f));
    }
    p.cardAccentFill  = ImVec4(p.surfaceRaised.x, p.surfaceRaised.y, p.surfaceRaised.z, 0.45f);
    p.chartFillTop    = ImVec4(p.chartTotal.x, p.chartTotal.y, p.chartTotal.z, 0.24f);
    p.chartFillBottom = ImVec4(p.chartTotal.x, p.chartTotal.y, p.chartTotal.z, 0.0f);
}

void toUpperAscii(const char* src, char* dst, size_t dstCap) {
    if (!dst || dstCap == 0) return;
    if (!src) {
        dst[0] = '\0';
        return;
    }
    size_t i = 0;
    for (; i + 1 < dstCap && src[i] != '\0'; ++i) {
        dst[i] = static_cast<char>(std::toupper(static_cast<unsigned char>(src[i])));
    }
    dst[i] = '\0';
}

void drawDashedPolyline(ImDrawList* dl, const ImVec2* pts, int count, ImU32 col, float thickness, float dashLen, float gapLen) {
    if (!dl || !pts || count < 2) return;
    for (int i = 0; i < count; ++i) {
        const ImVec2 a = pts[i];
        const ImVec2 b = pts[(i + 1) % count];
        const float dx = b.x - a.x;
        const float dy = b.y - a.y;
        const float len = std::sqrt(dx * dx + dy * dy);
        if (len < 0.5f) continue;
        const float ux = dx / len;
        const float uy = dy / len;
        float t = 0.0f;
        while (t < len) {
            const float tEnd = (std::min)(t + dashLen, len);
            dl->AddLine(ImVec2(a.x + ux * t, a.y + uy * t),
                        ImVec2(a.x + ux * tEnd, a.y + uy * tEnd),
                        col, thickness);
            t += dashLen + gapLen;
        }
    }
}

} // namespace

const PresetMeta& getPresetMeta(int presetIdx) {
    const int clamped = std::clamp(presetIdx, 0, static_cast<int>(UiPreset::Count) - 1);
    return kPresets[clamped];
}

const PresetMeta& getPresetMeta(UiPreset preset) {
    return getPresetMeta(static_cast<int>(preset));
}

float wcagRelativeLuminance(uint32_t rgb) {
    auto lin = [](uint32_t ch) -> float {
        const float s = static_cast<float>(ch & 0xFFu) / 255.0f;
        return (s <= 0.03928f) ? (s / 12.92f) : std::pow((s + 0.055f) / 1.055f, 2.4f);
    };
    const float r = lin((rgb >> 16) & 0xFFu);
    const float g = lin((rgb >> 8) & 0xFFu);
    const float b = lin(rgb & 0xFFu);
    return 0.2126f * r + 0.7152f * g + 0.0722f * b;
}

float wcagContrastRatio(const ImVec4& fg, const ImVec4& bg) {
    const float a = std::clamp(fg.w, 0.0f, 1.0f);
    const ImVec4 compFg(
        fg.x * a + bg.x * (1.0f - a),
        fg.y * a + bg.y * (1.0f - a),
        fg.z * a + bg.z * (1.0f - a),
        1.0f);
    const float l1 = wcagRelativeLuminance(imVec4ToRgb(compFg));
    const float l2 = wcagRelativeLuminance(imVec4ToRgb(bg));
    const float hi = (std::max)(l1, l2);
    const float lo = (std::min)(l1, l2);
    return (hi + 0.05f) / (lo + 0.05f);
}

ImVec4 contrastTextForAccent(uint32_t accentRgb) {
    return (wcagRelativeLuminance(accentRgb) > 0.17913f)
        ? rgbToImVec4(0x081018u)
        : rgbToImVec4(0xFFFFFFu);
}

ImVec4 rgbToImVec4(uint32_t rgb, float alpha) {
    return ImVec4(
        static_cast<float>((rgb >> 16) & 0xFFu) / 255.0f,
        static_cast<float>((rgb >> 8) & 0xFFu) / 255.0f,
        static_cast<float>(rgb & 0xFFu) / 255.0f,
        alpha);
}

uint32_t imVec4ToRgb(const ImVec4& c) {
    const uint32_t r = static_cast<uint32_t>(std::clamp(std::lround(c.x * 255.0f), 0l, 255l));
    const uint32_t g = static_cast<uint32_t>(std::clamp(std::lround(c.y * 255.0f), 0l, 255l));
    const uint32_t b = static_cast<uint32_t>(std::clamp(std::lround(c.z * 255.0f), 0l, 255l));
    return (r << 16) | (g << 8) | b;
}

void themeDefaults(UiColorTheme theme, uint32_t& outAccentRgb, uint32_t& outBgRgb, int& outMenuAlpha, int& outHudAlpha) {
    switch (theme) {
    case UiColorTheme::Amber:
        outAccentRgb = 0xFF8C24u;
        outBgRgb     = 0x120E0Au;
        outMenuAlpha = 94;
        outHudAlpha  = 87;
        break;
    case UiColorTheme::HighContrast:
        outAccentRgb = 0x38BDF8u;
        outBgRgb     = 0x050608u;
        outMenuAlpha = 98;
        outHudAlpha  = 96;
        break;
    case UiColorTheme::Slate:
    default:
        outAccentRgb = 0x38BDF8u;
        outBgRgb     = 0x0E1117u;
        outMenuAlpha = 94;
        outHudAlpha  = 86;
        break;
    }
}

ResolvedAppearance resolveAppearance(const Config& cfg) {
    ResolvedAppearance out{};
    const PresetMeta& meta = getPresetMeta(cfg.uiPreset);
    const UiColorTheme theme = static_cast<UiColorTheme>(std::clamp(cfg.uiColorTheme, 0, static_cast<int>(UiColorTheme::Count) - 1));
    const ColorPalette basePal = makeBasePalette(theme);

    auto resolveBool = [](int opt, bool defVal) -> bool {
        return (opt < 0) ? defVal : (opt != 0);
    };

    // Menu
    out.menu.isHud             = false;
    out.menu.preset            = meta.id;
    out.menu.theme             = theme;
    out.menu.menuLayout        = (cfg.uiMenuLayout >= 0 && cfg.uiMenuLayout < static_cast<int>(MenuLayout::Count))
                                     ? static_cast<MenuLayout>(cfg.uiMenuLayout)
                                     : meta.menuLayout;
    out.menu.menuFixed         = resolveBool(cfg.uiMenuFixed, false);
    out.menu.menuRightSide     = out.menu.menuFixed && resolveBool(cfg.uiMenuRightSide, false);
    out.menu.defaultMenuWidth  = meta.defaultMenuWidth;
    out.menu.defaultMenuHeight = meta.defaultMenuHeight;
    if (out.menu.menuLayout == MenuLayout::Sidebar) {
        out.menu.defaultMenuWidth = (std::max)(out.menu.defaultMenuWidth, 635.0f);
    } else if (out.menu.menuLayout == MenuLayout::Bento) {
        out.menu.defaultMenuWidth = (std::max)(out.menu.defaultMenuWidth, 620.0f);
    } else if (out.menu.menuLayout == MenuLayout::Drawer) {
        out.menu.defaultMenuWidth = 400.0f;
    } else if (out.menu.menuLayout == MenuLayout::BottomDeck) {
        out.menu.defaultMenuWidth = 960.0f;
        out.menu.defaultMenuHeight = 315.0f;
    }
    out.menu.pillSegmentedTabs = meta.pillSegmentedTabs;
    out.menu.shape             = (cfg.uiMenuShape >= 0 && cfg.uiMenuShape < static_cast<int>(CornerShape::Count))
                                     ? static_cast<CornerShape>(cfg.uiMenuShape)
                                     : meta.menuShape;
    out.menu.radius            = (cfg.uiMenuRadius >= 0) ? static_cast<float>(std::clamp(cfg.uiMenuRadius, 0, 20)) : meta.menuRadius;
    if (out.menu.shape == CornerShape::Sharp) out.menu.radius = 2.0f;
    else if (out.menu.shape == CornerShape::Pill) out.menu.radius = 20.0f;
    out.menu.chamferSize       = (out.menu.shape == CornerShape::Cyber) ? 20.0f : 14.0f;
    out.menu.border            = (cfg.uiMenuBorder >= 0 && cfg.uiMenuBorder < static_cast<int>(BorderStyle::Count))
                                     ? static_cast<BorderStyle>(cfg.uiMenuBorder)
                                     : meta.menuBorder;
    out.menu.font              = (cfg.uiMenuFont >= 0 && cfg.uiMenuFont < static_cast<int>(UiFontKind::Count))
                                     ? static_cast<UiFontKind>(cfg.uiMenuFont)
                                     : meta.menuFont;
    out.menu.cardStyle         = (cfg.uiMenuCardStyle >= 0 && cfg.uiMenuCardStyle < static_cast<int>(CardStyle::Count))
                                     ? static_cast<CardStyle>(cfg.uiMenuCardStyle)
                                     : meta.cardStyle;
    out.menu.scanlines         = resolveBool(cfg.uiMenuScanlines, meta.menuScanlines);
    out.menu.useSwitches       = resolveBool(cfg.uiMenuSwitches, meta.useSwitches);
    out.menu.uppercaseHeaders  = meta.uppercaseHeaders || (out.menu.font == UiFontKind::Tactical);
    out.menu.hudHeaderDivider  = true;
    out.menu.hudGraphBorder    = true;
    out.menu.frostEnabled      = cfg.uiFrostEnabled;
    out.menu.frostRadius       = cfg.uiFrostEnabled ? std::clamp(cfg.uiFrostBlurRadius, 0, 28) : 0;

    // HUD
    out.hud.isHud              = true;
    out.hud.preset             = meta.id;
    out.hud.theme              = theme;
    out.hud.hudLayout          = (cfg.uiHudLayout >= 0 && cfg.uiHudLayout < static_cast<int>(HudLayout::Count))
                                     ? static_cast<HudLayout>(cfg.uiHudLayout)
                                     : meta.hudLayout;
    out.hud.defaultHudCorner   = meta.defaultHudCorner;
    out.hud.defaultGraphHeight = meta.defaultGraphHeight;
    out.hud.hudFpsScale        = meta.defaultHudFpsScale;
    out.hud.topAccentBarHud    = meta.topAccentBarHud;
    out.hud.hudHeaderDivider   = meta.hudHeaderDivider;
    out.hud.shape              = (cfg.uiHudShape >= 0 && cfg.uiHudShape < static_cast<int>(CornerShape::Count))
                                     ? static_cast<CornerShape>(cfg.uiHudShape)
                                     : meta.hudShape;
    out.hud.radius             = (cfg.uiHudRadius >= 0) ? static_cast<float>(std::clamp(cfg.uiHudRadius, 0, 20)) : meta.hudRadius;
    if (out.hud.shape == CornerShape::Sharp) out.hud.radius = 2.0f;
    else if (out.hud.shape == CornerShape::Pill) out.hud.radius = 20.0f;
    out.hud.chamferSize        = (out.hud.shape == CornerShape::Cyber)
                                     ? 16.0f
                                     : ((meta.hudShape == CornerShape::Chamfer) ? meta.hudRadius : 12.0f);
    out.hud.border             = (cfg.uiHudBorder >= 0 && cfg.uiHudBorder < static_cast<int>(BorderStyle::Count))
                                     ? static_cast<BorderStyle>(cfg.uiHudBorder)
                                     : meta.hudBorder;
    out.hud.hudGraphBorder     = (cfg.uiHudBorder >= 0) ? (out.hud.border != BorderStyle::None) : meta.hudGraphBorder;
    out.hud.font               = (cfg.uiHudFont >= 0 && cfg.uiHudFont < static_cast<int>(UiFontKind::Count))
                                     ? static_cast<UiFontKind>(cfg.uiHudFont)
                                     : meta.hudFont;
    out.hud.scanlines          = resolveBool(cfg.uiHudScanlines, meta.hudScanlines);
    out.hud.uppercaseHeaders   = meta.uppercaseHeaders || (out.hud.font == UiFontKind::Tactical);
    out.hud.frostEnabled       = cfg.uiFrostEnabled;
    out.hud.frostRadius        = cfg.uiFrostEnabled ? std::clamp(cfg.uiFrostBlurRadius, 0, 28) : 0;

    // HUD module defaults depend on layout if overridden, otherwise preset defaults
    bool defHeader = meta.hudModHeader;
    bool defFt     = meta.hudModFt;
    bool defGraph  = meta.hudModGraph;
    bool defSpecs  = meta.hudModSpecs;
    bool defMeters = meta.hudModMeters;
    if (cfg.uiHudLayout >= 0) {
        switch (out.hud.hudLayout) {
        case HudLayout::Pill:
            defHeader = false; defFt = false; defGraph = true; defSpecs = false; break;
        case HudLayout::BarBottom:
            defHeader = false; defFt = true;  defGraph = true; defSpecs = true;  break;
        case HudLayout::Micro:
            defHeader = false; defFt = true;  defGraph = true; defSpecs = false; break;
        case HudLayout::Vertical:
        case HudLayout::Split2Col:
        default:
            defHeader = true;  defFt = true;  defGraph = true; defSpecs = true;  break;
        }
    }
    out.hud.modHeader = resolveBool(cfg.uiHudModHeader, defHeader);
    out.hud.modFt     = resolveBool(cfg.uiHudModFt, defFt);
    out.hud.modGraph  = resolveBool(cfg.uiHudModGraph, defGraph);
    out.hud.modSpecs  = resolveBool(cfg.uiHudModSpecs, defSpecs);
    out.hud.modMeters = resolveBool(cfg.uiHudModMeters, defMeters);

    // Colors
    out.menu.palette = basePal;
    out.hud.palette  = basePal;
    uint32_t defAcc = 0, defBg = 0;
    int defMenuA = 94, defHudA = 86;
    themeDefaults(theme, defAcc, defBg, defMenuA, defHudA);
    out.menu.alphaPct = cfg.uiCustomColors ? std::clamp(cfg.uiMenuAlpha, 10, 100) : defMenuA;
    out.hud.alphaPct  = cfg.uiCustomColors
                            ? std::clamp((cfg.uiColorMode == 0) ? cfg.uiMenuAlpha : cfg.uiHudAlpha, 10, 100)
                            : defHudA;

    if (cfg.uiCustomColors) {
        applyCustomSurfaceColors(out.menu.palette, cfg.uiMenuAccentRgb, cfg.uiMenuBgRgb, out.menu.alphaPct, false);
        if (cfg.uiColorMode == 0) {
            applyCustomSurfaceColors(out.hud.palette, cfg.uiMenuAccentRgb, cfg.uiMenuBgRgb, out.menu.alphaPct, true);
        } else {
            applyCustomSurfaceColors(out.hud.palette, cfg.uiHudAccentRgb, cfg.uiHudBgRgb, out.hud.alphaPct, true);
        }
    }
    out.menu.lowAlphaTextShadow = (out.menu.alphaPct < 60);
    out.hud.lowAlphaTextShadow  = (out.hud.alphaPct < 60);
    return out;
}

void resetBuilderOverrides(Config& cfg) {
    cfg.uiMenuLayout    = -1;
    cfg.uiMenuFixed     = -1;
    cfg.uiMenuRightSide = -1;
    cfg.uiMenuShape     = -1;
    cfg.uiMenuRadius    = -1;
    cfg.uiMenuBorder    = -1;
    cfg.uiMenuFont      = -1;
    cfg.uiMenuCardStyle = -1;
    cfg.uiMenuScanlines = -1;
    cfg.uiMenuSwitches  = -1;

    cfg.uiHudLayout     = -1;
    cfg.uiHudShape      = -1;
    cfg.uiHudRadius     = -1;
    cfg.uiHudBorder     = -1;
    cfg.uiHudFont       = -1;
    cfg.uiHudScanlines  = -1;
    cfg.uiHudModHeader  = -1;
    cfg.uiHudModFt      = -1;
    cfg.uiHudModGraph   = -1;
    cfg.uiHudModSpecs   = -1;
    cfg.uiHudModMeters  = -1;
}

bool hasBuilderOverrides(const Config& cfg) {
    if (cfg.uiMenuLayout >= 0 || cfg.uiMenuFixed >= 0 || cfg.uiMenuRightSide >= 0 ||
        cfg.uiMenuShape >= 0 || cfg.uiMenuRadius >= 0 || cfg.uiMenuBorder >= 0 ||
        cfg.uiMenuFont >= 0 || cfg.uiMenuCardStyle >= 0 || cfg.uiMenuScanlines >= 0 ||
        cfg.uiMenuSwitches >= 0) {
        return true;
    }
    if (cfg.uiHudLayout >= 0 || cfg.uiHudShape >= 0 || cfg.uiHudRadius >= 0 ||
        cfg.uiHudBorder >= 0 || cfg.uiHudFont >= 0 || cfg.uiHudScanlines >= 0 ||
        cfg.uiHudModHeader >= 0 || cfg.uiHudModFt >= 0 || cfg.uiHudModGraph >= 0 ||
        cfg.uiHudModSpecs >= 0 || cfg.uiHudModMeters >= 0) {
        return true;
    }
    const PresetMeta& meta = getPresetMeta(cfg.uiPreset);
    if (cfg.uiFrostEnabled != meta.defaultFrostEnabled) return true;
    if (cfg.uiFrostEnabled && cfg.uiFrostBlurRadius != meta.defaultFrostRadius) return true;
    return false;
}

void resetColorsToTheme(Config& cfg) {
    const UiColorTheme theme = static_cast<UiColorTheme>(std::clamp(cfg.uiColorTheme, 0, static_cast<int>(UiColorTheme::Count) - 1));
    uint32_t acc = 0, bg = 0;
    int menuA = 94, hudA = 86;
    themeDefaults(theme, acc, bg, menuA, hudA);
    cfg.uiCustomColors  = false;
    cfg.uiMenuAccentRgb = acc;
    cfg.uiMenuBgRgb     = bg;
    cfg.uiMenuAlpha     = menuA;
    cfg.uiHudAccentRgb  = acc;
    cfg.uiHudBgRgb      = bg;
    cfg.uiHudAlpha      = hudA;
}

void applyPresetToConfig(Config& cfg, int presetIdx, bool preserveCustomColors) {
    const int clamped = std::clamp(presetIdx, 0, static_cast<int>(UiPreset::Count) - 1);
    const PresetMeta& meta = getPresetMeta(clamped);
    cfg.uiPreset = clamped;
    resetBuilderOverrides(cfg);
    cfg.uiFrostEnabled = meta.defaultFrostEnabled;
    cfg.uiFrostBlurRadius = meta.defaultFrostRadius;
    if (!preserveCustomColors || !cfg.uiCustomColors) {
        cfg.uiColorTheme = static_cast<int>(meta.defaultTheme);
        resetColorsToTheme(cfg);
    }
}

void applyImGuiStyle(ImGuiStyle& dst, const ImGuiStyle& base, const ResolvedSurfaceStyle& surface, float scale) {
    dst = base;
    const ColorPalette& p = surface.palette;

    float rounding = surface.radius;
    if (surface.shape == CornerShape::Chamfer || surface.shape == CornerShape::Cyber) {
        rounding = 2.0f;
    } else if (surface.shape == CornerShape::Sharp) {
        rounding = 2.0f;
    } else if (surface.shape == CornerShape::Pill) {
        rounding = 16.0f;
    }

    dst.WindowRounding    = (surface.shape == CornerShape::Chamfer || surface.shape == CornerShape::Cyber) ? 0.0f : rounding;
    dst.ChildRounding     = (surface.cardStyle == CardStyle::Flat) ? 0.0f : (std::min)(rounding, 8.0f);
    dst.FrameRounding     = (surface.shape == CornerShape::Sharp || surface.shape == CornerShape::Chamfer) ? 2.0f : (std::min)(rounding, 6.0f);
    dst.GrabRounding      = dst.FrameRounding;
    dst.PopupRounding     = (std::min)(rounding, 8.0f);
    dst.ScrollbarRounding = 6.0f;
    dst.TabRounding       = dst.FrameRounding;
    dst.WindowBorderSize  = 0.0f; // Drawn explicitly via drawWindowBackdropAndChrome
    dst.FrameBorderSize   = 1.0f;
    dst.ChildBorderSize   = 0.0f;
    dst.ScrollbarSize     = 9.0f;
    float padX            = spacing::kMd;
    if (surface.shape == CornerShape::Chamfer || surface.shape == CornerShape::Cyber) {
        padX = (std::max)(padX, surface.chamferSize + spacing::k2Xs);
    }
    const float padY      = surface.isHud ? spacing::kSm : spacing::kMd;
    dst.WindowPadding     = ImVec2(padX, padY);
    dst.FramePadding      = ImVec2(spacing::kSm, spacing::kXs);
    dst.ItemSpacing       = ImVec2(spacing::kSm, surface.isHud ? spacing::kXs : spacing::kSm);

    ImVec4* c = dst.Colors;
    c[ImGuiCol_Text]                 = p.textPrimary;
    c[ImGuiCol_TextDisabled]         = p.textMuted;
    c[ImGuiCol_WindowBg]             = surface.isHud ? p.surfaceHud : p.surfaceBase;
    c[ImGuiCol_ChildBg]              = ImVec4(0, 0, 0, 0);
    c[ImGuiCol_PopupBg]              = p.surfaceTitlebar;
    c[ImGuiCol_Border]               = p.borderControl;
    c[ImGuiCol_BorderShadow]         = ImVec4(0, 0, 0, 0);
    c[ImGuiCol_FrameBg]              = p.surfaceRecessed;
    c[ImGuiCol_FrameBgHovered]       = p.surfaceHover;
    c[ImGuiCol_FrameBgActive]        = p.accentMuted;
    c[ImGuiCol_TitleBg]              = p.surfaceTitlebar;
    c[ImGuiCol_TitleBgActive]        = p.surfaceTitlebar;
    c[ImGuiCol_TitleBgCollapsed]     = p.surfaceTitlebar;
    c[ImGuiCol_MenuBarBg]            = p.surfaceTitlebar;
    c[ImGuiCol_ScrollbarBg]          = p.surfaceRecessed;
    c[ImGuiCol_ScrollbarGrab]        = p.borderStrong;
    c[ImGuiCol_ScrollbarGrabHovered] = p.textSecondary;
    c[ImGuiCol_ScrollbarGrabActive]  = p.accentPrimary;
    c[ImGuiCol_CheckMark]            = p.accentPrimary;
    c[ImGuiCol_SliderGrab]           = p.accentPrimary;
    c[ImGuiCol_SliderGrabActive]     = p.accentHover;
    c[ImGuiCol_Button]               = p.surfaceRecessed;
    c[ImGuiCol_ButtonHovered]        = p.surfaceHover;
    c[ImGuiCol_ButtonActive]         = p.accentMuted;
    c[ImGuiCol_Header]               = p.accentMuted;
    c[ImGuiCol_HeaderHovered]        = p.surfaceHover;
    c[ImGuiCol_HeaderActive]         = p.accentBorder;
    c[ImGuiCol_Separator]            = p.borderSubtle;
    c[ImGuiCol_SeparatorHovered]     = p.accentBorder;
    c[ImGuiCol_SeparatorActive]      = p.accentPrimary;
    c[ImGuiCol_ResizeGrip]           = p.borderSubtle;
    c[ImGuiCol_ResizeGripHovered]    = p.accentBorder;
    c[ImGuiCol_ResizeGripActive]     = p.accentPrimary;
    c[ImGuiCol_Tab]                  = p.surfaceRecessed;
    c[ImGuiCol_TabHovered]           = p.surfaceHover;
    c[ImGuiCol_TabSelected]          = p.accentMuted;
    c[ImGuiCol_NavCursor]            = p.accentPrimary;

    dst.ScaleAllSizes(scale);
    dst.FontScaleMain = scale;
}

ImFont* selectFont(const FontSet& fonts, UiFontKind kind) {
    switch (kind) {
    case UiFontKind::Sans:     return fonts.sans ? fonts.sans : fonts.proggy;
    case UiFontKind::Tactical: return fonts.tactical ? fonts.tactical : (fonts.sans ? fonts.sans : fonts.proggy);
    case UiFontKind::Mono:     return fonts.mono ? fonts.mono : fonts.proggy;
    case UiFontKind::Proggy:
    default:
        return fonts.proggy ? fonts.proggy : fonts.sans;
    }
}

int buildWindowPolygon(ImVec2 pMin, ImVec2 pMax, CornerShape shape, float radius, float chamferSize,
                       ImVec2* outPts, int maxPts) {
    if (!outPts || maxPts < 6) return 0;
    const float w = (std::max)(1.0f, pMax.x - pMin.x);
    const float h = (std::max)(1.0f, pMax.y - pMin.y);

    if (shape == CornerShape::Chamfer) {
        const float ch = (std::min)(chamferSize, (std::min)(w, h) * 0.45f);
        // 6-vertex polygon: top-left chamfer & bottom-right chamfer
        outPts[0] = ImVec2(pMin.x + ch, pMin.y);
        outPts[1] = ImVec2(pMax.x, pMin.y);
        outPts[2] = ImVec2(pMax.x, pMax.y - ch);
        outPts[3] = ImVec2(pMax.x - ch, pMax.y);
        outPts[4] = ImVec2(pMin.x, pMax.y);
        outPts[5] = ImVec2(pMin.x, pMin.y + ch);
        return 6;
    }

    if (shape == CornerShape::Cyber) {
        const float ch = (std::min)(chamferSize, (std::min)(w, h) * 0.45f);
        // 6-vertex polygon: top-right notch & bottom-left notch
        outPts[0] = ImVec2(pMin.x, pMin.y);
        outPts[1] = ImVec2(pMax.x - ch, pMin.y);
        outPts[2] = ImVec2(pMax.x, pMin.y + ch);
        outPts[3] = ImVec2(pMax.x, pMax.y);
        outPts[4] = ImVec2(pMin.x + ch, pMax.y);
        outPts[5] = ImVec2(pMin.x, pMax.y - ch);
        return 6;
    }

    const float r = (shape == CornerShape::Sharp)
        ? (std::min)(2.0f, (std::min)(w, h) * 0.25f)
        : (std::min)(radius, (std::min)(w, h) * 0.45f);
    if (r < 1.0f || maxPts < 36) {
        outPts[0] = ImVec2(pMin.x, pMin.y);
        outPts[1] = ImVec2(pMax.x, pMin.y);
        outPts[2] = ImVec2(pMax.x, pMax.y);
        outPts[3] = ImVec2(pMin.x, pMax.y);
        return 4;
    }

    constexpr int kArcSegs = 8;
    int idx = 0;
    constexpr float kPi = 3.14159265f;
    struct CornerArc { ImVec2 center; float a0; float a1; };
    const CornerArc arcs[4] = {
        { ImVec2(pMax.x - r, pMin.y + r), -0.5f * kPi, 0.0f },
        { ImVec2(pMax.x - r, pMax.y - r), 0.0f,        0.5f * kPi },
        { ImVec2(pMin.x + r, pMax.y - r), 0.5f * kPi,  kPi },
        { ImVec2(pMin.x + r, pMin.y + r), kPi,         1.5f * kPi },
    };
    for (int c = 0; c < 4; ++c) {
        for (int s = 0; s <= kArcSegs && idx < maxPts; ++s) {
            const float ang = arcs[c].a0 + (arcs[c].a1 - arcs[c].a0) * (static_cast<float>(s) / kArcSegs);
            outPts[idx++] = ImVec2(arcs[c].center.x + std::cos(ang) * r,
                                   arcs[c].center.y + std::sin(ang) * r);
        }
    }
    return idx;
}

void drawWindowBackdropAndChrome(ImDrawList* dl, ImVec2 pMin, ImVec2 pMax,
                                 const ResolvedSurfaceStyle& style, float scale,
                                 ImTextureID blurTex, ImVec2 displaySize) {
    if (!dl) return;
    const ColorPalette& pal = style.palette;
    const float w = pMax.x - pMin.x;
    const float h = pMax.y - pMin.y;
    if (w < 4.0f || h < 4.0f) return;

    ImVec2 pts[64]{};
    const int n = buildWindowPolygon(pMin, pMax, style.shape, style.radius * scale,
                                     style.chamferSize * scale, pts, 64);
    if (n < 3) return;

    // 1. Optional frosted glass blurred backdrop strictly clipped to the convex polygon
    if (blurTex != 0 && style.frostEnabled && style.frostRadius > 0 &&
        displaySize.x > 1.0f && displaySize.y > 1.0f) {
        dl->PushTexture(ImTextureRef(blurTex));
        const int idxCount = (n - 2) * 3;
        dl->PrimReserve(idxCount, n);
        const ImDrawIdx vtxBase = static_cast<ImDrawIdx>(dl->_VtxCurrentIdx);
        for (int i = 0; i < n; ++i) {
            const float u = std::clamp(pts[i].x / displaySize.x, 0.0f, 1.0f);
            const float v = std::clamp(pts[i].y / displaySize.y, 0.0f, 1.0f);
            dl->PrimWriteVtx(pts[i], ImVec2(u, v), IM_COL32_WHITE);
        }
        for (int i = 1; i + 1 < n; ++i) {
            dl->PrimWriteIdx(vtxBase);
            dl->PrimWriteIdx(static_cast<ImDrawIdx>(vtxBase + i));
            dl->PrimWriteIdx(static_cast<ImDrawIdx>(vtxBase + i + 1));
        }
        dl->PopTexture();
    }

    // 3. Translucent surface fill
    const ImVec4 bgCol = style.isHud ? pal.surfaceHud : pal.surfaceBase;
    dl->AddConvexPolyFilled(pts, n, ImGui::ColorConvertFloat4ToU32(bgCol));

    // 4. Optional subtle horizontal scanlines inside polygon bounds
    if (style.scanlines) {
        const float ch = (style.shape == CornerShape::Chamfer || style.shape == CornerShape::Cyber)
            ? style.chamferSize * scale : 0.0f;
        const float step = (std::max)(3.0f, 3.0f * scale);
        const ImU32 scanCol = ImGui::ColorConvertFloat4ToU32(pal.scanlineCol);
        dl->PushClipRect(pMin, pMax, true);
        for (float y = pMin.y + 1.0f; y < pMax.y - 1.0f; y += step) {
            float x0 = pMin.x + 1.0f;
            float x1 = pMax.x - 1.0f;
            if (ch > 0.5f) {
                if (style.shape == CornerShape::Chamfer) {
                    if (y < pMin.y + ch) x0 = (std::max)(x0, pMin.x + (pMin.y + ch - y));
                    if (y > pMax.y - ch) x1 = (std::min)(x1, pMax.x - (y - (pMax.y - ch)));
                } else {
                    if (y < pMin.y + ch) x1 = (std::min)(x1, pMax.x - (pMin.y + ch - y));
                    if (y > pMax.y - ch) x0 = (std::max)(x0, pMin.x + (y - (pMax.y - ch)));
                }
            }
            if (x1 > x0) {
                dl->AddLine(ImVec2(x0, y), ImVec2(x1, y), scanCol, 1.0f);
            }
        }
        dl->PopClipRect();
    }

    // 5. Border & accents
    if (style.border != BorderStyle::None) {
        const ImU32 borderCol = (style.border == BorderStyle::Accent || style.border == BorderStyle::Dashed)
            ? ImGui::ColorConvertFloat4ToU32(pal.accentBorder)
            : ImGui::ColorConvertFloat4ToU32(pal.borderStrong);

        if (style.border == BorderStyle::Dashed) {
            drawDashedPolyline(dl, pts, n, ImGui::ColorConvertFloat4ToU32(pal.accentPrimary),
                               1.2f * scale, 6.0f * scale, 4.0f * scale);
        } else {
            dl->AddPolyline(pts, n, borderCol, ImDrawFlags_Closed, 1.25f * scale);
            if (style.border == BorderStyle::Spine) {
                const float ch = (style.shape == CornerShape::Chamfer) ? style.chamferSize * scale : 0.0f;
                const float spineW = 6.0f * scale;
                dl->AddRectFilled(
                    ImVec2(pMin.x, pMin.y + ch),
                    ImVec2(pMin.x + spineW, pMax.y - (style.shape == CornerShape::Cyber ? style.chamferSize * scale : 0.0f)),
                    ImGui::ColorConvertFloat4ToU32(pal.accentPrimary),
                    0.0f);
            }
        }

        // Intact diagonal chamfer corner accent strokes
        if (style.shape == CornerShape::Chamfer || style.shape == CornerShape::Cyber) {
            const ImU32 diagCol = ImGui::ColorConvertFloat4ToU32(pal.accentPrimary);
            const float strokeW = 1.6f * scale;
            if (style.shape == CornerShape::Chamfer) {
                dl->AddLine(pts[5], pts[0], diagCol, strokeW);
                dl->AddLine(pts[2], pts[3], diagCol, strokeW);
            } else {
                dl->AddLine(pts[1], pts[2], diagCol, strokeW);
                dl->AddLine(pts[4], pts[5], diagCol, strokeW);
            }
        }
    }

    // Tactical RTSS HUD top accent stripe
    if (style.isHud && style.topAccentBarHud) {
        const float ch = (style.shape == CornerShape::Chamfer) ? style.chamferSize * scale : 0.0f;
        dl->AddLine(ImVec2(pMin.x + ch + 1.0f, pMin.y + 1.0f),
                    ImVec2(pMax.x - (style.shape == CornerShape::Cyber ? style.chamferSize * scale : 1.0f), pMin.y + 1.0f),
                    ImGui::ColorConvertFloat4ToU32(pal.accentPrimary),
                    2.2f * scale);
    }
}

bool toggleSwitch(const char* label, bool* v, bool useSwitch, const ResolvedSurfaceStyle& style, float scale) {
    if (!useSwitch) {
        return ImGui::Checkbox(label, v);
    }

    ImGuiWindow* window = ImGui::GetCurrentWindow();
    if (window->SkipItems) return false;

    const ColorPalette& pal = style.palette;
    const float w = 32.0f * scale;
    const float h = 18.0f * scale;
    const float innerGap = (std::max)(8.0f * scale, ImGui::GetStyle().ItemInnerSpacing.x);
    const ImVec2 labelSize = ImGui::CalcTextSize(label, nullptr, true);

    const float totalW = w + (labelSize.x > 0.0f ? (innerGap + labelSize.x) : 0.0f);
    const float rowH = (std::max)(h, labelSize.y);
    const ImVec2 pos = window->DC.CursorPos;
    const ImRect totalBb(pos, ImVec2(pos.x + totalW, pos.y + rowH));

    ImGui::ItemSize(totalBb);
    const ImGuiID id = window->GetID(label);
    if (!ImGui::ItemAdd(totalBb, id)) return false;

    bool hovered = false, held = false;
    const bool pressed = ImGui::ButtonBehavior(totalBb, id, &hovered, &held);
    if (pressed) {
        *v = !(*v);
        ImGui::MarkItemEdited(id);
    }

    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 swMin(pos.x, pos.y + (rowH - h) * 0.5f);
    const ImVec2 swMax(swMin.x + w, swMin.y + h);
    const float r = h * 0.5f;
    const ImU32 trackCol = *v
        ? ImGui::GetColorU32(hovered ? pal.accentHover : pal.accentPrimary)
        : ImGui::GetColorU32(hovered ? pal.surfaceHover : pal.surfaceRecessed);
    const ImU32 borderCol = *v
        ? ImGui::GetColorU32(pal.accentPrimary)
        : ImGui::GetColorU32(pal.borderStrong);

    dl->AddRectFilled(swMin, swMax, trackCol, r);
    dl->AddRect(swMin, swMax, borderCol, r, 0, 1.0f);

    const float knobR = (h - 6.0f * scale) * 0.5f;
    const float knobX = *v ? (swMax.x - r) : (swMin.x + r);
    const float knobY = swMin.y + r;
    const ImU32 knobCol = *v
        ? ImGui::GetColorU32(pal.textOnAccent)
        : ImGui::GetColorU32(pal.textSecondary);
    dl->AddCircleFilled(ImVec2(knobX, knobY), knobR, knobCol, 16);

    if (labelSize.x > 0.0f) {
        const float textY = pos.y + (rowH - labelSize.y) * 0.5f;
        const char* textEnd = ImGui::FindRenderedTextEnd(label);
        dl->AddText(ImVec2(swMax.x + innerGap, textY),
                    ImGui::GetColorU32(ImGuiCol_Text),
                    label, textEnd);
    }

    return pressed;
}

namespace {

template <typename T>
bool themedSliderScalar(const char* label, ImGuiDataType dataType, T* v, T vMin, T vMax,
                        const char* format, const ResolvedSurfaceStyle& style, float scale) {
    ImGuiWindow* window = ImGui::GetCurrentWindow();
    if (window->SkipItems) return false;

    ImGuiContext& g = *GImGui;
    const ImGuiStyle& imStyle = g.Style;
    const ImGuiID id = window->GetID(label);

    const char* effectiveFmt = (format && format[0]) ? format : (dataType == ImGuiDataType_Float ? "%.3f" : "%d");
    char valBuf[64]{};
    char minBuf[64]{};
    char maxBuf[64]{};
    std::snprintf(valBuf, sizeof(valBuf), effectiveFmt, *v);
    std::snprintf(minBuf, sizeof(minBuf), effectiveFmt, vMin);
    std::snprintf(maxBuf, sizeof(maxBuf), effectiveFmt, vMax);

    const float gap = spacing::kSm * scale;
    const float valTextW = ImGui::CalcTextSize(valBuf).x;
    const float valSlotW = (std::max)(44.0f * scale,
        (std::max)(valTextW, (std::max)(ImGui::CalcTextSize(minBuf).x, ImGui::CalcTextSize(maxBuf).x)) + spacing::kXs * scale);

    const char* labelEnd = ImGui::FindRenderedTextEnd(label);
    const ImVec2 labelSize = (labelEnd > label) ? ImGui::CalcTextSize(label, labelEnd) : ImVec2(0.0f, 0.0f);
    const float targetItemW = ImGui::CalcItemWidth();
    const float frameH = ImGui::GetFrameHeight();
    const float rightBlockW = valSlotW + (labelSize.x > 0.0f ? (gap + labelSize.x) : 0.0f);
    const float minTrackW = 72.0f * scale;
    float trackW = (std::max)(minTrackW, targetItemW - valSlotW - gap);
    const float availW = ImGui::GetContentRegionAvail().x;
    if (availW > 0.0f && trackW + gap + rightBlockW > availW) {
        trackW = (std::max)(minTrackW, availW - gap - rightBlockW);
    }

    const ImVec2 pos = window->DC.CursorPos;
    const ImRect frame_bb(pos, ImVec2(pos.x + trackW, pos.y + frameH));
    const ImRect total_bb(frame_bb.Min, ImVec2(frame_bb.Max.x + gap + rightBlockW, frame_bb.Max.y));

    ImGui::ItemSize(total_bb, imStyle.FramePadding.y);
    if (!ImGui::ItemAdd(total_bb, id, &frame_bb, ImGuiItemFlags_Inputable)) {
        return false;
    }

    const bool isDisabled = (g.CurrentItemFlags & ImGuiItemFlags_Disabled) != 0;
    const bool hovered = !isDisabled && ImGui::ItemHoverable(frame_bb, id, g.LastItemData.ItemFlags);
    bool tempInputActive = ImGui::TempInputIsActive(id);
    if (!tempInputActive) {
        const bool clicked = hovered && ImGui::IsMouseClicked(0, ImGuiInputFlags_None, id);
        const bool makeActive = (clicked || g.NavActivateId == id);
        if (makeActive && clicked) {
            ImGui::SetKeyOwner(ImGuiKey_MouseLeft, id);
        }
        if (makeActive && ((clicked && g.IO.KeyCtrl) || (g.NavActivateId == id && (g.NavActivateFlags & ImGuiActivateFlags_PreferInput)))) {
            tempInputActive = true;
        }
        if (makeActive) {
            std::memcpy(&g.ActiveIdValueOnActivation, v, sizeof(T));
        }
        if (makeActive && !tempInputActive) {
            ImGui::SetActiveID(id, window);
            ImGui::SetFocusID(id, window);
            ImGui::FocusWindow(window);
            g.ActiveIdUsingNavDirMask |= (1 << ImGuiDir_Left) | (1 << ImGuiDir_Right);
        }
    }

    ImDrawList* dl = window->DrawList;
    const float textY = frame_bb.Min.y + (frameH - ImGui::GetTextLineHeight()) * 0.5f;
    const ImU32 textCol = ImGui::GetColorU32(ImGuiCol_Text);
    const float rightX = frame_bb.Max.x + gap;

    if (tempInputActive) {
        if (labelSize.x > 0.0f) {
            dl->AddText(ImVec2(rightX + valSlotW + gap, textY), textCol, label, labelEnd);
        }
        return ImGui::TempInputScalar(frame_bb, id, label, dataType, v, effectiveFmt, nullptr, nullptr);
    }

    ImRect grab_bb;
    const bool changed = ImGui::SliderBehavior(frame_bb, id, dataType, v, &vMin, &vMax, effectiveFmt, ImGuiSliderFlags_None, &grab_bb);
    if (changed) {
        ImGui::MarkItemEdited(id);
        std::snprintf(valBuf, sizeof(valBuf), effectiveFmt, *v);
    }

    const bool isActive = !isDisabled && (g.ActiveId == id);
    const ImU32 frameCol = ImGui::GetColorU32(isActive ? ImGuiCol_FrameBgActive : (hovered ? ImGuiCol_FrameBgHovered : ImGuiCol_FrameBg));
    ImGui::RenderNavCursor(frame_bb, id);
    ImGui::RenderFrame(frame_bb.Min, frame_bb.Max, frameCol, false, imStyle.FrameRounding);

    if (grab_bb.Max.x > grab_bb.Min.x) {
        const float fillRightX = std::clamp((grab_bb.Min.x + grab_bb.Max.x) * 0.5f, frame_bb.Min.x + 1.0f, frame_bb.Max.x - 1.0f);
        if (fillRightX > frame_bb.Min.x + 1.5f) {
            const ColorPalette& pal = style.palette;
            const ImVec4 fillBase = isDisabled ? pal.textMuted : pal.accentPrimary;
            const float fillAlpha = isDisabled ? 0.24f : (isActive ? 0.46f : (hovered ? 0.38f : 0.32f));
            const ImVec4 fillVec(fillBase.x, fillBase.y, fillBase.z, fillAlpha);
            const float innerRound = (std::max)(0.0f, imStyle.FrameRounding - 1.0f);
            dl->AddRectFilled(
                ImVec2(frame_bb.Min.x + 1.0f, frame_bb.Min.y + 1.0f),
                ImVec2(fillRightX, frame_bb.Max.y - 1.0f),
                ImGui::GetColorU32(fillVec),
                innerRound,
                ImDrawFlags_RoundCornersLeft);
        }
    }

    ImGui::RenderFrameBorder(frame_bb.Min, frame_bb.Max, imStyle.FrameRounding);

    if (grab_bb.Max.x > grab_bb.Min.x) {
        dl->AddRectFilled(
            grab_bb.Min,
            grab_bb.Max,
            ImGui::GetColorU32(isActive ? ImGuiCol_SliderGrabActive : ImGuiCol_SliderGrab),
            imStyle.GrabRounding);
    }

    const float updatedValW = changed ? ImGui::CalcTextSize(valBuf).x : valTextW;
    dl->AddText(ImVec2(rightX + (std::max)(0.0f, valSlotW - updatedValW), textY), textCol, valBuf);
    if (labelSize.x > 0.0f) {
        dl->AddText(ImVec2(rightX + valSlotW + gap, textY), textCol, label, labelEnd);
    }

    return changed;
}

} // namespace

bool sliderFloat(const char* label, float* v, float vMin, float vMax, const char* format,
                 const ResolvedSurfaceStyle& style, float scale) {
    return themedSliderScalar<float>(label, ImGuiDataType_Float, v, vMin, vMax, format, style, scale);
}

bool sliderInt(const char* label, int* v, int vMin, int vMax, const char* format,
               const ResolvedSurfaceStyle& style, float scale) {
    return themedSliderScalar<int>(label, ImGuiDataType_S32, v, vMin, vMax, format, style, scale);
}

bool beginCard(const char* id, const char* title, const ResolvedSurfaceStyle& style, float scale,
               const char* rightBadge, ImVec4 badgeColor, const char* indexPrefix) {
    const ColorPalette& pal = style.palette;
    const float padX = (style.cardStyle == CardStyle::Flat) ? spacing::k2Xs * scale : spacing::kMd * scale;
    const float padY = (style.cardStyle == CardStyle::Flat) ? spacing::kXs * scale : spacing::kSm * scale;

    ImGui::PushID(id);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(padX, padY));
    const ImGuiChildFlags cflags = ImGuiChildFlags_AutoResizeY | ImGuiChildFlags_AlwaysUseWindowPadding;
    const bool open = ImGui::BeginChild("##card", ImVec2(0.0f, 0.0f), cflags,
                                        ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoScrollbar);
    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->ChannelsSplit(2);
    dl->ChannelsSetCurrent(1);

    if (open && title && title[0]) {
        if (indexPrefix && indexPrefix[0]) {
            ImGui::TextColored(pal.accentPrimary, "%s", indexPrefix);
            ImGui::SameLine(0.0f, 6.0f * scale);
        }
        char upperBuf[128]{};
        if (style.uppercaseHeaders) {
            toUpperAscii(title, upperBuf, sizeof(upperBuf));
        }
        const char* displayTitle = style.uppercaseHeaders ? upperBuf : title;
        ImGui::PushStyleColor(ImGuiCol_Text, pal.textSecondary);
        ImGui::TextUnformatted(displayTitle);
        ImGui::PopStyleColor();

        if (rightBadge && rightBadge[0]) {
            const float badgeW = ImGui::CalcTextSize(rightBadge).x;
            const float avail = ImGui::GetContentRegionAvail().x;
            if (avail > badgeW + 8.0f * scale) {
                ImGui::SameLine();
                ImGui::SetCursorPosX(ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x - badgeW);
            }
            const ImVec4 bCol = (badgeColor.w > 0.0f) ? badgeColor : pal.textSecondary;
            ImGui::TextColored(bCol, "%s", rightBadge);
        }

        const ImVec2 sepMin = ImVec2(ImGui::GetWindowPos().x + padX, ImGui::GetCursorScreenPos().y + 1.0f);
        const ImVec2 sepMax = ImVec2(ImGui::GetWindowPos().x + ImGui::GetWindowWidth() - padX, sepMin.y);
        dl->AddLine(sepMin, sepMax, ImGui::ColorConvertFloat4ToU32(pal.borderSubtle), 1.0f);
        ImGui::Dummy(ImVec2(0.0f, 4.0f * scale));
    }

    return open;
}

void endCard(const ResolvedSurfaceStyle& style, float scale) {
    const ColorPalette& pal = style.palette;
    const float padY = (style.cardStyle == CardStyle::Flat) ? spacing::kXs * scale : spacing::kSm * scale;
    ImGuiWindow* win = ImGui::GetCurrentWindow();
    const ImVec2 pMin = win->Pos;
    const float exactMaxY = (std::max)(pMin.y + padY * 2.0f, win->DC.CursorMaxPos.y + padY);
    const ImVec2 pMax(pMin.x + win->Size.x, exactMaxY);

    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->ChannelsSetCurrent(0);

    const float rounding = (style.cardStyle == CardStyle::Elevated)
        ? (std::min)(6.0f * scale, style.radius * scale)
        : ((style.cardStyle == CardStyle::AccentBar) ? 2.0f * scale : 0.0f);

    if (style.cardStyle == CardStyle::Elevated) {
        dl->AddRectFilled(pMin, pMax, ImGui::ColorConvertFloat4ToU32(pal.surfaceRaised), rounding);
        dl->AddRect(pMin, pMax, ImGui::ColorConvertFloat4ToU32(pal.borderSubtle), rounding, 0, 1.0f);
    } else if (style.cardStyle == CardStyle::AccentBar) {
        dl->AddRectFilled(pMin, pMax, ImGui::ColorConvertFloat4ToU32(pal.cardAccentFill), rounding);
        dl->AddRect(pMin, pMax, ImGui::ColorConvertFloat4ToU32(pal.borderSubtle), rounding, 0, 1.0f);
        dl->AddRectFilled(pMin, ImVec2(pMin.x + 2.5f * scale, pMax.y),
                          ImGui::ColorConvertFloat4ToU32(pal.accentPrimary), 0.0f);
    } else if (style.cardStyle == CardStyle::Wireframe) {
        dl->AddRect(pMin, pMax, ImGui::ColorConvertFloat4ToU32(pal.borderStrong), 0.0f, 0, 1.0f);
    } else {
        // Flat: bottom hairline divider only
        dl->AddLine(ImVec2(pMin.x, pMax.y - 1.0f), ImVec2(pMax.x, pMax.y - 1.0f),
                    ImGui::ColorConvertFloat4ToU32(pal.borderSubtle), 1.0f);
    }

    dl->ChannelsMerge();
    ImGui::EndChild();
    ImGui::PopStyleVar(); // WindowPadding
    ImGui::PopID();
    ImGui::Spacing();
}

void drawStatusStrip(const char* title, const char* subtitle, const char* rightMeta,
                     ImVec4 statusCol, const ResolvedSurfaceStyle& style, float scale) {
    const ColorPalette& pal = style.palette;
    const float padY = 7.0f * scale;
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(10.0f * scale, padY));
    if (ImGui::BeginChild("##status_strip", ImVec2(0.0f, 0.0f),
                          ImGuiChildFlags_AutoResizeY | ImGuiChildFlags_AlwaysUseWindowPadding,
                          ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoScrollbar)) {
        ImDrawList* dl = ImGui::GetWindowDrawList();
        dl->ChannelsSplit(2);
        dl->ChannelsSetCurrent(1);

        ImGui::TextColored(statusCol, "%s", title ? title : "");
        if (rightMeta && rightMeta[0]) {
            const float rw = ImGui::CalcTextSize(rightMeta).x;
            if (ImGui::GetContentRegionAvail().x > rw + 8.0f * scale) {
                ImGui::SameLine();
                ImGui::SetCursorPosX(ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x - rw);
            }
            ImGui::TextColored(pal.textMuted, "%s", rightMeta);
        }
        if (subtitle && subtitle[0]) {
            ImGui::TextColored(pal.textSecondary, "%s", subtitle);
        }

        ImGuiWindow* win = ImGui::GetCurrentWindow();
        const ImVec2 pMin = win->Pos;
        const ImVec2 pMax(pMin.x + win->Size.x, (std::max)(pMin.y + padY * 2.0f, win->DC.CursorMaxPos.y + padY));
        dl->ChannelsSetCurrent(0);
        const float r = 4.0f * scale;
        dl->AddRectFilled(pMin, pMax, ImGui::ColorConvertFloat4ToU32(pal.surfaceRecessed), r);
        dl->AddRect(pMin, pMax, ImGui::ColorConvertFloat4ToU32(pal.borderSubtle), r, 0, 1.0f);
        dl->AddRectFilled(pMin, ImVec2(pMin.x + 3.0f * scale, pMax.y),
                          ImGui::ColorConvertFloat4ToU32(statusCol), 0.0f);
        dl->ChannelsMerge();
    }
    ImGui::EndChild();
    ImGui::PopStyleVar();
    ImGui::Spacing();
}

void drawBentoTile(const char* label, const char* value, ImVec4 valueColor,
                   const ResolvedSurfaceStyle& style, float scale, float width) {
    const ColorPalette& pal = style.palette;
    const float padY = 7.0f * scale;
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(9.0f * scale, padY));
    if (ImGui::BeginChild(label, ImVec2(width, 0.0f),
                          ImGuiChildFlags_AutoResizeY | ImGuiChildFlags_AlwaysUseWindowPadding,
                          ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoScrollbar)) {
        ImDrawList* dl = ImGui::GetWindowDrawList();
        dl->ChannelsSplit(2);
        dl->ChannelsSetCurrent(1);

        char upperBuf[64]{};
        toUpperAscii(label, upperBuf, sizeof(upperBuf));
        ImGui::TextColored(pal.textMuted, "%s", upperBuf);
        ImGui::TextColored(valueColor, "%s", value ? value : "");

        ImGuiWindow* win = ImGui::GetCurrentWindow();
        const ImVec2 pMin = win->Pos;
        const ImVec2 pMax(pMin.x + win->Size.x, (std::max)(pMin.y + padY * 2.0f, win->DC.CursorMaxPos.y + padY));
        dl->ChannelsSetCurrent(0);
        const float r = 6.0f * scale;
        dl->AddRectFilled(pMin, pMax, ImGui::ColorConvertFloat4ToU32(pal.surfaceRecessed), r);
        dl->AddRect(pMin, pMax, ImGui::ColorConvertFloat4ToU32(pal.borderSubtle), r, 0, 1.0f);
        dl->ChannelsMerge();
    }
    ImGui::EndChild();
    ImGui::PopStyleVar();
}

void drawLoadBar(float fraction01, ImU32 fillCol, const ResolvedSurfaceStyle& style, float scale, float width) {
    const float availW = ImGui::GetContentRegionAvail().x;
    const float barW = (width > 0.0f) ? width : ((availW > 20.0f) ? availW : 120.0f * scale);
    const float barH = (std::max)(2.5f, 3.0f * scale);
    const ImVec2 pMin = ImGui::GetCursorScreenPos();
    const ImVec2 pMax(pMin.x + barW, pMin.y + barH);
    ImGui::Dummy(ImVec2(barW, barH));

    ImDrawList* dl = ImGui::GetWindowDrawList();
    const float r = (style.shape == CornerShape::Sharp || style.shape == CornerShape::Chamfer) ? 0.0f : 2.0f * scale;
    dl->AddRectFilled(pMin, pMax, ImGui::ColorConvertFloat4ToU32(style.palette.trackBg), r);
    if (barH >= 4.0f) {
        dl->AddRect(pMin, pMax, ImGui::ColorConvertFloat4ToU32(style.palette.borderSubtle), r, 0, 1.0f);
    }
    const float clamped = std::clamp(fraction01, 0.0f, 1.0f);
    if (clamped > 0.005f) {
        dl->AddRectFilled(pMin, ImVec2(pMin.x + barW * clamped, pMax.y), fillCol, r);
    }
}

bool drawPosGrid(Config& cfg, const ResolvedSurfaceStyle& style, float scale) {
    static const char* const s_posTooltips[8] = {
        "Top-Left", "Top", "Top-Right",
        "Left",            "Right",
        "Bottom-Left", "Bottom", "Bottom-Right"
    };
    static const char* const s_buttonIds[8] = {
        "##hud_pos_tl", "##hud_pos_t", "##hud_pos_tr",
        "##hud_pos_l",                 "##hud_pos_r",
        "##hud_pos_bl", "##hud_pos_b", "##hud_pos_br"
    };
    static const int s_gridToIndex[3][3] = {
        { 0, 1, 2 },
        { 3, -1, 4 },
        { 5, 6, 7 }
    };

    const ColorPalette& pal = style.palette;
    const bool isDragged = (cfg.perfOverlayPosX >= 0.0f && cfg.perfOverlayPosY >= 0.0f);
    const float btnW = std::floor(24.0f * scale);
    const float btnH = std::floor(20.0f * scale);
    const ImVec2 cellSize(btnW, btnH);
    const float spacing = std::floor(3.0f * scale);

    bool changed = false;
    ImGui::BeginGroup();
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(spacing, spacing));
    for (int row = 0; row < 3; ++row) {
        for (int col = 0; col < 3; ++col) {
            if (col > 0) ImGui::SameLine();
            const int idx = s_gridToIndex[row][col];
            if (idx < 0) {
                ImGui::Dummy(cellSize);
                continue;
            }
            const bool selected = (!isDragged && cfg.perfOverlayCorner == idx);
            if (selected) {
                ImGui::PushStyleColor(ImGuiCol_Button, pal.accentPrimary);
                ImGui::PushStyleColor(ImGuiCol_ButtonHovered, pal.accentHover);
                ImGui::PushStyleColor(ImGuiCol_ButtonActive, pal.accentPrimary);
            } else {
                ImGui::PushStyleColor(ImGuiCol_Button, pal.surfaceRecessed);
                ImGui::PushStyleColor(ImGuiCol_ButtonHovered, pal.surfaceHover);
                ImGui::PushStyleColor(ImGuiCol_ButtonActive, pal.accentMuted);
            }
            if (ImGui::Button(s_buttonIds[idx], cellSize)) {
                cfg.perfOverlayCorner = idx;
                cfg.perfOverlayPosX = -1.0f;
                cfg.perfOverlayPosY = -1.0f;
                changed = true;
            }
            {
                const ImVec2 cMin = ImGui::GetItemRectMin();
                const ImVec2 cMax = ImGui::GetItemRectMax();
                const float ax = (col == 0) ? 0.28f : ((col == 1) ? 0.50f : 0.72f);
                const float ay = (row == 0) ? 0.28f : ((row == 1) ? 0.50f : 0.72f);
                const ImVec2 dotPos(cMin.x + (cMax.x - cMin.x) * ax, cMin.y + (cMax.y - cMin.y) * ay);
                const ImU32 dotCol = ImGui::ColorConvertFloat4ToU32(selected ? pal.textOnAccent : pal.textMuted);
                ImGui::GetWindowDrawList()->AddCircleFilled(dotPos, (std::max)(1.5f, 2.0f * scale), dotCol, 8);
            }
            if (ImGui::IsItemHovered()) {
                ImGui::SetTooltip("%s", s_posTooltips[idx]);
            }
            ImGui::PopStyleColor(3);
        }
    }
    ImGui::PopStyleVar();
    ImGui::EndGroup();

    ImGui::SameLine(0.0f, 12.0f * scale);
    ImGui::BeginGroup();
    const int c = std::clamp(cfg.perfOverlayCorner, 0, 7);
    if (isDragged) {
        ImGui::TextUnformatted("HUD Position:");
        ImGui::SameLine();
        ImGui::TextColored(pal.accentPrimary, "Custom (Dragged)");
    } else {
        ImGui::TextUnformatted("HUD Position:");
        ImGui::SameLine();
        ImGui::TextColored(pal.accentPrimary, "%s", s_posTooltips[c]);
    }
    ImGui::TextColored(pal.textMuted, "Controls EDPE Performance HUD anchor.");
    if (isDragged) {
        if (ImGui::SmallButton("Reset HUD Pos")) {
            cfg.perfOverlayPosX = -1.0f;
            cfg.perfOverlayPosY = -1.0f;
            cfg.perfOverlayCorner = getPresetMeta(cfg.uiPreset).defaultHudCorner;
            changed = true;
        }
    }
    ImGui::EndGroup();

    return changed;
}

bool drawAccentSwatches(const char* idPrefix, uint32_t& rgbTarget, const ResolvedSurfaceStyle& style, float scale) {
    struct Swatch { uint32_t rgb; const char* name; };
    static constexpr Swatch kSwatches[7] = {
        { 0x38BDF8u, "Cyan" },
        { 0xFF8C24u, "ED Amber" },
        { 0x4ADE80u, "Emerald" },
        { 0xF87171u, "Crimson" },
        { 0xA78BFAu, "Violet" },
        { 0xFACC15u, "Gold" },
        { 0xE6EDF3u, "Monochrome" },
    };

    bool changed = false;
    const float sz = std::floor(18.0f * scale);
    const float sp = std::floor(6.0f * scale);
    ImGui::PushID(idPrefix);
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(sp, sp));
    for (int i = 0; i < 7; ++i) {
        if (i > 0) ImGui::SameLine();
        const uint32_t rgb = kSwatches[i].rgb;
        const bool active = (rgbTarget == rgb);
        ImGui::PushID(i);
        const ImVec2 pos = ImGui::GetCursorScreenPos();
        if (ImGui::InvisibleButton("##sw", ImVec2(sz, sz))) {
            rgbTarget = rgb;
            changed = true;
        }
        const bool hov = ImGui::IsItemHovered();
        if (hov) {
            ImGui::SetTooltip("%s (#%06X)", kSwatches[i].name, rgb);
        }
        ImDrawList* dl = ImGui::GetWindowDrawList();
        const ImVec2 center(pos.x + sz * 0.5f, pos.y + sz * 0.5f);
        const float rad = sz * 0.46f;
        dl->AddCircleFilled(center, rad, ImGui::ColorConvertFloat4ToU32(rgbToImVec4(rgb)), 16);
        const ImU32 ringCol = (active || hov)
            ? ImGui::ColorConvertFloat4ToU32(style.palette.swatchRingActive)
            : ImGui::ColorConvertFloat4ToU32(style.palette.borderStrong);
        dl->AddCircle(center, rad, ringCol, 16, active ? 2.0f : 1.2f);
        ImGui::PopID();
    }
    ImGui::PopStyleVar();
    ImGui::PopID();
    return changed;
}

bool drawSegmented(const char* idPrefix, const char* const* labels, int count, int& selectedIdx,
                   const ResolvedSurfaceStyle& style, float scale, float totalWidth) {
    if (!labels || count <= 0) return false;
    const ColorPalette& pal = style.palette;
    const float availW = (totalWidth > 0.0f) ? totalWidth : ImGui::GetContentRegionAvail().x;
    const float gap = 3.0f * scale;
    const float btnW = (std::max)(24.0f, (availW - gap * static_cast<float>(count - 1)) / static_cast<float>(count));
    const float btnH = 24.0f * scale;

    bool changed = false;
    ImGui::PushID(idPrefix);
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(gap, gap));
    for (int i = 0; i < count; ++i) {
        if (i > 0) ImGui::SameLine();
        const bool active = (selectedIdx == i);
        if (active) {
            ImGui::PushStyleColor(ImGuiCol_Button, pal.accentPrimary);
            ImGui::PushStyleColor(ImGuiCol_ButtonHovered, pal.accentHover);
            ImGui::PushStyleColor(ImGuiCol_ButtonActive, pal.accentPrimary);
            ImGui::PushStyleColor(ImGuiCol_Text, pal.textOnAccent);
        } else {
            ImGui::PushStyleColor(ImGuiCol_Button, pal.surfaceRecessed);
            ImGui::PushStyleColor(ImGuiCol_ButtonHovered, pal.surfaceHover);
            ImGui::PushStyleColor(ImGuiCol_ButtonActive, pal.accentMuted);
            ImGui::PushStyleColor(ImGuiCol_Text, pal.textSecondary);
        }
        if (ImGui::Button(labels[i], ImVec2(btnW, btnH))) {
            if (selectedIdx != i) {
                selectedIdx = i;
                changed = true;
            }
        }
        ImGui::PopStyleColor(4);
    }
    ImGui::PopStyleVar();
    ImGui::PopID();
    return changed;
}

int drawPresetTiles(const char* idPrefix, const PresetTileItem* items, int count, int selectedIdx,
                    const ResolvedSurfaceStyle& style, float scale, float totalWidth) {
    if (!items || count <= 0) return -1;
    const ColorPalette& pal = style.palette;
    const float availW = (totalWidth > 0.0f) ? totalWidth : ImGui::GetContentRegionAvail().x;
    const float gap = 4.0f * scale;
    const float tileW = (std::max)(36.0f * scale, (availW - gap * static_cast<float>(count - 1)) / static_cast<float>(count));
    const float tileH = 38.0f * scale;
    const float alphaMul = ImGui::GetStyle().Alpha;

    auto mulAlpha = [alphaMul](ImVec4 c) -> ImU32 {
        c.w *= alphaMul;
        return ImGui::ColorConvertFloat4ToU32(c);
    };

    ImDrawList* dl = ImGui::GetWindowDrawList();
    ImFont* font = ImGui::GetFont();
    const float baseFontSize = ImGui::GetFontSize();
    const float topFontSize = baseFontSize * 0.94f;
    const float subFontSize = baseFontSize * 0.82f;
    const float lineGap = 2.0f * scale;

    int clicked = -1;
    ImGui::PushID(idPrefix);
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(gap, gap));
    for (int i = 0; i < count; ++i) {
        if (i > 0) ImGui::SameLine();
        ImGui::PushID(i);
        const bool selected = (selectedIdx == i);
        const bool pressed = ImGui::InvisibleButton("##tile", ImVec2(tileW, tileH));
        const bool hovered = ImGui::IsItemHovered();
        const bool held = ImGui::IsItemActive();
        const ImVec2 pMin = ImGui::GetItemRectMin();
        const ImVec2 pMax = ImGui::GetItemRectMax();

        ImVec4 bgVec = selected
            ? (hovered ? pal.accentHover : pal.accentPrimary)
            : (held ? pal.accentMuted : (hovered ? pal.surfaceHover : pal.surfaceRecessed));
        ImVec4 borderVec = selected
            ? pal.accentPrimary
            : (hovered ? pal.accentBorder : pal.borderSubtle);
        const ImU32 bgCol = mulAlpha(bgVec);
        const ImU32 borderCol = mulAlpha(borderVec);
        const float borderThick = selected ? 1.5f : 1.0f;

        if (style.shape == CornerShape::Chamfer) {
            ImVec2 pts[8]{};
            const int ptCount = buildWindowPolygon(pMin, pMax, CornerShape::Chamfer, 0.0f, 5.0f * scale, pts, 8);
            if (ptCount >= 3) {
                dl->AddConvexPolyFilled(pts, ptCount, bgCol);
                dl->AddPolyline(pts, ptCount, borderCol, ImDrawFlags_Closed, borderThick);
            }
        } else if (style.shape == CornerShape::Sharp) {
            dl->AddRectFilled(pMin, pMax, bgCol, 0.0f);
            dl->AddRect(pMin, pMax, borderCol, 0.0f, 0, borderThick);
        } else {
            const float r = (std::min)(style.radius * scale, 6.0f * scale);
            dl->AddRectFilled(pMin, pMax, bgCol, r);
            dl->AddRect(pMin, pMax, borderCol, r, 0, borderThick);
        }

        const char* topTxt = (tileW < 84.0f * scale && items[i].compactTitle && items[i].compactTitle[0])
            ? items[i].compactTitle
            : (items[i].title ? items[i].title : "");
        const char* subTxt = items[i].subtitle ? items[i].subtitle : "";
        const bool hasSub = (subTxt[0] != '\0');

        ImVec4 topColVec = selected ? pal.textOnAccent : pal.textPrimary;
        ImVec4 subColVec = selected ? pal.textOnAccent : pal.textMuted;
        if (selected) subColVec.w *= 0.85f;

        const ImVec2 topSz = font->CalcTextSizeA(topFontSize, 4096.0f, 0.0f, topTxt);
        if (hasSub) {
            const ImVec2 subSz = font->CalcTextSizeA(subFontSize, 4096.0f, 0.0f, subTxt);
            const float totalH = topSz.y + lineGap + subSz.y;
            const float y0 = pMin.y + (tileH - totalH) * 0.5f;
            dl->AddText(font, topFontSize,
                        ImVec2(pMin.x + (tileW - topSz.x) * 0.5f, y0),
                        mulAlpha(topColVec), topTxt);
            dl->AddText(font, subFontSize,
                        ImVec2(pMin.x + (tileW - subSz.x) * 0.5f, y0 + topSz.y + lineGap),
                        mulAlpha(subColVec), subTxt);
        } else {
            dl->AddText(font, topFontSize,
                        ImVec2(pMin.x + (tileW - topSz.x) * 0.5f, pMin.y + (tileH - topSz.y) * 0.5f),
                        mulAlpha(topColVec), topTxt);
        }

        if (items[i].tooltip && items[i].tooltip[0] &&
            ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
            ImGui::SetTooltip("%s", items[i].tooltip);
        }
        if (pressed) clicked = i;
        ImGui::PopID();
    }
    ImGui::PopStyleVar();
    ImGui::PopID();
    return clicked;
}

void drawNavIcon(ImDrawList* dl, int tabId, ImVec2 center, float size, ImU32 col) {
    if (!dl || size <= 1.0f) return;
    const float r = size * 0.5f;
    const float thick = (std::max)(1.2f, size * 0.11f);
    constexpr float kPi = 3.14159265f;

    switch (tabId) {
    case 0: { // Upscaling & FPS: diamond-in-diamond
        const ImVec2 outer[4] = {
            ImVec2(center.x,     center.y - r),
            ImVec2(center.x + r, center.y),
            ImVec2(center.x,     center.y + r),
            ImVec2(center.x - r, center.y),
        };
        dl->AddPolyline(outer, 4, col, ImDrawFlags_Closed, thick);
        const float ir = r * 0.45f;
        const ImVec2 inner[4] = {
            ImVec2(center.x,      center.y - ir),
            ImVec2(center.x + ir, center.y),
            ImVec2(center.x,      center.y + ir),
            ImVec2(center.x - ir, center.y),
        };
        dl->AddConvexPolyFilled(inner, 4, col);
        break;
    }
    case 1: { // HUD & Visuals: framed square
        const float o = r * 0.82f;
        const float i = r * 0.38f;
        dl->AddRect(ImVec2(center.x - o, center.y - o), ImVec2(center.x + o, center.y + o),
                    col, size * 0.12f, 0, thick);
        dl->AddRectFilled(ImVec2(center.x - i, center.y - i), ImVec2(center.x + i, center.y + i), col);
        break;
    }
    case 2: { // Appearance: half-filled circle
        const float rad = r * 0.84f;
        dl->AddCircle(center, rad, col, 20, thick);
        dl->PathClear();
        dl->PathArcTo(center, rad, 0.5f * kPi, 1.5f * kPi, 12);
        dl->PathFillConvex(col);
        break;
    }
    case 3: { // Tuning: reticle
        dl->AddCircle(center, r * 0.56f, col, 16, thick);
        const float t0 = r * 0.32f;
        const float t1 = r * 0.96f;
        dl->AddLine(ImVec2(center.x, center.y - t1), ImVec2(center.x, center.y - t0), col, thick);
        dl->AddLine(ImVec2(center.x, center.y + t0), ImVec2(center.x, center.y + t1), col, thick);
        dl->AddLine(ImVec2(center.x - t1, center.y), ImVec2(center.x - t0, center.y), col, thick);
        dl->AddLine(ImVec2(center.x + t0, center.y), ImVec2(center.x + t1, center.y), col, thick);
        dl->AddCircleFilled(center, r * 0.15f, col, 8);
        break;
    }
    case 5: { // Neural Rendering: 3-node neural triad
        const ImVec2 top(center.x, center.y - r * 0.78f);
        const ImVec2 bl(center.x - r * 0.72f, center.y + r * 0.56f);
        const ImVec2 br(center.x + r * 0.72f, center.y + r * 0.56f);
        dl->AddLine(top, bl, col, thick);
        dl->AddLine(top, br, col, thick);
        dl->AddLine(bl, br, col, thick);
        const float nr = r * 0.28f;
        dl->AddCircleFilled(top, nr, col, 12);
        dl->AddCircleFilled(bl, nr, col, 12);
        dl->AddCircleFilled(br, nr, col, 12);
        break;
    }
    case 4: // Debug: looped square (command glyph)
    default: {
        const float d = r * 0.54f;
        const float lr = r * 0.28f;
        dl->AddCircle(ImVec2(center.x - d, center.y - d), lr, col, 12, thick);
        dl->AddCircle(ImVec2(center.x + d, center.y - d), lr, col, 12, thick);
        dl->AddCircle(ImVec2(center.x - d, center.y + d), lr, col, 12, thick);
        dl->AddCircle(ImVec2(center.x + d, center.y + d), lr, col, 12, thick);
        const float inner = d - lr;
        const float span = d + lr;
        dl->AddLine(ImVec2(center.x - inner, center.y - span), ImVec2(center.x - inner, center.y + span), col, thick);
        dl->AddLine(ImVec2(center.x + inner, center.y - span), ImVec2(center.x + inner, center.y + span), col, thick);
        dl->AddLine(ImVec2(center.x - span, center.y - inner), ImVec2(center.x + span, center.y - inner), col, thick);
        dl->AddLine(ImVec2(center.x - span, center.y + inner), ImVec2(center.x + span, center.y + inner), col, thick);
        break;
    }
    }
}

void drawTextShadowed(ImDrawList* dl, ImFont* font, float fontSize, ImVec2 pos, ImU32 col,
                      const char* text, bool shadow, ImU32 shadowCol) {
    if (!dl || !text) return;
    if (shadow) {
        dl->AddText(font, fontSize, ImVec2(pos.x + 1.0f, pos.y + 1.0f), shadowCol, text);
    }
    dl->AddText(font, fontSize, pos, col, text);
}

} // namespace edpe::ui_theme
