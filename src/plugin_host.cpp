#include "plugin_host.h"

#ifdef _WIN32
#include "log.h"
#include <imgui.h>
#include <windows.h>
#endif

#include <filesystem>
#include <string>

namespace edpe {
namespace {

#ifdef _WIN32
void PluginLogBridge(const char* pluginName, const char* msg) {
    if (!msg) {
        return;
    }
    const std::string combined =
        std::string("EDPE Plugin [") + (pluginName ? pluginName : "unknown") + "]: " + msg;
    int wideLen = ::MultiByteToWideChar(CP_UTF8, 0, combined.c_str(), -1, nullptr, 0);
    if (wideLen > 0) {
        std::wstring wmsg(static_cast<std::size_t>(wideLen - 1), L'\0');
        ::MultiByteToWideChar(CP_UTF8, 0, combined.c_str(), -1, wmsg.data(), wideLen);
        EdpeLog(wmsg.c_str());
    }
}

std::filesystem::path GetPluginDirectory() {
    wchar_t modulePath[MAX_PATH]{};
    HMODULE self = nullptr;
    if (::GetModuleHandleExW(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCWSTR>(&GetPluginDirectory), &self) &&
        ::GetModuleFileNameW(self, modulePath, MAX_PATH) > 0) {
        return std::filesystem::path(modulePath).parent_path() / L"edpe_plugins";
    }
    return std::filesystem::path(L"edpe_plugins");
}
#endif

}  // namespace

PluginHost& PluginHost::instance() {
    static PluginHost s_instance;
    return s_instance;
}

void PluginHost::loadAll(void* imguiContext) {
    if (loaded_) {
        return;
    }
    loaded_ = true;

#ifdef _WIN32
    hostApi_.abiVersion = EDPE_PLUGIN_ABI_VERSION;
    hostApi_.imguiContext = imguiContext;
    hostApi_.logFn = &PluginLogBridge;

    const std::filesystem::path dir = GetPluginDirectory();
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    if (!std::filesystem::exists(dir, ec) || !std::filesystem::is_directory(dir, ec)) {
        return;
    }

    for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
        if (!entry.is_regular_file(ec)) {
            continue;
        }
        const auto ext = entry.path().extension().wstring();
        if (_wcsicmp(ext.c_str(), L".dll") != 0) {
            continue;
        }

        HMODULE mod = ::LoadLibraryW(entry.path().c_str());
        if (!mod) {
            EdpeLog((L"EDPE PluginHost: LoadLibraryW failed for " + entry.path().filename().wstring()).c_str());
            continue;
        }

        auto getInfo = reinterpret_cast<PFN_EdpePlugin_GetInfo>(
            ::GetProcAddress(mod, "EdpePlugin_GetInfo"));
        auto initFn = reinterpret_cast<PFN_EdpePlugin_Init>(
            ::GetProcAddress(mod, "EdpePlugin_Init"));
        auto onImGui = reinterpret_cast<PFN_EdpePlugin_OnImGui>(
            ::GetProcAddress(mod, "EdpePlugin_OnImGuiTab"));
        auto shutdownFn = reinterpret_cast<PFN_EdpePlugin_Shutdown>(
            ::GetProcAddress(mod, "EdpePlugin_Shutdown"));

        EdpePluginInfo info{};
        if (!getInfo || !initFn || !getInfo(&info) || !ValidatePluginInfo(info)) {
            EdpeLog((L"EDPE PluginHost: skipping incompatible plugin (missing exports or ABI mismatch): " +
                     entry.path().filename().wstring())
                        .c_str());
            ::FreeLibrary(mod);
            continue;
        }

        if (!initFn(&hostApi_)) {
            EdpeLog((L"EDPE PluginHost: EdpePlugin_Init returned false for " +
                     entry.path().filename().wstring())
                        .c_str());
            ::FreeLibrary(mod);
            continue;
        }

        LoadedPlugin loaded{};
        loaded.moduleHandle = mod;
        loaded.name = info.name;
        loaded.version = info.version;
        loaded.onImGuiTab = onImGui;
        loaded.shutdownFn = shutdownFn;
        plugins_.push_back(std::move(loaded));

        PluginLogBridge(info.name, "loaded cleanly via EDPE PluginHost");
    }
#else
    (void)imguiContext;
#endif
}

void PluginHost::renderImGuiTabs() {
#ifdef _WIN32
    bool anyTab = false;
    for (const auto& p : plugins_) {
        if (p.onImGuiTab) {
            anyTab = true;
            break;
        }
    }
    if (!anyTab) {
        return;
    }

    ImGui::Separator();
    if (ImGui::CollapsingHeader("Plugins")) {
        for (const auto& p : plugins_) {
            if (!p.onImGuiTab) {
                continue;
            }
            const std::string label = p.name + " v" + p.version;
            if (ImGui::TreeNode(label.c_str())) {
                p.onImGuiTab();
                ImGui::TreePop();
            }
        }
    }
#endif
}

void PluginHost::shutdownAll(bool safeToUnload) {
    for (auto it = plugins_.rbegin(); it != plugins_.rend(); ++it) {
        if (it->shutdownFn) {
            it->shutdownFn();
        }
#ifdef _WIN32
        if (safeToUnload && it->moduleHandle) {
            ::FreeLibrary(static_cast<HMODULE>(it->moduleHandle));
        }
#else
        (void)safeToUnload;
#endif
    }
    plugins_.clear();
    loaded_ = false;
}

}  // namespace edpe
