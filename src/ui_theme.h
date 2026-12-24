#pragma once

#include <imgui.h>
#include <cstdint>

namespace edpe {
class Config;
}

namespace edpe::ui_theme {

namespace spacing {
inline constexpr float k2Xs = 2.0f;
inline constexpr float kXs  = 4.0f;
inline constexpr float kSm  = 8.0f;
inline constexpr float kMd  = 12.0f;
inline constexpr float kLg  = 16.0f;
inline constexpr float kXl  = 24.0f;
} // namespace spacing

enum class UiPreset : int {
    SiGHybrid = 0,     // 26/26: Holo Rail + Pill (ED Orange default)
    MinimalGlass = 1,  // 04/26: Borderless frosted glass + toggle switches
    CockpitHolo = 2,   // 03/26: Diegetic 45-deg chamfered corners + scanlines
    TacticalRtss = 3,  // 05/26: High-density monospace + 2px edges + tall graph
    SidebarBarHud = 4, // 02/26: Wide studio sidebar + bottom horizontal bar HUD
    Count = 5
};

enum class UiColorTheme : int {
    Slate = 0,
    Amber = 1,
    HighContrast = 2,
    Count = 3
};

enum class MenuLayout : int {
    TopTabs = 0,
    Sidebar = 1,
    Drawer = 2,
    Bento = 3,
    BottomDeck = 4,
    MfdBottom = 5,
    Count = 6
};

enum class HudLayout : int {
    Vertical = 0,
    Pill = 1,
    BarBottom = 2,
    Split2Col = 3,
    Micro = 4,
    Count = 5
};

enum class CornerShape : int {
    Rounded = 0,
    Chamfer = 1,
    Cyber = 2,
    Sharp = 3,
    Pill = 4,
    Count = 5
};

enum class BorderStyle : int {
    Subtle = 0,
    Accent = 1,
    Spine = 2,
    Dashed = 3,
    None = 4,
    Count = 5
};

enum class UiFontKind : int {
    Sans = 0,
    Proggy = 1,
    Tactical = 2,
    Mono = 3,
    Count = 4
};

enum class CardStyle : int {
    Elevated = 0,
    AccentBar = 1,
    Flat = 2,
    Wireframe = 3,
    Count = 4
};

struct PresetMeta {
    UiPreset id;
    const char* name;
    const char* shortLabel;
    const char* description;
    UiColorTheme defaultTheme;
    int defaultHudCorner; // 0..7 matching Config::perfOverlayCorner
    float defaultMenuWidth;
    float defaultMenuHeight;
    float defaultGraphHeight;
    float defaultHudFpsScale;
    bool uppercaseHeaders;
    bool pillSegmentedTabs;
    bool topAccentBarHud;
    bool hudHeaderDivider;
    bool hudGraphBorder;

    MenuLayout menuLayout;
    CornerShape menuShape;
    float menuRadius;
    BorderStyle menuBorder;
    UiFontKind menuFont;
    CardStyle cardStyle;
    bool menuScanlines;
    bool useSwitches;

    HudLayout hudLayout;
    CornerShape hudShape;
    float hudRadius;
    BorderStyle hudBorder;
    UiFontKind hudFont;
    bool hudScanlines;
    bool hudModHeader;
    bool hudModFt;
    bool hudModGraph;
    bool hudModSpecs;
    bool hudModMeters;

    bool defaultFrostEnabled;
    int defaultFrostRadius;
};

struct ColorPalette {
    ImVec4 surfaceBase;
    ImVec4 surfaceHud;
    ImVec4 surfaceRaised;
    ImVec4 surfaceRecessed;
    ImVec4 surfaceHover;
    ImVec4 surfaceTitlebar;
    ImVec4 borderSubtle;
    ImVec4 borderControl;
    ImVec4 borderStrong;
    ImVec4 trackBg;
    ImVec4 cardAccentFill;
    ImVec4 scanlineCol;
    ImVec4 textShadow;
    ImVec4 swatchRingActive;
    ImVec4 textPrimary;
    ImVec4 textSecondary;
    ImVec4 textMuted;
    ImVec4 textOnAccent;
    ImVec4 accentPrimary;
    ImVec4 accentHover;
    ImVec4 accentMuted;
    ImVec4 accentBorder;
    ImVec4 statusGood;
    ImVec4 statusGoodBg;
    ImVec4 statusWarn;
    ImVec4 statusWarnBg;
    ImVec4 statusCrit;
    ImVec4 statusCritBg;
    ImVec4 chartTotal;
    ImVec4 chartGame;
    ImVec4 chartUpscaler;
    ImVec4 chartGrid;
    ImVec4 chartFillTop;
    ImVec4 chartFillBottom;
};

struct ResolvedSurfaceStyle {
    bool isHud = false;
    UiPreset preset = UiPreset::SiGHybrid;
    UiColorTheme theme = UiColorTheme::Amber;

    MenuLayout menuLayout = MenuLayout::Sidebar;
    bool menuFixed = false;
    bool menuRightSide = false;
    float defaultMenuWidth = 635.0f;
    float defaultMenuHeight = 490.0f;
    bool pillSegmentedTabs = false;

    HudLayout hudLayout = HudLayout::Pill;
    int defaultHudCorner = 2;
    float defaultGraphHeight = 46.0f;
    float hudFpsScale = 1.65f;
    bool topAccentBarHud = false;
    bool hudHeaderDivider = true;
    bool hudGraphBorder = true;

    CornerShape shape = CornerShape::Chamfer;
    float radius = 8.0f;
    float chamferSize = 14.0f;
    BorderStyle border = BorderStyle::Accent;
    UiFontKind font = UiFontKind::Tactical;
    CardStyle cardStyle = CardStyle::AccentBar;
    bool scanlines = true;
    bool useSwitches = true;
    bool uppercaseHeaders = true;

