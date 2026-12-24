#include "keybinds.h"

#include <cstdio>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

static_assert(edpe::kVkDefaultToggleMenu == VK_F5, "kVkDefaultToggleMenu mismatch");
static_assert(edpe::kVkDefaultTogglePerfHud == VK_F7, "kVkDefaultTogglePerfHud mismatch");
static_assert(edpe::kVkDefaultOpenUpdatePage == VK_F1, "kVkDefaultOpenUpdatePage mismatch");
static_assert(edpe::kVkDefaultToggleJitterRecord == VK_F9, "kVkDefaultToggleJitterRecord mismatch");
static_assert(edpe::kVkDefaultJumpTrapManualDump == VK_F9, "kVkDefaultJumpTrapManualDump mismatch");
#endif

namespace edpe {
namespace {

struct KeyNameEntry {
    uint32_t vk;
    const char* canonical;
};

struct KeyAliasEntry {
    const char* alias;
    uint32_t vk;
};

// Canonical names for Win32 virtual keys.
constexpr KeyNameEntry kCanonicalKeys[] = {
    { 0x08u, "Backspace" },
    { 0x09u, "Tab" },
    { 0x0Du, "Enter" },
    { 0x13u, "Pause" },
    { 0x20u, "Space" },
    { 0x21u, "PageUp" },
    { 0x22u, "PageDown" },
    { 0x23u, "End" },
    { 0x24u, "Home" },
    { 0x25u, "Left" },
    { 0x26u, "Up" },
    { 0x27u, "Right" },
    { 0x28u, "Down" },
    { 0x2Cu, "PrintScreen" },
    { 0x2Du, "Insert" },
    { 0x2Eu, "Delete" },
    { 0x60u, "Numpad0" },
    { 0x61u, "Numpad1" },
    { 0x62u, "Numpad2" },
    { 0x63u, "Numpad3" },
    { 0x64u, "Numpad4" },
    { 0x65u, "Numpad5" },
    { 0x66u, "Numpad6" },
    { 0x67u, "Numpad7" },
    { 0x68u, "Numpad8" },
    { 0x69u, "Numpad9" },
    { 0x6Au, "NumpadMul" },
    { 0x6Bu, "NumpadAdd" },
    { 0x6Du, "NumpadSub" },
    { 0x6Eu, "NumpadDec" },
    { 0x6Fu, "NumpadDiv" },
    { 0x91u, "ScrollLock" },
    { 0xBAu, "Semicolon" },
    { 0xBBu, "Equal" },
    { 0xBCu, "Comma" },
    { 0xBDu, "Minus" },
    { 0xBEu, "Period" },
    { 0xBFu, "Slash" },
    { 0xC0u, "Grave" },
    { 0xDBu, "LBracket" },
    { 0xDCu, "Backslash" },
    { 0xDDu, "RBracket" },
    { 0xDEu, "Quote" },
};

// Accepted input aliases (case-insensitive).
constexpr KeyAliasEntry kKeyAliases[] = {
    { "Back",        0x08u },
    { "Return",      0x0Du },
    { "PgUp",        0x21u },
    { "Prior",       0x21u },
    { "PgDn",        0x22u },
    { "PgDown",      0x22u },
    { "Next",        0x22u },
    { "PrtSc",       0x2Cu },
    { "PrtScr",      0x2Cu },
    { "Snapshot",    0x2Cu },
    { "Ins",         0x2Du },
    { "Del",         0x2Eu },
    { "Scroll",      0x91u },
    { ";",           0xBAu },
    { "=",           0xBBu },
    { ",",           0xBCu },
    { "-",           0xBDu },
    { ".",           0xBEu },
    { "/",           0xBFu },
    { "~",           0xC0u },
    { "`",           0xC0u },
    { "Tilde",       0xC0u },
    { "[",           0xDBu },
    { "\\",          0xDCu },
    { "]",           0xDDu },
    { "'",           0xDEu },
    { "Apostrophe",  0xDEu },
};

constexpr std::array<KeybindActionMeta, kKeybindActionCount> kActionMetas = {{
    {
        KeybindAction::ToggleMenu,
        "ToggleMenu",
        L"ToggleMenu",
        "Toggle Menu",
        Keybind{ kVkDefaultToggleMenu, KeyMod::None },
        false,
        false
    },
    {
        KeybindAction::TogglePerfHud,
        "TogglePerfHud",
        L"TogglePerfHud",
        "Performance HUD",
        Keybind{ kVkDefaultTogglePerfHud, KeyMod::None },
        true,
        false
    },
    {
        KeybindAction::OpenUpdatePage,
        "OpenUpdatePage",
        L"OpenUpdatePage",
        "Update Notification",
        Keybind{ kVkDefaultOpenUpdatePage, KeyMod::None },
        true,
        false
    },
    {
        KeybindAction::ToggleJitterRecord,
        "ToggleJitterRecord",
        L"ToggleJitterRecord",
        "Jitter Recording (DEV)",
        Keybind{ kVkDefaultToggleJitterRecord, KeyMod::None },
        true,
        true
    },
    {
        KeybindAction::JumpTrapManualDump,
        "JumpTrapDump",
        L"JumpTrapDump",
        "Jump Trap Dump (DEV)",
        Keybind{ kVkDefaultJumpTrapManualDump, static_cast<uint8_t>(KeyMod::Ctrl | KeyMod::Shift) },
        true,
        true
    },
}};

char asciiLower(char c) noexcept {
    if (c >= 'A' && c <= 'Z') return static_cast<char>(c - 'A' + 'a');
    return c;
}

bool asciiEqualsIgnoreCase(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        if (asciiLower(a[i]) != asciiLower(b[i])) return false;
    }
    return true;
}

std::string_view trimAscii(std::string_view s) noexcept {
    size_t start = 0;
    while (start < s.size() && (s[start] == ' ' || s[start] == '\t' || s[start] == '\r' || s[start] == '\n')) {
        ++start;
    }
    size_t end = s.size();
    while (end > start && (s[end - 1] == ' ' || s[end - 1] == '\t' || s[end - 1] == '\r' || s[end - 1] == '\n')) {
        --end;
    }
    return s.substr(start, end - start);
}

std::wstring_view trimWideAscii(std::wstring_view s) noexcept {
    size_t start = 0;
    while (start < s.size() && (s[start] == L' ' || s[start] == L'\t' || s[start] == L'\r' || s[start] == L'\n')) {
        ++start;
    }
    size_t end = s.size();
    while (end > start && (s[end - 1] == L' ' || s[end - 1] == L'\t' || s[end - 1] == L'\r' || s[end - 1] == L'\n')) {
        --end;
    }
    return s.substr(start, end - start);
}

int parseHexDigit(char c) noexcept {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
    if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
    return -1;
}

uint8_t parseModifierToken(std::string_view token) noexcept {
    if (asciiEqualsIgnoreCase(token, "Ctrl") || asciiEqualsIgnoreCase(token, "Control")) {
        return KeyMod::Ctrl;
    }
    if (asciiEqualsIgnoreCase(token, "Shift")) {
        return KeyMod::Shift;
    }
    if (asciiEqualsIgnoreCase(token, "Alt") || asciiEqualsIgnoreCase(token, "Menu")) {
        return KeyMod::Alt;
    }
    return KeyMod::None;
}

uint32_t parseKeyToken(std::string_view token) noexcept {
    if (token.empty()) return 0;

    // Single ASCII letter A-Z or digit 0-9.
    if (token.size() == 1) {
        const char c = token[0];
        if (c >= 'a' && c <= 'z') return static_cast<uint32_t>(c - 'a' + 'A');
        if (c >= 'A' && c <= 'Z') return static_cast<uint32_t>(c);
        if (c >= '0' && c <= '9') return static_cast<uint32_t>(c);
    }

    // Function keys F1..F24 (no leading zero).
    if ((token[0] == 'F' || token[0] == 'f') && token.size() >= 2 && token.size() <= 3 && token[1] != '0') {
        int num = 0;
        bool allDigits = true;
        for (size_t i = 1; i < token.size(); ++i) {
            if (token[i] < '0' || token[i] > '9') {
                allDigits = false;
                break;
            }
            num = num * 10 + (token[i] - '0');
        }
        if (allDigits && num >= 1 && num <= 24) {
            return 0x70u + static_cast<uint32_t>(num - 1);
        }
    }

    // Canonical named keys.
    for (const auto& entry : kCanonicalKeys) {
        if (asciiEqualsIgnoreCase(token, entry.canonical)) {
            return entry.vk;
        }
    }

    // Aliases.
    for (const auto& alias : kKeyAliases) {
        if (asciiEqualsIgnoreCase(token, alias.alias)) {
            return alias.vk;
        }
    }

    // Hex fallback: "VK_0xNN" or "0xNN" (1..2 hex digits, 0x01..0xFE).
    std::string_view hex = token;
    if (hex.size() >= 5 && asciiEqualsIgnoreCase(hex.substr(0, 3), "VK_")) {
        hex = hex.substr(3);
    }
    if (hex.size() >= 3 && hex.size() <= 4 && hex[0] == '0' && (hex[1] == 'x' || hex[1] == 'X')) {
        uint32_t val = 0;
        for (size_t i = 2; i < hex.size(); ++i) {
            const int d = parseHexDigit(hex[i]);
            if (d < 0) return 0;
            val = (val << 4) | static_cast<uint32_t>(d);
        }
        return isBindableVk(val) ? val : 0u;
    }

    return 0;
}

std::string formatKeyName(uint32_t vk) {
    if (vk >= 'A' && vk <= 'Z') {
        return std::string(1, static_cast<char>(vk));
    }
    if (vk >= '0' && vk <= '9') {
        return std::string(1, static_cast<char>(vk));
    }
    if (vk >= 0x70u && vk <= 0x87u) {
        return "F" + std::to_string(vk - 0x70u + 1u);
    }
    for (const auto& entry : kCanonicalKeys) {
        if (entry.vk == vk) {
            return entry.canonical;
        }
    }
    char buf[16];
    std::snprintf(buf, sizeof(buf), "VK_0x%02X", vk & 0xFFu);
    return buf;
}

} // namespace

