#include "keybinds.h"

#include <cstdio>
#include <cstdlib>
#include <string>

#define CHECK(...)                                                                       \
    do {                                                                                 \
        if (!(__VA_ARGS__)) {                                                            \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #__VA_ARGS__);  \
            std::exit(1);                                                                \
        }                                                                                \
    } while (0)

namespace {

using namespace edpe;

constexpr uint32_t kVkBack   = 0x08u;
constexpr uint32_t kVkShift  = 0x10u;
constexpr uint32_t kVkCtrl   = 0x11u;
constexpr uint32_t kVkEscape = 0x1Bu;
constexpr uint32_t kVkHome   = 0x24u;
constexpr uint32_t kVkInsert = 0x2Du;
constexpr uint32_t kVkDelete = 0x2Eu;
constexpr uint32_t kVkF1     = 0x70u;
constexpr uint32_t kVkF5     = 0x74u;
constexpr uint32_t kVkF6     = 0x75u;
constexpr uint32_t kVkF7     = 0x76u;
constexpr uint32_t kVkF9     = 0x78u;

void testDefaultDispatchAndIsolation() {
    KeybindSet binds;
    KeybindInputController ctrl;

    // Menu closed: unrelated keys are not consumed (forwarded to game).
    {
        const auto r = ctrl.handleKeyDown(binds, false, false, 'A', KeyMod::None, false, false);
        CHECK(!r.consumed && !r.triggeredAction.has_value());
        CHECK(!ctrl.handleKeyUp('A'));
    }

    // Default F5 toggles menu; repeat is consumed without re-triggering; KEYUP swallowed.
    {
        const auto r1 = ctrl.handleKeyDown(binds, false, false, kVkF5, KeyMod::None, false, false);
        CHECK(r1.consumed && r1.triggeredAction == KeybindAction::ToggleMenu);

        const auto rRep = ctrl.handleKeyDown(binds, true, false, kVkF5, KeyMod::None, true, false);
        CHECK(rRep.consumed && !rRep.triggeredAction.has_value());

        CHECK(ctrl.handleKeyUp(kVkF5));
        // Second spurious KEYUP is not swallowed.
        CHECK(!ctrl.handleKeyUp(kVkF5));
    }

    // OpenUpdatePage (F1): ignored when popup is hidden, consumed when visible.
    {
        const auto rHidden = ctrl.handleKeyDown(binds, false, false, kVkF1, KeyMod::None, false, false);
        CHECK(!rHidden.consumed && !rHidden.triggeredAction.has_value());
        CHECK(!ctrl.handleKeyUp(kVkF1));

        const auto rVisible = ctrl.handleKeyDown(binds, false, false, kVkF1, KeyMod::None, false, true);
        CHECK(rVisible.consumed && rVisible.triggeredAction == KeybindAction::OpenUpdatePage);
        CHECK(ctrl.handleKeyUp(kVkF1));
    }

    // ToggleJitterRecord (F9): only active in devMode; Ctrl+Shift+F9 does not trigger F9.
    {
        const auto rNonDev = ctrl.handleKeyDown(binds, false, false, kVkF9, KeyMod::None, false, false);
        CHECK(!rNonDev.consumed && !rNonDev.triggeredAction.has_value());

        const auto rCombo = ctrl.handleKeyDown(binds, false, true, kVkF9,
                                               static_cast<uint8_t>(KeyMod::Ctrl | KeyMod::Shift), false, false);
        CHECK(!rCombo.consumed && !rCombo.triggeredAction.has_value());

        const auto rDev = ctrl.handleKeyDown(binds, false, true, kVkF9, KeyMod::None, false, false);
        CHECK(rDev.consumed && rDev.triggeredAction == KeybindAction::ToggleJitterRecord);
        CHECK(ctrl.handleKeyUp(kVkF9));
    }
}

void testReboundHotkeysAndUnbind() {
    KeybindSet binds;
    KeybindInputController ctrl;

    // Rebind ToggleMenu to Insert: Insert triggers, old F5 forwards to game.
    CHECK(binds.set(KeybindAction::ToggleMenu, Keybind{ kVkInsert, KeyMod::None }));
    {
        const auto rOld = ctrl.handleKeyDown(binds, false, false, kVkF5, KeyMod::None, false, false);
        CHECK(!rOld.consumed && !rOld.triggeredAction.has_value());

        const auto rNew = ctrl.handleKeyDown(binds, false, false, kVkInsert, KeyMod::None, false, false);
        CHECK(rNew.consumed && rNew.triggeredAction == KeybindAction::ToggleMenu);
        CHECK(ctrl.handleKeyUp(kVkInsert));
    }

    // Rebind ToggleMenu to Alt+F6: requires Alt, rejects plain F6.
    CHECK(binds.set(KeybindAction::ToggleMenu, Keybind{ kVkF6, KeyMod::Alt }));
    {
        const auto rPlain = ctrl.handleKeyDown(binds, false, false, kVkF6, KeyMod::None, false, false);
        CHECK(!rPlain.consumed);

        const auto rAlt = ctrl.handleKeyDown(binds, false, false, kVkF6, KeyMod::Alt, false, false);
        CHECK(rAlt.consumed && rAlt.triggeredAction == KeybindAction::ToggleMenu);
        CHECK(ctrl.handleKeyUp(kVkF6));
    }

    // Unbind TogglePerfHud: F7 forwards to game.
    CHECK(binds.set(KeybindAction::TogglePerfHud, Keybind{}));
    {
        const auto rHud = ctrl.handleKeyDown(binds, false, false, kVkF7, KeyMod::None, false, false);
        CHECK(!rHud.consumed && !rHud.triggeredAction.has_value());
    }
}

void testKeyUpSwallowAfterEarlyModifierReleaseOrRebind() {
    KeybindSet binds;
    KeybindInputController ctrl;

    // Scenario 1: Hold Ctrl+F6 -> release Ctrl -> release F6 (F6 KEYUP still swallowed!).
    CHECK(binds.set(KeybindAction::ToggleMenu, Keybind{ kVkF6, KeyMod::Ctrl }));
    {
        const auto rDown = ctrl.handleKeyDown(binds, false, false, kVkF6, KeyMod::Ctrl, false, false);
        CHECK(rDown.consumed && rDown.triggeredAction == KeybindAction::ToggleMenu);

        // Ctrl released first: not swallowed.
        CHECK(!ctrl.handleKeyUp(kVkCtrl));
        // F6 released after Ctrl: still swallowed!
        CHECK(ctrl.handleKeyUp(kVkF6));
    }

    // Scenario 2: Press F5 -> rebind ToggleMenu to Insert -> release F5 (F5 KEYUP still swallowed!).
    binds.resetToDefaults();
    {
        const auto rDown = ctrl.handleKeyDown(binds, false, false, kVkF5, KeyMod::None, false, false);
        CHECK(rDown.consumed && rDown.triggeredAction == KeybindAction::ToggleMenu);
        CHECK(binds.set(KeybindAction::ToggleMenu, Keybind{ kVkInsert, KeyMod::None }));
        CHECK(ctrl.handleKeyUp(kVkF5));
    }
}

void testCaptureModeFlow() {
    KeybindSet binds;
    KeybindInputController ctrl;

    // 1. Capture Shift+Home for ToggleMenu: solo Shift ignored, Home binds Shift+Home without toggling menu, KEYUP swallowed.
    ctrl.startCapture(KeybindAction::ToggleMenu);
    CHECK(ctrl.isCapturing());
    CHECK(ctrl.captureAction() == KeybindAction::ToggleMenu);

    const auto rMod = ctrl.handleKeyDown(binds, true, false, kVkShift, KeyMod::Shift, false, false);
    CHECK(rMod.consumed && !rMod.configChanged && !rMod.triggeredAction.has_value());
    CHECK(ctrl.isCapturing());

    // Auto-repeat during capture is ignored.
    const auto rRep = ctrl.handleKeyDown(binds, true, false, kVkHome, KeyMod::Shift, true, false);
    CHECK(rRep.consumed && !rRep.configChanged && ctrl.isCapturing());

    const auto rBind = ctrl.handleKeyDown(binds, true, false, kVkHome, KeyMod::Shift, false, false);
    CHECK(rBind.consumed && rBind.configChanged && !rBind.triggeredAction.has_value());
    CHECK(!ctrl.isCapturing());
    CHECK(binds.get(KeybindAction::ToggleMenu) == Keybind{ kVkHome, KeyMod::Shift });
    CHECK(ctrl.statusMessage().empty());
    CHECK(ctrl.handleKeyUp(kVkHome));
    CHECK(!ctrl.handleKeyUp(kVkHome));

    // 2. Escape cancels capture without changing bind.
    ctrl.startCapture(KeybindAction::TogglePerfHud);
    const auto rEsc = ctrl.handleKeyDown(binds, true, false, kVkEscape, KeyMod::None, false, false);
    CHECK(rEsc.consumed && !rEsc.configChanged && !ctrl.isCapturing());
    CHECK(binds.get(KeybindAction::TogglePerfHud) == Keybind{ kVkF7, KeyMod::None });
    CHECK(ctrl.handleKeyUp(kVkEscape));

    // 3. Delete clears optional bind (TogglePerfHud), Backspace clears OpenUpdatePage.
    ctrl.startCapture(KeybindAction::TogglePerfHud);
    const auto rDel = ctrl.handleKeyDown(binds, true, false, kVkDelete, KeyMod::None, false, false);
    CHECK(rDel.consumed && rDel.configChanged && !ctrl.isCapturing());
    CHECK(!binds.get(KeybindAction::TogglePerfHud).isBound());
    CHECK(ctrl.handleKeyUp(kVkDelete));

    ctrl.startCapture(KeybindAction::OpenUpdatePage);
    const auto rBack = ctrl.handleKeyDown(binds, true, false, kVkBack, KeyMod::None, false, false);
    CHECK(rBack.consumed && rBack.configChanged && !ctrl.isCapturing());
    CHECK(!binds.get(KeybindAction::OpenUpdatePage).isBound());
    CHECK(ctrl.handleKeyUp(kVkBack));

    // 4. Delete does NOT clear ToggleMenu and sets error status.
    ctrl.startCapture(KeybindAction::ToggleMenu);
    const auto rDelMenu = ctrl.handleKeyDown(binds, true, false, kVkDelete, KeyMod::None, false, false);
    CHECK(rDelMenu.consumed && !rDelMenu.configChanged && !ctrl.isCapturing());
    CHECK(binds.get(KeybindAction::ToggleMenu) == Keybind{ kVkHome, KeyMod::Shift });
    bool isErr = false;
    const std::string errMsg = ctrl.statusMessage(&isErr);
    CHECK(isErr && errMsg.find("cannot be unbound") != std::string::npos);
    CHECK(ctrl.handleKeyUp(kVkDelete));

    // 5. Ctrl+Delete (modified Delete) binds Ctrl+Delete instead of unbinding.
    ctrl.startCapture(KeybindAction::TogglePerfHud);
    const auto rCtrlDel = ctrl.handleKeyDown(binds, true, false, kVkDelete, KeyMod::Ctrl, false, false);
    CHECK(rCtrlDel.consumed && rCtrlDel.configChanged && !ctrl.isCapturing());
    CHECK(binds.get(KeybindAction::TogglePerfHud) == Keybind{ kVkDelete, KeyMod::Ctrl });
    CHECK(ctrl.handleKeyUp(kVkDelete));

    // 6. Conflict with another active bind is rejected with an explicit message naming the conflicting action.
    binds.resetToDefaults();
    ctrl.startCapture(KeybindAction::ToggleMenu);
    const auto rConf = ctrl.handleKeyDown(binds, true, false, kVkF7, KeyMod::None, false, false);
    CHECK(rConf.consumed && !rConf.configChanged && !ctrl.isCapturing());
    CHECK(binds.get(KeybindAction::ToggleMenu) == Keybind{ kVkF5, KeyMod::None });
    CHECK(binds.get(KeybindAction::TogglePerfHud) == Keybind{ kVkF7, KeyMod::None });
    isErr = false;
    const std::string confMsg = ctrl.statusMessage(&isErr);
    CHECK(isErr && confMsg.find("Performance HUD") != std::string::npos);
    CHECK(ctrl.handleKeyUp(kVkF7));

    // 7. Focus loss cancels capture.
    ctrl.startCapture(KeybindAction::TogglePerfHud);
    CHECK(ctrl.isCapturing());
    ctrl.onFocusLost();
    CHECK(!ctrl.isCapturing());

    // 8. Capture auto-cancels if menu is not visible.
    ctrl.startCapture(KeybindAction::TogglePerfHud);
    const auto rClosed = ctrl.handleKeyDown(binds, false, false, 'A', KeyMod::None, false, false);
    CHECK(!ctrl.isCapturing());
    CHECK(!rClosed.consumed);
}

} // namespace

int main() {
    testDefaultDispatchAndIsolation();
    testReboundHotkeysAndUnbind();
    testKeyUpSwallowAfterEarlyModifierReleaseOrRebind();
    testCaptureModeFlow();
    std::printf("ui_keybinds_input_test passed\n");
    return 0;
}
