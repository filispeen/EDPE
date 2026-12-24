#include <imgui.h>
#include <imgui_internal.h>
#include "config.h"
#include "ui_theme.h"

#include <cassert>
#include <cmath>
#include <cstdio>
#include <algorithm>

namespace {

void testPresetsAndContrast() {
    using namespace edpe;
    using namespace edpe::ui_theme;

    // 1. WCAG contrast checks
    assert(wcagRelativeLuminance(0x000000u) < 0.001f);
    assert(wcagRelativeLuminance(0xFFFFFFu) > 0.999f);
    const ImVec4 onCyan = contrastTextForAccent(0x38BDF8u);
    assert(onCyan.x < 0.1f && onCyan.y < 0.1f && onCyan.z < 0.15f);
    const ImVec4 onAmber = contrastTextForAccent(0xFF8C24u);
    assert(onAmber.x < 0.1f && onAmber.y < 0.1f && onAmber.z < 0.15f);
    const ImVec4 onGold = contrastTextForAccent(0xFACC15u);
    assert(onGold.x < 0.1f && onGold.y < 0.1f && onGold.z < 0.15f);
    const ImVec4 onNavy = contrastTextForAccent(0x1E3A8Au);
    assert(onNavy.x > 0.95f && onNavy.y > 0.95f && onNavy.z > 0.95f);
    const ImVec4 onBlack = contrastTextForAccent(0x000000u);
    assert(onBlack.x > 0.95f && onBlack.y > 0.95f && onBlack.z > 0.95f);

    // 2. Preset 0: SiG Hybrid (Holo Rail + Pill)
    Config cfg{};
    applyPresetToConfig(cfg, 0, false);
    auto app0 = resolveAppearance(cfg);
    assert(app0.menu.preset == UiPreset::SiGHybrid);
    assert(app0.menu.theme == UiColorTheme::Amber);
    assert(app0.menu.menuLayout == MenuLayout::Sidebar);
    assert(app0.menu.shape == CornerShape::Chamfer);
    assert(app0.menu.frostEnabled && app0.menu.frostRadius == 20);
    assert(app0.hud.hudLayout == HudLayout::Pill);
    assert(app0.hud.shape == CornerShape::Chamfer);
    assert(!app0.hud.modHeader && !app0.hud.modFt && app0.hud.modGraph && !app0.hud.modSpecs);

    // 3. Preset 1: Minimal Glass
    applyPresetToConfig(cfg, 1, false);
    auto app1 = resolveAppearance(cfg);
    assert(app1.menu.preset == UiPreset::MinimalGlass);
    assert(app1.menu.theme == UiColorTheme::Slate);
    assert(app1.menu.menuLayout == MenuLayout::TopTabs);
    assert(app1.menu.pillSegmentedTabs);
    assert(app1.menu.shape == CornerShape::Rounded);
    assert(app1.menu.useSwitches);
    assert(app1.hud.hudLayout == HudLayout::Vertical);

    // 4. Preset 2: Cockpit Hologram
    applyPresetToConfig(cfg, 2, false);
    auto app2 = resolveAppearance(cfg);
    assert(app2.menu.preset == UiPreset::CockpitHolo);
    assert(app2.menu.shape == CornerShape::Chamfer);
    assert(app2.menu.scanlines && app2.menu.uppercaseHeaders);
    assert(app2.hud.modMeters);

    // 5. Preset 3: Tactical RTSS
    applyPresetToConfig(cfg, 3, false);
    auto app3 = resolveAppearance(cfg);
    assert(app3.menu.preset == UiPreset::TacticalRtss);
    assert(app3.menu.shape == CornerShape::Sharp);
    assert(app3.menu.font == UiFontKind::Mono);
    assert(app3.hud.topAccentBarHud && app3.hud.modMeters);

    // 6. Preset 4: Sidebar Rail + Bar HUD + position/size preservation across preset switches
    cfg.perfOverlayCorner = 3;
    cfg.perfOverlayPosX = 123.0f;
    cfg.perfOverlayPosY = 456.0f;
    cfg.menuPosX = 210.0f;
    cfg.menuPosY = 140.0f;
    cfg.menuWidth = 580.0f;
    cfg.menuHeight = 510.0f;
    applyPresetToConfig(cfg, 4, false);
    auto app4 = resolveAppearance(cfg);
    assert(app4.menu.preset == UiPreset::SidebarBarHud);
    assert(app4.menu.menuLayout == MenuLayout::Sidebar);
    assert(app4.hud.hudLayout == HudLayout::BarBottom);
    assert(cfg.perfOverlayCorner == 3);
    assert(cfg.perfOverlayPosX == 123.0f && cfg.perfOverlayPosY == 456.0f);
    assert(cfg.menuPosX == 210.0f && cfg.menuPosY == 140.0f);
    assert(cfg.menuWidth == 580.0f && cfg.menuHeight == 510.0f);

    // Preset names formatted as "<num>. <Name>"
    assert(std::string(getPresetMeta(0).name) == "1. SiG Hybrid");
    assert(std::string(getPresetMeta(1).name) == "2. Minimal Glass");
    assert(std::string(getPresetMeta(2).name) == "3. Cockpit Hologram");
    assert(std::string(getPresetMeta(3).name) == "4. Tactical RTSS");
    assert(std::string(getPresetMeta(4).name) == "5. Sidebar Rail + Bar HUD");

    // 7. Frost toggle off + low-alpha text shadow
    cfg.uiFrostEnabled = false;
    cfg.uiCustomColors = true;
    cfg.uiColorMode = 1;
    cfg.uiHudAlpha = 35;
    auto appCustom = resolveAppearance(cfg);
    assert(!appCustom.menu.frostEnabled && appCustom.menu.frostRadius == 0);
    assert(!appCustom.hud.frostEnabled && appCustom.hud.frostRadius == 0);
    assert(appCustom.hud.lowAlphaTextShadow);

    // 8. Polygon geometry bounds
    const ImVec2 pMin(100.0f, 80.0f);
    const ImVec2 pMax(700.0f, 520.0f);
    for (int s = 0; s < static_cast<int>(CornerShape::Count); ++s) {
        ImVec2 pts[64]{};
        const int n = buildWindowPolygon(pMin, pMax, static_cast<CornerShape>(s), 14.0f, 14.0f, pts, 64);
        if (s == static_cast<int>(CornerShape::Chamfer) || s == static_cast<int>(CornerShape::Cyber)) {
            assert(n == 6);
        } else if (s == static_cast<int>(CornerShape::Rounded) || s == static_cast<int>(CornerShape::Pill)) {
            assert(n == 36);
        } else {
            assert(n >= 4);
        }
        for (int i = 0; i < n; ++i) {
            assert(pts[i].x >= pMin.x - 0.01f && pts[i].x <= pMax.x + 0.01f);
            assert(pts[i].y >= pMin.y - 0.01f && pts[i].y <= pMax.y + 0.01f);
        }
    }
}

void testHeadlessThemedRender() {
    using namespace edpe;
    using namespace edpe::ui_theme;

    ImGuiContext* ctx = ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.DisplaySize = ImVec2(2560.0f, 1440.0f);
    io.IniFilename = nullptr;
    io.FontDefault = io.Fonts->AddFontDefaultVector();
    unsigned char* pixels = nullptr;
    int w = 0, h = 0;
    io.Fonts->GetTexDataAsRGBA32(&pixels, &w, &h);
    const ImGuiStyle baseStyle = ImGui::GetStyle();

    Config cfg{};
    for (int p = 0; p < static_cast<int>(UiPreset::Count); ++p) {
        applyPresetToConfig(cfg, p, false);
        const auto app = resolveAppearance(cfg);
        applyImGuiStyle(ImGui::GetStyle(), baseStyle, app.menu, 1.0f);

        ImGui::NewFrame();
        ImGui::SetNextWindowSize(ImVec2(app.menu.defaultMenuWidth, app.menu.defaultMenuHeight), ImGuiCond_Always);
        if (ImGui::Begin("EDPE Theme Test", nullptr, ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoBackground)) {
            ImDrawList* dl = ImGui::GetWindowDrawList();
            dl->ChannelsSplit(2);
            dl->ChannelsSetCurrent(1);

            drawStatusStrip("NVIDIA DLAA Active", "Scene 2560x1440 -> Output 2560x1440", "DLSS v310",
                            app.menu.palette.statusGood, app.menu, 1.0f);
            if (beginCard("c1", "Upscaler & Image Quality", app.menu, 1.0f)) {
                bool sw = true;
                toggleSwitch("Preserve Native UI", &sw, app.menu.useSwitches, app.menu, 1.0f);
                float fVal = 0.50f;
                int iVal = 14;
                sliderFloat("Test Float", &fVal, 0.0f, 1.0f, "%.2f", app.menu, 1.0f);
                sliderInt("Test Int", &iVal, 0, 28, "%d px", app.menu, 1.0f);
                drawPosGrid(cfg, app.menu, 1.0f);
                uint32_t acc = cfg.uiMenuAccentRgb;
                drawAccentSwatches("sw", acc, app.menu, 1.0f);
            }
            endCard(app.menu, 1.0f);

            const ImVec2 pos = ImGui::GetWindowPos();
            const ImVec2 sz = ImGui::GetWindowSize();
            drawNavIcon(dl, p, ImVec2(pos.x + 20.0f, pos.y + 20.0f), 13.0f, IM_COL32_WHITE);
            dl->ChannelsSetCurrent(0);
            drawWindowBackdropAndChrome(dl, pos, ImVec2(pos.x + sz.x, pos.y + sz.y), app.menu, 1.0f, 0, io.DisplaySize);
            dl->ChannelsMerge();
        }
        ImGui::End();
        ImGui::Render();
    }

    ImGui::DestroyContext(ctx);
}

void testStage1TokensAndWcag() {
    using namespace edpe;
    using namespace edpe::ui_theme;

    // 1. All 3 themes meet WCAG contrast requirements for text, controls, and load bar tracks.
    for (int t = 0; t < static_cast<int>(UiColorTheme::Count); ++t) {
        Config cfg{};
        applyPresetToConfig(cfg, 0, false);
        cfg.uiColorTheme = t;
        resetColorsToTheme(cfg);
        const auto app = resolveAppearance(cfg);
        const ColorPalette& p = app.hud.palette;

        assert(wcagContrastRatio(p.borderControl, p.surfaceRaised) >= 3.0f);
        assert(wcagContrastRatio(p.borderStrong, p.surfaceRaised) >= 3.0f);
        assert(wcagContrastRatio(p.trackBg, p.surfaceHud) >= 3.0f);
        assert(wcagContrastRatio(p.textMuted, p.surfaceHover) >= 4.5f);
        assert(wcagContrastRatio(p.textPrimary, p.surfaceBase) >= 7.0f);

        // Alpha-composite surfaceHud over a bright white star (#FFFFFF)
        const float ha = p.surfaceHud.w;
        const ImVec4 hudOverStar(
            p.surfaceHud.x * ha + (1.0f - ha),
            p.surfaceHud.y * ha + (1.0f - ha),
            p.surfaceHud.z * ha + (1.0f - ha),
            1.0f);
        assert(wcagContrastRatio(p.textMuted, hudOverStar) >= 4.5f);
    }

    // 2. Custom light background flips textPrimary to dark ink with >= 7:1 contrast.
    {
        Config cfg{};
        applyPresetToConfig(cfg, 0, false);
        cfg.uiCustomColors = true;
        cfg.uiMenuBgRgb = 0xE8EDF2u;
        cfg.uiMenuAlpha = 96;
        const auto app = resolveAppearance(cfg);
        assert(app.menu.palette.textPrimary.x < 0.2f);
        assert(wcagContrastRatio(app.menu.palette.textPrimary, app.menu.palette.surfaceBase) >= 7.0f);
    }

    // 3. Semantic HUD chrome tokens & user border override.
    {
        Config cfg{};
        applyPresetToConfig(cfg, static_cast<int>(UiPreset::MinimalGlass), false);
        auto appMin = resolveAppearance(cfg);
        assert(!appMin.hud.hudHeaderDivider);
        assert(!appMin.hud.hudGraphBorder);

        cfg.uiHudBorder = 1; // Accent Glow override
        appMin = resolveAppearance(cfg);
        assert(appMin.hud.hudGraphBorder);

        for (UiPreset pr : { UiPreset::SiGHybrid, UiPreset::CockpitHolo, UiPreset::TacticalRtss, UiPreset::SidebarBarHud }) {
            applyPresetToConfig(cfg, static_cast<int>(pr), false);
            const auto appPr = resolveAppearance(cfg);
            assert(appPr.hud.hudHeaderDivider);
            assert(appPr.hud.hudGraphBorder);
        }
    }

    // 4. lowAlphaTextShadow activates for both menu and hud when alphaPct < 60, false at 86.
    {
        Config cfg{};
        applyPresetToConfig(cfg, 0, false);
        cfg.uiCustomColors = true;
        cfg.uiColorMode = 1;
        cfg.uiMenuAlpha = 50;
        cfg.uiHudAlpha = 50;
        auto appLow = resolveAppearance(cfg);
        assert(appLow.menu.lowAlphaTextShadow);
        assert(appLow.hud.lowAlphaTextShadow);

        cfg.uiMenuAlpha = 86;
        cfg.uiHudAlpha = 86;
        auto appHigh = resolveAppearance(cfg);
        assert(!appHigh.menu.lowAlphaTextShadow);
        assert(!appHigh.hud.lowAlphaTextShadow);
    }

    // 5. applyImGuiStyle for Chamfer / Cyber ensures WindowPadding.x >= chamferSize * scale.
    {
        ImGuiStyle baseStyle{};
        ImGuiStyle dstStyle{};
        Config cfg{};
        applyPresetToConfig(cfg, static_cast<int>(UiPreset::CockpitHolo), false);
        const auto appHolo = resolveAppearance(cfg);
        const float scale = 1.25f;
        applyImGuiStyle(dstStyle, baseStyle, appHolo.menu, scale);
        assert(dstStyle.WindowPadding.x >= appHolo.menu.chamferSize * scale);

        cfg.uiMenuShape = static_cast<int>(CornerShape::Cyber);
        const auto appCyber = resolveAppearance(cfg);
        applyImGuiStyle(dstStyle, baseStyle, appCyber.menu, scale);
        assert(dstStyle.WindowPadding.x >= appCyber.menu.chamferSize * scale);
    }

    // 6. hasBuilderOverrides reflects preset vs customized builder overrides.
    {
        Config cfg{};
        for (int p = 0; p < static_cast<int>(UiPreset::Count); ++p) {
            applyPresetToConfig(cfg, p, false);
            assert(!hasBuilderOverrides(cfg));
        }
        applyPresetToConfig(cfg, 0, false);
        cfg.uiMenuLayout = 2;
        assert(hasBuilderOverrides(cfg));
        resetBuilderOverrides(cfg);
        assert(!hasBuilderOverrides(cfg));
        cfg.uiFrostBlurRadius = getPresetMeta(0).defaultFrostRadius + 2;
        assert(hasBuilderOverrides(cfg));
    }
}

} // namespace