const KeybindActionMeta& keybindActionMeta(KeybindAction action) noexcept {
    const size_t idx = static_cast<size_t>(action);
    if (idx >= kKeybindActionCount) return kActionMetas[0];
    return kActionMetas[idx];
}

bool isModifierVk(uint32_t vk) noexcept {
    switch (vk) {
        case 0x10u: // VK_SHIFT
        case 0x11u: // VK_CONTROL
        case 0x12u: // VK_MENU
        case 0x5Bu: // VK_LWIN
        case 0x5Cu: // VK_RWIN
        case 0xA0u: // VK_LSHIFT
        case 0xA1u: // VK_RSHIFT
        case 0xA2u: // VK_LCONTROL
        case 0xA3u: // VK_RCONTROL
        case 0xA4u: // VK_LMENU
        case 0xA5u: // VK_RMENU
            return true;
        default:
            return false;
    }
}

bool isBindableVk(uint32_t vk) noexcept {
    if (vk == 0u || vk > 0xFEu) return false;
    if (vk == 0x1Bu) return false; // VK_ESCAPE
    if (vk >= 0x01u && vk <= 0x06u) return false; // Mouse buttons & VK_CANCEL
    if (isModifierVk(vk)) return false;
    return true;
}

std::string formatKeybind(Keybind bind) {
    const Keybind norm = bind.normalized();
    if (!norm.isBound()) return "None";

    std::string out;
    if ((norm.mods & KeyMod::Ctrl) != 0) out += "Ctrl+";
    if ((norm.mods & KeyMod::Shift) != 0) out += "Shift+";
    if ((norm.mods & KeyMod::Alt) != 0) out += "Alt+";
    out += formatKeyName(norm.vk);
    return out;
}

