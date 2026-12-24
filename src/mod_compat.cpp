#include "mod_compat.h"

#include "log.h"
#include "system_dll.h"

#include <atomic>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <tlhelp32.h>
#include <vector>

namespace edpe::mod_compat {
namespace {

std::mutex g_mutex;
ModEcosystemSnapshot g_snapshot{};
std::atomic<bool> g_logged_once{false};
std::atomic<bool> g_edhm_detected_fast{false};

std::string wideToUtf8(const std::wstring& ws) {
    if (ws.empty()) return {};
    const int needed = WideCharToMultiByte(
        CP_UTF8, 0, ws.c_str(), static_cast<int>(ws.size()), nullptr, 0, nullptr, nullptr);
    if (needed <= 0) return {};
    std::string out(static_cast<size_t>(needed), '\0');
    WideCharToMultiByte(
        CP_UTF8, 0, ws.c_str(), static_cast<int>(ws.size()), out.data(), needed, nullptr, nullptr);
    return out;
}

std::wstring utf8ToWide(const std::string& s) {
    if (s.empty()) return {};
    const int needed = MultiByteToWideChar(
        CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), nullptr, 0);
    if (needed <= 0) return {};
    std::wstring out(static_cast<size_t>(needed), L'\0');
    MultiByteToWideChar(
        CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), out.data(), needed);
    return out;
}

std::string readEnvUtf8(const wchar_t* name) {
    wchar_t buf[512]{};
    const DWORD len = GetEnvironmentVariableW(
        name, buf, static_cast<DWORD>(sizeof(buf) / sizeof(buf[0])));
    if (len == 0 || len >= sizeof(buf) / sizeof(buf[0])) return {};
    return wideToUtf8(std::wstring(buf, len));
}

std::wstring getGameDirectoryW() {
    wchar_t exePath[MAX_PATH]{};
    const DWORD len = GetModuleFileNameW(nullptr, exePath, MAX_PATH);
    if (len == 0 || len >= MAX_PATH) return {};
    return std::filesystem::path(exePath).parent_path().wstring();
}

std::wstring getSystemDirectoryW() {
    wchar_t sysDir[MAX_PATH]{};
    const UINT len = GetSystemDirectoryW(sysDir, MAX_PATH);
    if (len == 0 || len >= MAX_PATH) return {};
    return std::wstring(sysDir, len);
}

} // namespace

void recordDxgiChain(bool chained, const std::wstring& targetPath, bool reShadeEnvSet, bool autoDiscovered) {
    std::lock_guard<std::mutex> lock(g_mutex);
    g_snapshot.dxgiChained = chained;
    g_snapshot.dxgiChainTarget = wideToUtf8(targetPath);
    g_snapshot.dxgiReShadeEnvSet = reShadeEnvSet;
    g_snapshot.dxgiAutoDiscovered = autoDiscovered;
    if (chained && isKnownReShadeFilename(g_snapshot.dxgiChainTarget)) {
        g_snapshot.reShadeDetected = true;
    }
}

void recordD3D11Chain(bool chained, const std::wstring& targetPath, bool fallbackTriggered) {
    std::lock_guard<std::mutex> lock(g_mutex);
    g_snapshot.d3d11Chained = chained;
    g_snapshot.d3d11ChainTarget = wideToUtf8(targetPath);
    g_snapshot.d3d11FallbackTriggered = fallbackTriggered;
}

void recordHudCompatState(EdhmCompatMode mode, bool tier1Active, bool structuralHudMatch) {
    std::lock_guard<std::mutex> lock(g_mutex);
    g_snapshot.edhmCompatMode = mode;
    g_snapshot.edhmTier1Active = tier1Active;
    g_snapshot.structuralHudMatchEnabled = structuralHudMatch;
}