    bool frostEnabled = true;
    int frostRadius = 20;
    int alphaPct = 94;
    bool lowAlphaTextShadow = false;

    // HUD visible block toggles
    bool modHeader = true;
    bool modFt = true;
    bool modGraph = true;
    bool modSpecs = true;
    bool modMeters = false;

    ColorPalette palette{};
};

struct ResolvedAppearance {
    ResolvedSurfaceStyle menu;
    ResolvedSurfaceStyle hud;
};

struct FontSet {
    ImFont* sans = nullptr;
    ImFont* proggy = nullptr;
    ImFont* tactical = nullptr;
    ImFont* mono = nullptr;
};

const PresetMeta& getPresetMeta(int presetIdx);
const PresetMeta& getPresetMeta(UiPreset preset);

// WCAG 2.1 relative luminance in [0, 1] for sRGB 0..255 channels (threshold 0.17913).
float wcagRelativeLuminance(uint32_t rgb);
float wcagContrastRatio(const ImVec4& fg, const ImVec4& bg);
ImVec4 contrastTextForAccent(uint32_t accentRgb);
ImVec4 rgbToImVec4(uint32_t rgb, float alpha = 1.0f);
uint32_t imVec4ToRgb(const ImVec4& c);
void themeDefaults(UiColorTheme theme, uint32_t& outAccentRgb, uint32_t& outBgRgb, int& outMenuAlpha, int& outHudAlpha);

ResolvedAppearance resolveAppearance(const Config& cfg);
void applyPresetToConfig(Config& cfg, int presetIdx, bool preserveCustomColors = true);
void resetBuilderOverrides(Config& cfg);
bool hasBuilderOverrides(const Config& cfg);
void resetColorsToTheme(Config& cfg);

void applyImGuiStyle(ImGuiStyle& dst, const ImGuiStyle& base, const ResolvedSurfaceStyle& surface, float scale);
ImFont* selectFont(const FontSet& fonts, UiFontKind kind);

// Generates a convex polygon inside [pMin, pMax]. Returns vertex count (<= maxPts).
int buildWindowPolygon(ImVec2 pMin, ImVec2 pMax, CornerShape shape, float radius, float chamferSize,
                       ImVec2* outPts, int maxPts);

// Draws optional textured frosted blur (strictly clipped to the convex polygon),
// translucent surface fill, optional scanlines, and border / chamfer diagonal strokes.
void drawWindowBackdropAndChrome(ImDrawList* dl, ImVec2 pMin, ImVec2 pMax,
                                 const ResolvedSurfaceStyle& style, float scale,
                                 ImTextureID blurTex, ImVec2 displaySize);
void drawNavIcon(ImDrawList* dl, int tabId, ImVec2 center, float size, ImU32 col);

// Reusable themed UI widgets
bool toggleSwitch(const char* label, bool* v, bool useSwitch, const ResolvedSurfaceStyle& style, float scale);
bool sliderFloat(const char* label, float* v, float vMin, float vMax, const char* format,
                 const ResolvedSurfaceStyle& style, float scale);
bool sliderInt(const char* label, int* v, int vMin, int vMax, const char* format,
               const ResolvedSurfaceStyle& style, float scale);
bool beginCard(const char* id, const char* title, const ResolvedSurfaceStyle& style, float scale,
               const char* rightBadge = nullptr, ImVec4 badgeColor = ImVec4(0, 0, 0, 0),
               const char* indexPrefix = nullptr);
void endCard(const ResolvedSurfaceStyle& style, float scale);
void drawStatusStrip(const char* title, const char* subtitle, const char* rightMeta,
                     ImVec4 statusCol, const ResolvedSurfaceStyle& style, float scale);
void drawBentoTile(const char* label, const char* value, ImVec4 valueColor,
                   const ResolvedSurfaceStyle& style, float scale, float width = 0.0f);
void drawLoadBar(float fraction01, ImU32 fillCol, const ResolvedSurfaceStyle& style, float scale, float width = 0.0f);
bool drawPosGrid(Config& cfg, const ResolvedSurfaceStyle& style, float scale);
bool drawAccentSwatches(const char* idPrefix, uint32_t& rgbTarget, const ResolvedSurfaceStyle& style, float scale);
struct PresetTileItem {
    const char* title = nullptr;        // Full label (e.g. "Quality", "Performance")
    const char* compactTitle = nullptr; // Narrow fallback when tileW < 84*scale (e.g. "Qual", "Perf")
    const char* subtitle = nullptr;     // Secondary ratio label (e.g. "67%", "50%")
    const char* tooltip = nullptr;      // Optional hover tooltip (shown even when disabled)
};

// Renders a full-width row of 2-line themed preset tiles adapted to CornerShape & ColorPalette.
// selectedIdx in [0, count) highlights that tile; -1 leaves all tiles unselected (e.g. Custom).
// Returns the clicked tile index, or -1 if none was clicked.
int drawPresetTiles(const char* idPrefix, const PresetTileItem* items, int count, int selectedIdx,
                    const ResolvedSurfaceStyle& style, float scale, float totalWidth = 0.0f);
bool drawSegmented(const char* idPrefix, const char* const* labels, int count, int& selectedIdx,
                   const ResolvedSurfaceStyle& style, float scale, float totalWidth = 0.0f);
void drawTextShadowed(ImDrawList* dl, ImFont* font, float fontSize, ImVec2 pos, ImU32 col,
                      const char* text, bool shadow, ImU32 shadowCol = IM_COL32(0, 0, 0, 235));

} // namespace edpe::ui_theme