std::wstring formatKeybindW(Keybind bind) {
    const std::string narrow = formatKeybind(bind);
    return std::wstring(narrow.begin(), narrow.end());
}

Keybind parseKeybind(std::string_view text, Keybind fallback, bool allowUnbind) noexcept {
    const std::string_view trimmed = trimAscii(text);
    if (trimmed.empty() || asciiEqualsIgnoreCase(trimmed, "None")) {
        return allowUnbind ? Keybind{} : fallback.normalized();
    }

    uint8_t mods = KeyMod::None;
    size_t pos = 0;
    while (true) {
        const size_t plus = trimmed.find('+', pos);
        const bool isLast = (plus == std::string_view::npos);
        const std::string_view token = trimAscii(isLast ? trimmed.substr(pos) : trimmed.substr(pos, plus - pos));
        if (token.empty()) {
            return fallback.normalized();
        }

        if (!isLast) {
            const uint8_t mod = parseModifierToken(token);
            if (mod == KeyMod::None || (mods & mod) != 0) {
                return fallback.normalized();
            }
            mods = static_cast<uint8_t>(mods | mod);
            pos = plus + 1;
        } else {
            const uint32_t vk = parseKeyToken(token);
            if (!isBindableVk(vk)) {
                return fallback.normalized();
            }
            return Keybind{ vk, mods };
        }
    }
}

