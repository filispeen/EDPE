#pragma once

#include <cstdint>

inline constexpr std::uint32_t EDPE_PLUGIN_ABI_VERSION = 1u;

struct EdpeHostApi {
    std::uint32_t abiVersion;
    void* imguiContext;  // ImGuiContext* (nullable if headless)
    void (*logFn)(const char* pluginName, const char* msg);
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
using PFN_EdpePlugin_Shutdown = void (*)();
}

namespace edpe {

[[nodiscard]] inline bool ValidatePluginInfo(
    const EdpePluginInfo& info, std::uint32_t expectedAbi = EDPE_PLUGIN_ABI_VERSION) noexcept {
    return info.abiVersion == expectedAbi && info.name != nullptr && info.name[0] != '\0' &&
           info.version != nullptr && info.version[0] != '\0';
}

}  // namespace edpe
