#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace edpe {

enum class KeybindAction : uint8_t {
    ToggleMenu = 0,
    TogglePerfHud = 1,
    OpenUpdatePage = 2,
    ToggleJitterRecord = 3,
    JumpTrapManualDump = 4,
    Count
};

inline constexpr size_t kKeybindActionCount = static_cast<size_t>(KeybindAction::Count);

namespace KeyMod {
inline constexpr uint8_t None  = 0u;
inline constexpr uint8_t Ctrl  = 1u << 0;
inline constexpr uint8_t Shift = 1u << 1;
inline constexpr uint8_t Alt   = 1u << 2;
inline constexpr uint8_t Mask  = Ctrl | Shift | Alt;
} // namespace KeyMod

struct Keybind {
    uint32_t vk = 0;
    uint8_t mods = 0;

    constexpr bool isBound() const noexcept { return vk != 0; }

    constexpr Keybind normalized() const noexcept {
        if (vk == 0) return Keybind{0, KeyMod::None};
        return Keybind{vk, static_cast<uint8_t>(mods & KeyMod::Mask)};
    }

    constexpr bool operator==(const Keybind& other) const noexcept {
        const Keybind a = normalized();
        const Keybind b = other.normalized();
        return a.vk == b.vk && a.mods == b.mods;
    }

    constexpr bool operator!=(const Keybind& other) const noexcept {
        return !(*this == other);
    }
};

struct KeybindActionMeta {
    KeybindAction action;
    const char* iniKey;
    const wchar_t* iniKeyW;
    const char* label;
    Keybind defaultBind;
    bool allowUnbind;
    bool devOnly;
};

// Frozen Win32 virtual-key constants for default binds (verified via static_assert on _WIN32).
inline constexpr uint32_t kVkDefaultToggleMenu         = 0x74u; // VK_F5
inline constexpr uint32_t kVkDefaultTogglePerfHud      = 0x76u; // VK_F7
inline constexpr uint32_t kVkDefaultOpenUpdatePage     = 0x70u; // VK_F1
inline constexpr uint32_t kVkDefaultToggleJitterRecord = 0x78u; // VK_F9
inline constexpr uint32_t kVkDefaultJumpTrapManualDump = 0x78u; // VK_F9

const KeybindActionMeta& keybindActionMeta(KeybindAction action) noexcept;

// Returns true for modifier virtual keys (Ctrl, Shift, Alt, Win — generic and L/R).
bool isModifierVk(uint32_t vk) noexcept;

// Returns true if vk is a valid primary key for a keybind (rejects 0, Escape, modifiers, mouse buttons, >0xFE).
bool isBindableVk(uint32_t vk) noexcept;

// Canonical formatting: "None" when unbound, otherwise "Ctrl+Shift+Alt+<Key>" (only active modifiers).
std::string formatKeybind(Keybind bind);
std::wstring formatKeybindW(Keybind bind);

// Case-insensitive parsing with whitespace trimming.
// Accepts "None" or "" when allowUnbind == true; returns fallback on invalid input or disallowed unbind.
Keybind parseKeybind(std::string_view text, Keybind fallback, bool allowUnbind) noexcept;
Keybind parseKeybind(std::wstring_view text, Keybind fallback, bool allowUnbind) noexcept;

// Exact match: bound key, matching VK, and exact modifier mask.
constexpr bool matchesKeybind(Keybind bind, uint32_t vk, uint8_t activeMods) noexcept {
    if (!bind.isBound()) return false;
    return bind.vk == vk && (bind.mods & KeyMod::Mask) == (activeMods & KeyMod::Mask);
}

// Synchronous message-queue modifier state (GetKeyState on Windows; 0 on non-Windows).
uint8_t queryActiveModifiers() noexcept;

// Asynchronous real-time modifier state (GetAsyncKeyState on Windows; 0 on non-Windows).
uint8_t queryAsyncModifiers() noexcept;

// Asynchronous real-time keybind check for Present-loop polling (GetAsyncKeyState on Windows).
bool matchesAsyncKeybind(Keybind bind) noexcept;

class KeybindSet {
public:
    KeybindSet() noexcept { resetToDefaults(); }

    Keybind get(KeybindAction action) const noexcept {
        const size_t idx = static_cast<size_t>(action);
        if (idx >= kKeybindActionCount) return Keybind{};
        return binds_[idx];
    }

    bool set(KeybindAction action, Keybind bind) noexcept {
        const size_t idx = static_cast<size_t>(action);
        if (idx >= kKeybindActionCount) return false;
        const auto& meta = keybindActionMeta(action);
        const Keybind norm = bind.normalized();
        if (!norm.isBound()) {
            if (!meta.allowUnbind) return false;
            binds_[idx] = Keybind{};
            return true;
        }
        if (!isBindableVk(norm.vk)) return false;
        binds_[idx] = norm;
        return true;
    }

    void reset(KeybindAction action) noexcept {
        const size_t idx = static_cast<size_t>(action);
        if (idx >= kKeybindActionCount) return;
        binds_[idx] = keybindActionMeta(action).defaultBind;
    }

    void resetToDefaults() noexcept {
        for (size_t i = 0; i < kKeybindActionCount; ++i) {
            binds_[i] = keybindActionMeta(static_cast<KeybindAction>(i)).defaultBind;
        }
    }

    bool isDefault(KeybindAction action) const noexcept {
        const size_t idx = static_cast<size_t>(action);
        if (idx >= kKeybindActionCount) return true;
        return binds_[idx] == keybindActionMeta(action).defaultBind;
    }

    bool allDefaults() const noexcept {
        for (size_t i = 0; i < kKeybindActionCount; ++i) {
            if (!isDefault(static_cast<KeybindAction>(i))) return false;
        }
        return true;
    }

    // Returns the conflicting action if another action already uses candidate (unbound never conflicts).
    std::optional<KeybindAction> findConflict(KeybindAction target, Keybind candidate) const noexcept {
        const Keybind norm = candidate.normalized();
        if (!norm.isBound()) return std::nullopt;
        for (size_t i = 0; i < kKeybindActionCount; ++i) {
            const auto other = static_cast<KeybindAction>(i);
            if (other == target) continue;
            if (binds_[i].isBound() && binds_[i] == norm) {
                return other;
            }
        }
        return std::nullopt;
    }

    bool operator==(const KeybindSet& other) const noexcept {
        return binds_ == other.binds_;
    }

    bool operator!=(const KeybindSet& other) const noexcept {
        return !(*this == other);
    }

private:
    std::array<Keybind, kKeybindActionCount> binds_{};
};

} // namespace edpe