Keybind parseKeybind(std::wstring_view text, Keybind fallback, bool allowUnbind) noexcept {
    const std::wstring_view trimmed = trimWideAscii(text);
    char buf[64];
    if (trimmed.size() > sizeof(buf)) {
        return fallback.normalized();
    }
    for (size_t i = 0; i < trimmed.size(); ++i) {
        if (static_cast<unsigned int>(trimmed[i]) > 0x7Fu) {
            return fallback.normalized();
        }
        buf[i] = static_cast<char>(trimmed[i]);
    }
    return parseKeybind(std::string_view(buf, trimmed.size()), fallback, allowUnbind);
}

uint8_t queryActiveModifiers() noexcept {
#ifdef _WIN32
    uint8_t mods = KeyMod::None;
    if ((GetKeyState(VK_CONTROL) & 0x8000) != 0) mods = static_cast<uint8_t>(mods | KeyMod::Ctrl);
    if ((GetKeyState(VK_SHIFT) & 0x8000) != 0)   mods = static_cast<uint8_t>(mods | KeyMod::Shift);
    if ((GetKeyState(VK_MENU) & 0x8000) != 0)    mods = static_cast<uint8_t>(mods | KeyMod::Alt);
    return mods;
#else
    return KeyMod::None;
#endif
}

uint8_t queryAsyncModifiers() noexcept {
#ifdef _WIN32
    uint8_t mods = KeyMod::None;
    if ((GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0) mods = static_cast<uint8_t>(mods | KeyMod::Ctrl);
    if ((GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0)   mods = static_cast<uint8_t>(mods | KeyMod::Shift);
    if ((GetAsyncKeyState(VK_MENU) & 0x8000) != 0)    mods = static_cast<uint8_t>(mods | KeyMod::Alt);
    return mods;
#else
    return KeyMod::None;
#endif
}

bool matchesAsyncKeybind(Keybind bind) noexcept {
#ifdef _WIN32
    if (!bind.isBound()) return false;
    if ((GetAsyncKeyState(static_cast<int>(bind.vk)) & 0x8000) == 0) return false;
    return (bind.mods & KeyMod::Mask) == queryAsyncModifiers();
#else
    (void)bind;
    return false;
#endif
}


void KeybindInputController::startCapture(KeybindAction action) {
    std::lock_guard<std::mutex> lock(mutex_);
    captureAction_ = action;
    statusMessage_.clear();
    statusIsError_ = false;
}

void KeybindInputController::cancelCapture() {
    std::lock_guard<std::mutex> lock(mutex_);
    captureAction_.reset();
}

void KeybindInputController::clearStatus() {
    std::lock_guard<std::mutex> lock(mutex_);
    statusMessage_.clear();
    statusIsError_ = false;
}

void KeybindInputController::onFocusLost() {
    std::lock_guard<std::mutex> lock(mutex_);
    captureAction_.reset();
    swallowedCaptureVk_ = 0;
    swallowedActionVk_.fill(0);
}

void KeybindInputController::onMenuClosed() {
    std::lock_guard<std::mutex> lock(mutex_);
    captureAction_.reset();
}

std::optional<KeybindAction> KeybindInputController::captureAction() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return captureAction_;
}

bool KeybindInputController::isCapturing() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return captureAction_.has_value();
}

