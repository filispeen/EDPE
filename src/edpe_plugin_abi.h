#pragma once

#include <cstdint>

constexpr std::uint32_t EDPE_PLUGIN_ABI_VERSION = 1u;
constexpr std::uint32_t EDPE_UI_API_VERSION = 1u;
constexpr std::uint32_t EDPE_UI_API_VERSION_V2 = 2u;

struct EdpeHostApi {
    std::uint32_t abiVersion;
    void* imguiContext;  // ImGuiContext* (nullable if headless)
    void (*logFn)(const char* pluginName, const char* msg);
};

// Host-provided ImGui bridge so plugins can render inside the Plugins tab
// without linking a duplicate Dear ImGui copy across DLL boundaries.
struct EdpeUiApi {
    std::uint32_t uiAbiVersion;
    void (*text)(const char* utf8Text);
    void (*textDisabled)(const char* utf8Text);
    void (*separator)();
    void (*sameLine)();
    bool (*button)(const char* label);
    bool (*checkbox)(const char* label, bool* value);
    bool (*sliderFloat)(const char* label, float* value, float minVal, float maxVal,
                        const char* format);
    bool (*combo)(const char* label, int* currentItem, const char* const* items, int itemsCount);
    void (*beginDisabled)(bool disabled);
    void (*endDisabled)();
};

struct EdpePluginInfo {
    std::uint32_t abiVersion;
    const char* name;
    const char* version;
};

extern "C" {
using PFN_EdpePlugin_GetInfo = bool (*)(EdpePluginInfo* outInfo);
using PFN_EdpePlugin_Init = bool (*)(const EdpeHostApi* hostApi);
using PFN_EdpePlugin_OnImGui = void (*)();
using PFN_EdpePlugin_OnImGuiEx = void (*)(const EdpeUiApi* ui);
using PFN_EdpePlugin_Shutdown = void (*)();
}

namespace edpe {

[[nodiscard]] inline bool ValidatePluginInfo(
    const EdpePluginInfo& info, std::uint32_t expectedAbi = EDPE_PLUGIN_ABI_VERSION) noexcept {
    return info.abiVersion == expectedAbi && info.name != nullptr && info.name[0] != '\0' &&
           info.version != nullptr && info.version[0] != '\0';
}

[[nodiscard]] inline bool ValidateUiApi(
    const EdpeUiApi* ui, std::uint32_t expectedUiAbi = EDPE_UI_API_VERSION) noexcept {
    if (ui == nullptr) {
        return false;
    }
    const bool versionOk =
        (ui->uiAbiVersion == expectedUiAbi) ||
        (expectedUiAbi == EDPE_UI_API_VERSION && ui->uiAbiVersion == EDPE_UI_API_VERSION_V2);
    if (!versionOk) {
        return false;
    }
    const bool baseOk = ui->text != nullptr && ui->textDisabled != nullptr &&
                        ui->separator != nullptr && ui->sameLine != nullptr &&
                        ui->button != nullptr && ui->checkbox != nullptr &&
                        ui->sliderFloat != nullptr && ui->combo != nullptr;
    if (!baseOk) {
        return false;
    }
    if (ui->uiAbiVersion >= EDPE_UI_API_VERSION_V2) {
        return ui->beginDisabled != nullptr && ui->endDisabled != nullptr;
    }
    return true;
}

}  // namespace edpe