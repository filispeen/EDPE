#pragma once

#include "edpe_plugin_abi.h"

#include <string>
#include <vector>

namespace edpe {

class PluginHost {
public:
    static PluginHost& instance();

    // Discovers and loads `<game_dir>/edpe_plugins/*.dll` with fail-open ABI validation.
    void loadAll(void* imguiContext);

    // Renders optional ImGui tabs for loaded plugins inside EDPE's F5 overlay.
    void renderImGuiTabs();

    // Shuts down loaded plugins in reverse order (skips FreeLibrary during process termination).
    void shutdownAll(bool safeToUnload);

    [[nodiscard]] std::size_t loadedCount() const noexcept { return plugins_.size(); }

private:
    struct LoadedPlugin {
        void* moduleHandle = nullptr;
        std::string name;
        std::string version;
        PFN_EdpePlugin_OnImGui onImGuiTab = nullptr;
        PFN_EdpePlugin_Shutdown shutdownFn = nullptr;
    };

    PluginHost() = default;

    bool loaded_ = false;
    EdpeHostApi hostApi_{};
    std::vector<LoadedPlugin> plugins_;
};

}  // namespace edpe