void scanRuntimeEcosystem(bool isWineOrProton) {
    const std::string sysDir = wideToUtf8(getSystemDirectoryW());
    const std::string gameDir = wideToUtf8(getGameDirectoryW());

    std::vector<std::string> modulePaths;
    HANDLE snap = INVALID_HANDLE_VALUE;
    for (int attempt = 0; attempt < 3; ++attempt) {
        snap = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32, GetCurrentProcessId());
        if (snap != INVALID_HANDLE_VALUE || GetLastError() != ERROR_BAD_LENGTH) break;
    }
    if (snap != INVALID_HANDLE_VALUE) {
        MODULEENTRY32W me{};
        me.dwSize = sizeof(me);
        if (Module32FirstW(snap, &me)) {
            do {
                if (me.szExePath[0] != L'\0') {
                    modulePaths.push_back(wideToUtf8(me.szExePath));
                }
            } while (Module32NextW(snap, &me));
        }
        CloseHandle(snap);
    }

    bool d3dxPresent = false;
    bool shaderFixesPresent = false;
    D3dxIniDiagnostics d3dxDiag{};
    const std::wstring gameDirW = getGameDirectoryW();
    if (!gameDirW.empty()) {
        std::error_code ec;
        const std::filesystem::path d3dxPath = std::filesystem::path(gameDirW) / L"d3dx.ini";
        d3dxPresent = std::filesystem::is_regular_file(d3dxPath, ec) && !ec;
        ec.clear();
        const std::filesystem::path sfPath = std::filesystem::path(gameDirW) / L"ShaderFixes";
        shaderFixesPresent = std::filesystem::is_directory(sfPath, ec) && !ec;
        if (d3dxPresent) {
            std::ifstream ifs(d3dxPath, std::ios::binary);
            if (ifs) {
                constexpr size_t kMaxReadBytes = 512u * 1024u;
                std::string content(kMaxReadBytes, '\0');
                ifs.read(content.data(), static_cast<std::streamsize>(kMaxReadBytes));
                content.resize(static_cast<size_t>(ifs.gcount()));
                d3dxDiag = parseD3dxIniDiagnostics(content);
            }
        }
    }

    const std::string mangohud = readEnvUtf8(L"MANGOHUD");
    const std::string vkBasalt = readEnvUtf8(L"ENABLE_VKBASALT");
    const std::string gamescope = readEnvUtf8(L"GAMESCOPE_WAYLAND_DISPLAY");
    const std::string dxvkCfg = readEnvUtf8(L"DXVK_CONFIG");

    std::lock_guard<std::mutex> lock(g_mutex);
    g_snapshot.scanned = true;
    g_snapshot.isWineOrProton = isWineOrProton;
    g_snapshot.d3dxIniPresent = d3dxPresent;
    g_snapshot.d3dxIniProxyLoopRisk = d3dxDiag.proxyLoopRisk;
    g_snapshot.d3dxShaderOverrideCount = d3dxDiag.shaderOverrideCount;
    if (d3dxPresent || shaderFixesPresent) {
        g_snapshot.edhmDetected = true;
    }
    classifyLoadedModules(modulePaths, sysDir, gameDir, g_snapshot);
    parseLinuxLayerEnv(mangohud, vkBasalt, gamescope, dxvkCfg, g_snapshot);
    g_edhm_detected_fast.store(g_snapshot.edhmDetected, std::memory_order_release);
}

void logModEcosystemOnce() {
    if (g_logged_once.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    const ModEcosystemSnapshot snap = getSnapshot();
    const std::string block = formatModEcosystemLogBlock(snap);
    if (!block.empty()) {
        EdpeLogWriteRaw(block.c_str());
    }
}

ModEcosystemSnapshot getSnapshot() {
    std::lock_guard<std::mutex> lock(g_mutex);
    return g_snapshot;
}

HMODULE loadSystemNvapi64() {
    HMODULE mod = LoadSystemDll(L"nvapi64.dll");
    if (mod) {
        bool localDetected = false;
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            g_snapshot.systemNvapiPinned = true;
            localDetected = g_snapshot.localNvapiDetected;
        }
        if (localDetected) {
            static std::atomic<bool> s_logged_nvapi_pin{false};
            if (!s_logged_nvapi_pin.exchange(true, std::memory_order_acq_rel)) {
                EdpeLog(L"EDPE: detected local nvapi64.dll (3Dmigoto/EDHM); pinned NVAPI to System32\\nvapi64.dll");
            }
        }
    }
    return mod;
}

bool shouldStandDownFlipModel(bool flipModelRequested) {
    const ModEcosystemSnapshot snap = getSnapshot();
    ConflictPolicyInput in{};
    in.flipModelRequested = flipModelRequested;
    return evaluateConflictPolicy(snap, in).standDownFlipModel;
}

bool isLocalNvapiDetected() {
    std::lock_guard<std::mutex> lock(g_mutex);
    return g_snapshot.localNvapiDetected;
}

bool isEdhmDetectedFast() noexcept {
    return g_edhm_detected_fast.load(std::memory_order_acquire);
}

std::wstring discoverProxyDllInGameDir() {
    const std::wstring gameDir = getGameDirectoryW();
    if (gameDir.empty()) return {};

    std::vector<std::string> found;
    static constexpr const wchar_t* kProbeNames[] = {
        L"ReShade64.dll",
        L"dxgi_reshade.dll"
    };
    std::error_code ec;
    for (const wchar_t* name : kProbeNames) {
        const std::filesystem::path p = std::filesystem::path(gameDir) / name;
        if (std::filesystem::is_regular_file(p, ec) && !ec) {
            found.push_back(wideToUtf8(name));
        }
    }
    const std::string chosen = selectAutoDiscoverProxyCandidate(found);
    return utf8ToWide(chosen);
}

} // namespace edpe::mod_compat
