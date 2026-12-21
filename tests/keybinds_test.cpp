#include "keybinds.h"

#include <cstdio>
#include <cstdlib>
#include <string>

#define CHECK(...)                                                                      \
    do {                                                                                 \
        if (!(__VA_ARGS__)) {                                                                   \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #__VA_ARGS__);         \
            std::exit(1);                                                                \
        }                                                                                \
    } while (0)

namespace {

using namespace edpe;

void testRoundTripSingleKeys() {
    // F1..F24
    for (uint32_t i = 0; i < 24; ++i) {
        const Keybind kb{ 0x70u + i, KeyMod::None };
        const std::string s = formatKeybind(kb);
        const std::string expected = "F" + std::to_string(i + 1);
        CHECK(s == expected);
        CHECK(parseKeybind(s, Keybind{}, true) == kb);
        const std::wstring ws = formatKeybindW(kb);
        CHECK(parseKeybind(ws, Keybind{}, true) == kb);
    }

    // A..Z
    for (uint32_t c = 'A'; c <= 'Z'; ++c) {
        const Keybind kb{ c, KeyMod::None };
        const std::string s = formatKeybind(kb);
        CHECK(s.size() == 1 && static_cast<uint32_t>(s[0]) == c);
        CHECK(parseKeybind(s, Keybind{}, true) == kb);
    }

    // 0..9
    for (uint32_t c = '0'; c <= '9'; ++c) {
        const Keybind kb{ c, KeyMod::None };
        const std::string s = formatKeybind(kb);
        CHECK(s.size() == 1 && static_cast<uint32_t>(s[0]) == c);
        CHECK(parseKeybind(s, Keybind{}, true) == kb);
    }

    // Named keys, numpad, OEM, and hex fallback
    const uint32_t sampleVks[] = {
        0x2Du, // Insert
        0x2Eu, // Delete
        0x24u, // Home
        0x23u, // End
        0x21u, // PageUp
        0x22u, // PageDown
        0x13u, // Pause
        0x91u, // ScrollLock
        0x2Cu, // PrintScreen
        0x20u, // Space
        0x09u, // Tab
        0x08u, // Backspace
        0x0Du, // Enter
        0x26u, // Up
        0x28u, // Down
        0x25u, // Left
        0x27u, // Right
        0x60u, // Numpad0
        0x65u, // Numpad5
        0x69u, // Numpad9
        0xC0u, // Grave
        0xBDu, // Minus
        0xBBu, // Equal
        0xDBu, // LBracket
        0xDDu, // RBracket
        0xDCu, // Backslash
        0xBAu, // Semicolon
        0xDEu, // Quote
        0xBCu, // Comma
        0xBEu, // Period
        0xBFu, // Slash
        0xE2u, // VK_OEM_102 -> VK_0xE2
    };
    for (uint32_t vk : sampleVks) {
        const Keybind kb{ vk, KeyMod::None };
        const std::string s = formatKeybind(kb);
        CHECK(!s.empty());
        CHECK(parseKeybind(s, Keybind{}, true) == kb);
    }

    // Hex fallback aliases
    CHECK(parseKeybind("0xE2", Keybind{}, true) == Keybind{ 0xE2u, KeyMod::None });
    CHECK(parseKeybind("vk_0xe2", Keybind{}, true) == Keybind{ 0xE2u, KeyMod::None });
    CHECK(formatKeybind(Keybind{ 0xE2u, KeyMod::None }) == "VK_0xE2");
    CHECK(parseKeybind("~", Keybind{}, true) == Keybind{ 0xC0u, KeyMod::None });
    CHECK(formatKeybind(Keybind{ 0xC0u, KeyMod::None }) == "Grave");
}

void testModifierCombinationsAndNormalization() {
    const Keybind fb{ kVkDefaultToggleMenu, KeyMod::None };

    const Keybind kb1 = parseKeybind("  shift + ctrl + f9 ", fb, true);
    CHECK(kb1 == Keybind{ 0x78u, static_cast<uint8_t>(KeyMod::Ctrl | KeyMod::Shift) });
    CHECK(formatKeybind(kb1) == "Ctrl+Shift+F9");

    const Keybind kb2 = parseKeybind("ALT+SHIFT+CTRL+insert", fb, true);
    CHECK(kb2 == Keybind{ 0x2Du, static_cast<uint8_t>(KeyMod::Ctrl | KeyMod::Shift | KeyMod::Alt) });
    CHECK(formatKeybind(kb2) == "Ctrl+Shift+Alt+Insert");

    const Keybind kb3 = parseKeybind(L"Alt + F8", fb, true);
    CHECK(kb3 == Keybind{ 0x77u, KeyMod::Alt });
    CHECK(formatKeybindW(kb3) == L"Alt+F8");

    // Duplicate modifier is rejected -> fallback
    CHECK(parseKeybind("Ctrl+Ctrl+F5", fb, true) == fb);
}

void testUnbindAndInvalidStrings() {
    const Keybind f5{ kVkDefaultToggleMenu, KeyMod::None };
    const Keybind f7{ kVkDefaultTogglePerfHud, KeyMod::None };

    // Optional action allows None and empty string
    CHECK(!parseKeybind("None", f7, true).isBound());
    CHECK(!parseKeybind("  none  ", f7, true).isBound());
    CHECK(!parseKeybind("", f7, true).isBound());
    CHECK(!parseKeybind(L"", f7, true).isBound());
    CHECK(formatKeybind(Keybind{}) == "None");

    // Required action (ToggleMenu) rejects None and empty string -> fallback F5
    CHECK(parseKeybind("None", f5, false) == f5);
    CHECK(parseKeybind("", f5, false) == f5);
    CHECK(parseKeybind(L"None", f5, false) == f5);

    // Invalid tokens -> fallback
    const char* const invalidInputs[] = {
        "Ctrl+",
        "+F5",
        "Ctrl++F5",
        "FooBar",
        "Esc",
        "Escape",
        "LShift",
        "Shift",
        "Ctrl",
        "Alt",
        "F0",
        "F01",
        "F25",
        "0x00",
        "0x01", // VK_LBUTTON
        "0x1B", // VK_ESCAPE
        "0x10", // VK_SHIFT
        "0xFF",
        "Ctrl+0x1B",
    };
    for (const char* s : invalidInputs) {
        CHECK(parseKeybind(s, f5, true) == f5);
    }

    // Non-ASCII wide input -> fallback
    CHECK(parseKeybind(L"Ф5", f5, true) == f5);
}

void testMatchesKeybind() {
    const Keybind f9{ 0x78u, KeyMod::None };
    const Keybind ctrlShiftF9{ 0x78u, static_cast<uint8_t>(KeyMod::Ctrl | KeyMod::Shift) };
    const Keybind unbound{};

    CHECK(matchesKeybind(f9, 0x78u, KeyMod::None));
    CHECK(!matchesKeybind(f9, 0x78u, KeyMod::Ctrl));
    CHECK(!matchesKeybind(f9, 0x78u, KeyMod::Shift));
    CHECK(!matchesKeybind(f9, 0x78u, KeyMod::Alt));
    CHECK(!matchesKeybind(f9, 0x78u, static_cast<uint8_t>(KeyMod::Ctrl | KeyMod::Shift)));

    CHECK(matchesKeybind(ctrlShiftF9, 0x78u, static_cast<uint8_t>(KeyMod::Ctrl | KeyMod::Shift)));
    CHECK(!matchesKeybind(ctrlShiftF9, 0x78u, KeyMod::Ctrl));
    CHECK(!matchesKeybind(ctrlShiftF9, 0x78u, KeyMod::Shift));
    CHECK(!matchesKeybind(ctrlShiftF9, 0x78u, KeyMod::None));
    CHECK(!matchesKeybind(ctrlShiftF9, 0x78u, static_cast<uint8_t>(KeyMod::Ctrl | KeyMod::Shift | KeyMod::Alt)));

    CHECK(!matchesKeybind(unbound, 0u, KeyMod::None));
    CHECK(!matchesKeybind(unbound, 0x78u, KeyMod::None));
}

void testKeybindSetAndConflicts() {
    KeybindSet set;
    CHECK(set.allDefaults());
    CHECK(set.get(KeybindAction::ToggleMenu) == Keybind{ kVkDefaultToggleMenu, KeyMod::None });
    CHECK(set.get(KeybindAction::TogglePerfHud) == Keybind{ kVkDefaultTogglePerfHud, KeyMod::None });
    CHECK(set.get(KeybindAction::OpenUpdatePage) == Keybind{ kVkDefaultOpenUpdatePage, KeyMod::None });
    CHECK(set.get(KeybindAction::ToggleJitterRecord) == Keybind{ kVkDefaultToggleJitterRecord, KeyMod::None });
    CHECK(set.get(KeybindAction::JumpTrapManualDump) == Keybind{ kVkDefaultJumpTrapManualDump, static_cast<uint8_t>(KeyMod::Ctrl | KeyMod::Shift) });

    // Conflict detection
    const auto c1 = set.findConflict(KeybindAction::ToggleMenu, Keybind{ kVkDefaultTogglePerfHud, KeyMod::None });
    CHECK(c1.has_value() && *c1 == KeybindAction::TogglePerfHud);

    // Same action does not conflict with itself
    CHECK(!set.findConflict(KeybindAction::ToggleMenu, Keybind{ kVkDefaultToggleMenu, KeyMod::None }).has_value());

    // F9 and Ctrl+Shift+F9 do not conflict
    CHECK(!set.findConflict(KeybindAction::ToggleJitterRecord, Keybind{ kVkDefaultToggleJitterRecord, KeyMod::None }).has_value());
    CHECK(!set.findConflict(KeybindAction::JumpTrapManualDump, Keybind{ kVkDefaultJumpTrapManualDump, static_cast<uint8_t>(KeyMod::Ctrl | KeyMod::Shift) }).has_value());

    // Unbound never conflicts
    CHECK(!set.findConflict(KeybindAction::TogglePerfHud, Keybind{}).has_value());

    // ToggleMenu cannot be unbound
    CHECK(!set.set(KeybindAction::ToggleMenu, Keybind{}));
    CHECK(set.get(KeybindAction::ToggleMenu) == Keybind{ kVkDefaultToggleMenu, KeyMod::None });

    // Optional action can be unbound
    CHECK(set.set(KeybindAction::TogglePerfHud, Keybind{}));
    CHECK(!set.get(KeybindAction::TogglePerfHud).isBound());
    CHECK(!set.isDefault(KeybindAction::TogglePerfHud));
    CHECK(!set.allDefaults());

    // Unbinding two actions does not cause a conflict
    CHECK(!set.findConflict(KeybindAction::OpenUpdatePage, Keybind{}).has_value());
    CHECK(set.set(KeybindAction::OpenUpdatePage, Keybind{}));

    // Reset single and reset all
    set.reset(KeybindAction::TogglePerfHud);
    CHECK(set.isDefault(KeybindAction::TogglePerfHud));
    CHECK(!set.allDefaults());
    set.resetToDefaults();
    CHECK(set.allDefaults());
}

void testIsBindableAndModifierVk() {
    CHECK(isModifierVk(0x10u)); // VK_SHIFT
    CHECK(isModifierVk(0x11u)); // VK_CONTROL
    CHECK(isModifierVk(0x12u)); // VK_MENU
    CHECK(isModifierVk(0xA0u)); // VK_LSHIFT
    CHECK(isModifierVk(0xA1u)); // VK_RSHIFT
    CHECK(isModifierVk(0xA2u)); // VK_LCONTROL
    CHECK(isModifierVk(0xA3u)); // VK_RCONTROL
    CHECK(isModifierVk(0xA4u)); // VK_LMENU
    CHECK(isModifierVk(0xA5u)); // VK_RMENU
    CHECK(isModifierVk(0x5Bu)); // VK_LWIN
    CHECK(isModifierVk(0x5Cu)); // VK_RWIN

    CHECK(!isBindableVk(0u));
    CHECK(!isBindableVk(0x01u)); // VK_LBUTTON
    CHECK(!isBindableVk(0x02u)); // VK_RBUTTON
    CHECK(!isBindableVk(0x04u)); // VK_MBUTTON
    CHECK(!isBindableVk(0x05u)); // VK_XBUTTON1
    CHECK(!isBindableVk(0x06u)); // VK_XBUTTON2
    CHECK(!isBindableVk(0x1Bu)); // VK_ESCAPE
    CHECK(!isBindableVk(0x10u)); // VK_SHIFT
    CHECK(!isBindableVk(0x5Bu)); // VK_LWIN
    CHECK(!isBindableVk(0xFFu));

    CHECK(isBindableVk(0x08u)); // VK_BACK (bindable with modifiers or via INI)
    CHECK(isBindableVk(0x2Eu)); // VK_DELETE
    CHECK(isBindableVk(0x74u)); // VK_F5
    CHECK(isBindableVk(0x2Du)); // VK_INSERT
}

} // namespace

int main() {
    testRoundTripSingleKeys();
    testModifierCombinationsAndNormalization();
    testUnbindAndInvalidStrings();
    testMatchesKeybind();
    testKeybindSetAndConflicts();
    testIsBindableAndModifierVk();
    std::printf("keybinds_test passed\n");
    return 0;
}