void testRenderScalePresetTiles() {
    using namespace edpe;
    using namespace edpe::ui_theme;

    ImGuiContext* ctx = ImGui::CreateContext();
    assert(ctx != nullptr);
    ImGuiIO& io = ImGui::GetIO();
    io.DisplaySize = ImVec2(1280.0f, 720.0f);
    unsigned char* pixels = nullptr;
    int texW = 0, texH = 0;
    io.Fonts->GetTexDataAsRGBA32(&pixels, &texW, &texH);

    static const PresetTileItem kTiles[5] = {
        { "DLAA", "DLAA", "100%", "DLAA (100%)" },
        { "Quality", "Qual", "67%", "Quality (67%)" },
        { "Balanced", "Bal", "58%", "Balanced (58%)" },
        { "Performance", "Perf", "50%", "Performance (50%)" },
        { "Ultra Perf", "Ultra", "33%", "Ultra Performance (33%)" },
    };

    const CornerShape shapes[3] = { CornerShape::Rounded, CornerShape::Sharp, CornerShape::Chamfer };
    const float widths[2] = { 600.0f, 340.0f };
    const int selectedValues[2] = { 1, -1 };

    Config cfg{};
    ResolvedAppearance app = resolveAppearance(cfg);
    for (CornerShape shape : shapes) {
        app.menu.shape = shape;
        for (float w : widths) {
            for (int sel : selectedValues) {
                io.DeltaTime = 1.0f / 60.0f;
                ImGui::NewFrame();
                ImGui::SetNextWindowPos(ImVec2(10.0f, 10.0f));
                ImGui::SetNextWindowSize(ImVec2(w + 32.0f, 180.0f));
                ImGui::Begin("PresetTilesTest");
                const int clicked = drawPresetTiles("rs_test", kTiles, 5, sel, app.menu, 1.0f, w);
                assert(clicked == -1);
                ImGui::End();
                ImGui::Render();
            }
        }
    }

    ImGui::DestroyContext(ctx);
}