std::string KeybindInputController::statusMessage(bool* outIsError) const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (outIsError) *outIsError = statusIsError_;
    return statusMessage_;
}

KeybindInputController::KeyEventResult KeybindInputController::handleKeyDown(
    KeybindSet& binds,
    bool menuVisible,
    bool devMode,
    uint32_t vk,
    uint8_t activeMods,
    bool isRepeat,
    bool openUpdateAvailable) {
    std::lock_guard<std::mutex> lock(mutex_);
    KeyEventResult res{};
    const uint8_t mods = static_cast<uint8_t>(activeMods & KeyMod::Mask);

    if (captureAction_.has_value() && !menuVisible) {
        captureAction_.reset();
    }

    if (captureAction_.has_value()) {
        res.consumed = true;
        if (isRepeat) {
            return res;
        }
        // Escape cancels capture without changing any bind.
        if (vk == 0x1Bu) { // VK_ESCAPE
            captureAction_.reset();
            swallowedCaptureVk_ = vk;
            return res;
        }
        // Solo modifier keys are ignored while waiting for the primary key.
        if (isModifierVk(vk)) {
            return res;
        }
        // Unmodified Backspace or Delete clears optional binds; ToggleMenu cannot be unbound.
        if ((vk == 0x08u || vk == 0x2Eu) && mods == KeyMod::None) {
            const KeybindAction act = *captureAction_;
            const auto& meta = keybindActionMeta(act);
            captureAction_.reset();
            swallowedCaptureVk_ = vk;
            if (meta.allowUnbind) {
                binds.set(act, Keybind{});
                statusMessage_.clear();
                statusIsError_ = false;
                res.configChanged = true;
            } else {
                statusMessage_ = std::string(meta.label) + " cannot be unbound";
                statusIsError_ = true;
            }
            return res;
        }
        if (!isBindableVk(vk)) {
            return res;
        }

        const KeybindAction act = *captureAction_;
        const Keybind candidate{ vk, mods };
        captureAction_.reset();
        swallowedCaptureVk_ = vk;

        if (const auto conflict = binds.findConflict(act, candidate); conflict.has_value()) {
            statusMessage_ = formatKeybind(candidate) + " is already bound to " +
                             keybindActionMeta(*conflict).label;
            statusIsError_ = true;
            return res;
        }

        if (binds.set(act, candidate)) {
            statusMessage_.clear();
            statusIsError_ = false;
            res.configChanged = true;
        }
        return res;
    }

    // Normal hotkey dispatch (capture mode inactive).
    if (isRepeat) {
        // Consume auto-repeat of an already-triggered hotkey without re-triggering.
        for (uint32_t svk : swallowedActionVk_) {
            if (svk != 0u && svk == vk) {
                res.consumed = true;
                return res;
            }
        }
        return res;
    }

    auto tryAction = [&](KeybindAction act) -> bool {
        if (!matchesKeybind(binds.get(act), vk, mods)) return false;
        swallowedActionVk_[static_cast<size_t>(act)] = vk;
        if (act == KeybindAction::ToggleMenu && menuVisible) {
            captureAction_.reset();
        }
        res.consumed = true;
        res.triggeredAction = act;
        return true;
    };

    if (tryAction(KeybindAction::ToggleMenu)) return res;
    if (tryAction(KeybindAction::TogglePerfHud)) return res;
    if (openUpdateAvailable && tryAction(KeybindAction::OpenUpdatePage)) return res;
    if (devMode && tryAction(KeybindAction::ToggleJitterRecord)) return res;

    return res;
}

bool KeybindInputController::handleKeyUp(uint32_t vk) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (swallowedCaptureVk_ != 0u && swallowedCaptureVk_ == vk) {
        swallowedCaptureVk_ = 0u;
        return true;
    }
    if (captureAction_.has_value()) {
        return true;
    }
    for (uint32_t& svk : swallowedActionVk_) {
        if (svk != 0u && svk == vk) {
            svk = 0u;
            return true;
        }
    }
    return false;
}

} // namespace edpe