int main() {
    testPresetsAndContrast();
    testHeadlessThemedRender();
    testStage1TokensAndWcag();

    ImGuiContext* ctx = ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.DisplaySize = ImVec2(2560.0f, 1440.0f);
    io.IniFilename = nullptr;

    ImFont* font = io.Fonts->AddFontDefaultVector();
    io.FontDefault = font;

    unsigned char* pixels;
    int w, h;
    io.Fonts->GetTexDataAsRGBA32(&pixels, &w, &h);

    const float uiScale = 1.0f;
    const ImVec2 display = io.DisplaySize;
    const float defW = (std::min)(540.0f * uiScale, display.x > 0.0f ? display.x - 40.0f : 540.0f);
    const float maxH = (display.y > 100.0f) ? (display.y - 40.0f) : 1080.0f;

    bool header1Open = true;
    bool header2Open = false;

    for (int frame = 0; frame < 15; ++frame) {
        ImGui::NewFrame();

        ImGui::SetNextWindowSizeConstraints(ImVec2(300.0f * uiScale, 80.0f), ImVec2(display.x > 0.0f ? display.x : 3840.0f, maxH));
        ImGui::SetNextWindowSize(ImVec2(defW, 0.0f), ImGuiCond_Always);

        bool window_open = true;
        ImGui::Begin("EDPE | Elite Dangerous Performance Enhanced", &window_open, ImGuiWindowFlags_AlwaysAutoResize);

        ImGui::Text("Version: dev");
        if (ImGui::CollapsingHeader("Header 1", header1Open ? ImGuiTreeNodeFlags_DefaultOpen : 0)) {
            ImGui::Checkbox("Option 1", &header1Open);
            ImGui::Button("Button 1");
        }
        if (header2Open) {
            for (int i = 0; i < 30; ++i) {
                ImGui::Text("Diagnostic line %d", i);
            }
        }

        ImGui::Spacing();
        ImGui::Separator();

        // Dynamic keybinds with token-level wrapping (including long modifier combinations)
        edpe::KeybindSet customBinds;
        assert(customBinds.set(edpe::KeybindAction::ToggleMenu, edpe::Keybind{ 0x2Du, static_cast<uint8_t>(edpe::KeyMod::Ctrl | edpe::KeyMod::Alt) })); // Ctrl+Alt+Insert
        assert(customBinds.set(edpe::KeybindAction::TogglePerfHud, edpe::Keybind{ 0x22u, static_cast<uint8_t>(edpe::KeyMod::Ctrl | edpe::KeyMod::Shift) })); // Ctrl+Shift+PageDown
        assert(customBinds.set(edpe::KeybindAction::OpenUpdatePage, edpe::Keybind{})); // None (omitted)
        assert(customBinds.set(edpe::KeybindAction::ToggleJitterRecord, edpe::Keybind{ 0x78u, edpe::KeyMod::None })); // F9
        assert(customBinds.set(edpe::KeybindAction::JumpTrapManualDump, edpe::Keybind{ 0x78u, static_cast<uint8_t>(edpe::KeyMod::Ctrl | edpe::KeyMod::Shift) })); // Ctrl+Shift+F9

        std::vector<std::string> binds;
        auto pushBind = [&](edpe::KeybindAction act, const char* desc) {
            const auto b = customBinds.get(act);
            if (b.isBound()) binds.push_back(edpe::formatKeybind(b) + ": " + desc);
        };
        pushBind(edpe::KeybindAction::ToggleMenu, "menu");
        pushBind(edpe::KeybindAction::TogglePerfHud, "perf HUD");
        pushBind(edpe::KeybindAction::OpenUpdatePage, "update");
        pushBind(edpe::KeybindAction::ToggleJitterRecord, "record jitter");
        pushBind(edpe::KeybindAction::JumpTrapManualDump, "jump trap");
        assert(binds.size() == 4);
        assert(binds[0] == "Ctrl+Alt+Insert: menu");
        assert(binds[3] == "Ctrl+Shift+F9: jump trap");

        const float sepWidth = ImGui::CalcTextSize(" | ").x;
        const float windowRight = ImGui::GetWindowPos().x + ImGui::GetWindowContentRegionMax().x;

        for (size_t i = 0; i < binds.size(); ++i) {
            const float itemWidth = ImGui::CalcTextSize(binds[i].c_str()).x;
            if (i > 0) {
                const float lastRight = ImGui::GetItemRectMax().x;
                const float remaining = windowRight - lastRight;

                if (remaining >= (sepWidth + itemWidth)) {
                    ImGui::SameLine(0.0f, 0.0f);
                    ImGui::TextDisabled(" | ");
                    ImGui::SameLine(0.0f, 0.0f);
                }
            }
            ImGui::TextUnformatted(binds[i].c_str());
            if (frame >= 2) {
                assert(ImGui::GetItemRectMax().x <= windowRight + 1.0f);
            }
        }

        ImGui::TextDisabled("(Settings auto-saved)");

        ImGui::End();
        ImGui::Render();

        if (frame == 3) {
            ImGuiWindow* win = ImGui::FindWindowByName("EDPE | Elite Dangerous Performance Enhanced");
            assert(win != nullptr);
            assert(win->Size.x == defW);
            assert(win->Size.y < 300.0f);
            header2Open = true;
        } else if (frame == 7) {
            ImGuiWindow* win = ImGui::FindWindowByName("EDPE | Elite Dangerous Performance Enhanced");
            assert(win != nullptr);
            assert(win->Size.x == defW);
            assert(win->Size.y > 500.0f);
            header2Open = false;
        } else if (frame == 11) {
            ImGuiWindow* win = ImGui::FindWindowByName("EDPE | Elite Dangerous Performance Enhanced");
            assert(win != nullptr);
            assert(win->Size.x == defW);
            assert(win->Size.y < 300.0f);
        }
    }

    ImGui::DestroyContext(ctx);
    testRenderScalePresetTiles();
    printf("Exact EDPE Menu auto-size, theme presets, contrast, polygon, preset tiles, and keybind wrapping tests passed!\n");
    return 0;
}
