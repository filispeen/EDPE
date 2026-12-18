#pragma once

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

namespace edpe::mod_compat {

enum class ChainD3D11Mode {
    Auto = 0,
    Off = 1,
    CustomPath = 2
};

enum class EdhmCompatMode {
    Auto = 0,
    Force = 1,
    Off = 2
};

struct FileIdentity {
    uint32_t volumeSerial = 0;
    uint32_t indexHigh = 0;
    uint32_t indexLow = 0;
    bool valid = false;

    bool matches(const FileIdentity& other) const noexcept {
        return valid && other.valid &&
               volumeSerial == other.volumeSerial &&
               indexHigh == other.indexHigh &&
               indexLow == other.indexLow;
    }
};

struct ModEcosystemSnapshot {
    bool scanned = false;

    // Proxy chaining state
    bool dxgiChained = false;
    bool dxgiReShadeEnvSet = false;
    bool dxgiAutoDiscovered = false;
    std::string dxgiChainTarget;

    bool d3d11Chained = false;
    bool d3d11FallbackTriggered = false;
    std::string d3d11ChainTarget;

    // Detected third-party tools / injectors
    bool edhmDetected = false;
    bool d3dxIniPresent = false;
    bool d3dxIniProxyLoopRisk = false;
    uint32_t d3dxShaderOverrideCount = 0;

    bool reShadeDetected = false;
    bool specialKDetected = false;
    bool rtssDetected = false;
    bool steamOverlayDetected = false;
    bool discordOverlayDetected = false;
    bool nvidiaOverlayDetected = false;
    bool amdOverlayDetected = false;
    bool renderDocDetected = false;
    bool localNvapiDetected = false;
    bool systemNvapiPinned = false;

    // Linux / Proton environment layers
    bool isWineOrProton = false;
    bool mangoHudActive = false;
    bool vkBasaltActive = false;
    bool gamescopeActive = false;
    bool dxvkVendorSpoofDisabled = false;

    // HUD compatibility state (populated in 19.2/19.3)
    EdhmCompatMode edhmCompatMode = EdhmCompatMode::Auto;
    bool edhmTier1Active = false;
    bool structuralHudMatchEnabled = true;
};

struct ConflictPolicyInput {
    bool fgActive = false;
    bool frameLimiterActive = false;
    bool latencyBackendActive = false;
    bool flipModelRequested = false;
    bool chainedDxgiActive = false;
};

struct ConflictPolicyResult {
    bool standDownFlipModel = false;
    bool standDownWaitableSwapChain = false;
    bool warnExternalFpsLimiter = false;
    bool warnSpecialKWithFg = false;
    bool infoReShadePausedByFg = false;
    bool infoLocalNvapiPinned = false;
};

inline std::string trimAscii(std::string_view s) {
    size_t start = 0;
    while (start < s.size() && std::isspace(static_cast<unsigned char>(s[start]))) {
        ++start;
    }
    size_t end = s.size();
    while (end > start && std::isspace(static_cast<unsigned char>(s[end - 1]))) {
        --end;
    }
    return std::string(s.substr(start, end - start));
}

inline std::string toLowerAscii(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (unsigned char c : s) {
        out.push_back(static_cast<char>(std::tolower(c)));
    }
    return out;
}

inline std::string normalizePathForCompare(std::string_view raw) {
    std::string s = trimAscii(raw);
    if (s.size() >= 2 && ((s.front() == '"' && s.back() == '"') || (s.front() == '\'' && s.back() == '\''))) {
        s = trimAscii(std::string_view(s).substr(1, s.size() - 2));
    }
    std::string out;
    out.reserve(s.size());
    bool prevSlash = false;
    for (unsigned char c : s) {
        char ch = (c == '/') ? '\\' : static_cast<char>(std::tolower(c));
        if (ch == '\\') {
            // Preserve leading UNC double backslash if present
            if (prevSlash && out.size() > 1) {
                continue;
            }
            prevSlash = true;
        } else {
            prevSlash = false;
        }
        out.push_back(ch);
    }
    while (out.size() > 1 && out.back() == '\\' && !(out.size() == 3 && out[1] == ':')) {
        out.pop_back();
    }
    return out;
}

inline std::string extractFilenameLower(std::string_view path) {
    const std::string norm = normalizePathForCompare(path);
    const size_t pos = norm.find_last_of('\\');
    return (pos == std::string::npos) ? norm : norm.substr(pos + 1);
}

inline std::string extractParentDirNormalized(std::string_view path) {
    const std::string norm = normalizePathForCompare(path);
    const size_t pos = norm.find_last_of('\\');
    if (pos == std::string::npos) return {};
    if (pos == 2 && norm[1] == ':') return norm.substr(0, 3);
    return norm.substr(0, pos);
}

inline bool isSelfChainTarget(std::string_view selfPath,
                              std::string_view candidatePath,
                              const FileIdentity& selfId,
                              const FileIdentity& candidateId) {
    if (selfId.matches(candidateId)) {
        return true;
    }
    const std::string normSelf = normalizePathForCompare(selfPath);
    const std::string normCand = normalizePathForCompare(candidatePath);
    if (!normSelf.empty() && !normCand.empty() && normSelf == normCand) {
        return true;
    }
    return false;
}

inline ChainD3D11Mode parseChainD3D11Setting(std::string_view raw, std::string* outCustomPath = nullptr) {
    if (outCustomPath) outCustomPath->clear();
    const std::string trimmed = trimAscii(raw);
    if (trimmed.empty()) {
        return ChainD3D11Mode::Auto;
    }
    const std::string lower = toLowerAscii(trimmed);
    if (lower == "auto" || lower == "1" || lower == "true") {
        return ChainD3D11Mode::Auto;
    }
    if (lower == "off" || lower == "0" || lower == "false" || lower == "none") {
        return ChainD3D11Mode::Off;
    }
    if (outCustomPath) {
        *outCustomPath = trimmed;
    }
    return ChainD3D11Mode::CustomPath;
}

inline EdhmCompatMode parseEdhmCompatMode(std::string_view raw) {
    const std::string lower = toLowerAscii(trimAscii(raw));
    if (lower == "force" || lower == "on" || lower == "1") {
        return EdhmCompatMode::Force;
    }
    if (lower == "off" || lower == "0" || lower == "false") {
        return EdhmCompatMode::Off;
    }
    return EdhmCompatMode::Auto;
}

inline const char* edhmCompatModeToString(EdhmCompatMode mode) noexcept {
    switch (mode) {
    case EdhmCompatMode::Force: return "Force";
    case EdhmCompatMode::Off:   return "Off";
    default:                    return "Auto";
    }
}

inline bool isKnownReShadeFilename(std::string_view pathOrFilename) {
    const std::string name = extractFilenameLower(pathOrFilename);
    return name.find("reshade") != std::string::npos;
}

inline bool shouldSetReShadeDisableLoadingCheck(bool configEnabled, std::string_view chainPath) {
    return configEnabled && !trimAscii(chainPath).empty();
}

inline std::string selectAutoDiscoverProxyCandidate(const std::vector<std::string>& existingFilenames) {
    static constexpr const char* kCandidates[] = {
        "reshade64.dll",
        "dxgi_reshade.dll"
    };
    for (const char* wanted : kCandidates) {
        for (const auto& entry : existingFilenames) {
            if (extractFilenameLower(entry) == wanted) {
                return entry;
            }
        }
    }
    return {};
}

inline bool isPathUnderDirectory(std::string_view filePath, std::string_view dirPath) {
    const std::string normFile = normalizePathForCompare(filePath);
    const std::string normDir = normalizePathForCompare(dirPath);
    if (normFile.empty() || normDir.empty()) return false;
    if (normFile.size() <= normDir.size()) return false;
    if (normFile.compare(0, normDir.size(), normDir) != 0) return false;
    return normDir.back() == '\\' || normFile[normDir.size()] == '\\';
}

inline void classifyLoadedModules(const std::vector<std::string>& modulePaths,
                                  std::string_view systemDir,
                                  std::string_view gameDir,
                                  ModEcosystemSnapshot& out) {
    for (const auto& modPath : modulePaths) {
        const std::string name = extractFilenameLower(modPath);
        if (name.empty()) continue;

        const bool inSystem = isPathUnderDirectory(modPath, systemDir);
        const bool inGame = isPathUnderDirectory(modPath, gameDir);

        if (name == "d3d11.dll" && !inSystem && inGame) {
            out.edhmDetected = true;
        } else if (name == "nvapi64.dll" && !inSystem) {
            out.localNvapiDetected = true;
        } else if (name == "reshade64.dll" || name == "dxgi_reshade.dll" ||
                   name == "reshade.dll" || name == "d3d11_reshade.dll") {
            out.reShadeDetected = true;
        } else if (name == "specialk64.dll" || name == "specialk32.dll") {
            out.specialKDetected = true;
        } else if (name == "rtsshooks64.dll" || name == "rtsshooks.dll") {
            out.rtssDetected = true;
        } else if (name == "gameoverlayrenderer64.dll" || name == "gameoverlayrenderer.dll") {
            out.steamOverlayDetected = true;
        } else if (name == "discordhook64.dll" || name == "discordhook.dll") {
            out.discordOverlayDetected = true;
        } else if (name == "nvspcap64.dll" || name == "nvcamera64.dll") {
            out.nvidiaOverlayDetected = true;
        } else if (name == "amdihk64.dll") {
            out.amdOverlayDetected = true;
        } else if (name == "renderdoc.dll") {
            out.renderDocDetected = true;
        }
    }
    if (out.dxgiChained && isKnownReShadeFilename(out.dxgiChainTarget)) {
        out.reShadeDetected = true;
    }
}

inline bool isTruthyEnvFlag(std::string_view val) {
    const std::string lower = toLowerAscii(trimAscii(val));
    return lower == "1" || lower == "true" || lower == "yes" || lower == "on";
}

inline void parseLinuxLayerEnv(std::string_view mangohud,
                               std::string_view vkBasalt,
                               std::string_view gamescopeDisplay,
                               std::string_view dxvkConfig,
                               ModEcosystemSnapshot& out) {
    out.mangoHudActive = isTruthyEnvFlag(mangohud);
    out.vkBasaltActive = isTruthyEnvFlag(vkBasalt);
    out.gamescopeActive = !trimAscii(gamescopeDisplay).empty();

    const std::string lowerDxvk = toLowerAscii(dxvkConfig);
    out.dxvkVendorSpoofDisabled =
        (lowerDxvk.find("dxgi.customvendorid=-1") != std::string::npos) ||
        (lowerDxvk.find("dxgi.customvendorid = -1") != std::string::npos);
}

inline ConflictPolicyResult evaluateConflictPolicy(const ModEcosystemSnapshot& snap,
                                                   const ConflictPolicyInput& in) noexcept {
    ConflictPolicyResult res{};
    if (snap.specialKDetected) {
        if (in.flipModelRequested) {
            res.standDownFlipModel = true;
            res.standDownWaitableSwapChain = true;
        }
        if (in.fgActive) {
            res.warnSpecialKWithFg = true;
        }
    }
    if ((snap.rtssDetected || snap.specialKDetected || snap.mangoHudActive) &&
        (in.frameLimiterActive || in.latencyBackendActive || in.fgActive)) {
        res.warnExternalFpsLimiter = true;
    }
    if (snap.reShadeDetected && (snap.dxgiChained || in.chainedDxgiActive) && in.fgActive) {
        res.infoReShadePausedByFg = true;
    }
    if (snap.localNvapiDetected) {
        res.infoLocalNvapiPinned = true;
    }
    return res;
}

struct D3dxIniDiagnostics {
    bool parsed = false;
    bool proxyD3d11Configured = false;
    bool proxyLoopRisk = false;
    std::string proxyD3d11Value;
    uint32_t shaderOverrideCount = 0;
};

inline D3dxIniDiagnostics parseD3dxIniDiagnostics(std::string_view iniContent) {
    D3dxIniDiagnostics diag{};
    diag.parsed = true;
    if (iniContent.size() >= 3 &&
        static_cast<unsigned char>(iniContent[0]) == 0xEF &&
        static_cast<unsigned char>(iniContent[1]) == 0xBB &&
        static_cast<unsigned char>(iniContent[2]) == 0xBF) {
        iniContent.remove_prefix(3);
    }
    bool inSystemSection = false;
    size_t pos = 0;
    while (pos < iniContent.size()) {
        size_t eol = iniContent.find('\n', pos);
        if (eol == std::string_view::npos) {
            eol = iniContent.size();
        }
        std::string_view rawLine = iniContent.substr(pos, eol - pos);
        if (!rawLine.empty() && rawLine.back() == '\r') {
            rawLine.remove_suffix(1);
        }
        pos = (eol < iniContent.size()) ? (eol + 1) : eol;

        std::string line = trimAscii(rawLine);
        if (line.empty() || line[0] == ';' || line[0] == '#') {
            continue;
        }
        if (line.front() == '[') {
            const size_t closeBracket = line.find(']');
            if (closeBracket != std::string::npos) {
                const std::string secLower = toLowerAscii(trimAscii(std::string_view(line).substr(1, closeBracket - 1)));
                inSystemSection = (secLower == "system");
                if (secLower.rfind("shaderoverride", 0) == 0) {
                    ++diag.shaderOverrideCount;
                }
            }
            continue;
        }
        if (inSystemSection) {
            const size_t eq = line.find('=');
            if (eq != std::string::npos) {
                const std::string key = toLowerAscii(trimAscii(std::string_view(line).substr(0, eq)));
                if (key == "proxy_d3d11") {
                    std::string val = trimAscii(std::string_view(line).substr(eq + 1));
                    const size_t semi = val.find(';');
                    if (semi != std::string::npos) {
                        val = trimAscii(std::string_view(val).substr(0, semi));
                    }
                    if (!val.empty()) {
                        diag.proxyD3d11Configured = true;
                        diag.proxyD3d11Value = val;
                        const std::string fname = extractFilenameLower(val);
                        if (fname == "dxgi.dll" || fname == "d3d11.dll" ||
                            fname.find("edpe") != std::string::npos) {
                            diag.proxyLoopRisk = true;
                        }
                    }
                }
            }
        }
    }
    return diag;
}

inline std::string formatModEcosystemLogBlock(const ModEcosystemSnapshot& snap) {
    std::ostringstream oss;
    oss << "--- Mod Ecosystem ---\r\n";

    oss << "Proxy Chain DXGI: ";
    if (snap.dxgiChained && !snap.dxgiChainTarget.empty()) {
        oss << snap.dxgiChainTarget;
        if (snap.dxgiReShadeEnvSet) {
            oss << " (RESHADE_DISABLE_LOADING_CHECK=1)";
        }
        if (snap.dxgiAutoDiscovered) {
            oss << " [auto-discovered]";
        }
    } else {
        oss << "System32\\dxgi.dll (none)";
    }
    oss << "\r\n";

    oss << "Proxy Chain D3D11: ";
    if (snap.d3d11Chained && !snap.d3d11ChainTarget.empty()) {
        oss << snap.d3d11ChainTarget;
        if (snap.edhmDetected || snap.d3dxIniPresent) {
            oss << " (EDHM / 3Dmigoto detected; d3dx.ini=" << (snap.d3dxIniPresent ? "yes" : "no");
            if (snap.d3dxShaderOverrideCount > 0) {
                oss << "; overrides=" << snap.d3dxShaderOverrideCount;
            }
            if (snap.d3dxIniProxyLoopRisk) {
                oss << "; WARN: proxy_d3d11 loop risk";
            }
            oss << ")";
        }
    } else if (snap.d3d11FallbackTriggered) {
        oss << "System32\\d3d11.dll (fail-open fallback)";
    } else if (snap.edhmDetected || snap.d3dxIniPresent) {
        oss << "System32\\d3d11.dll (local d3d11.dll detected, bypassed)";
    } else {
        oss << "System32\\d3d11.dll (none)";
    }
    oss << "\r\n";

    oss << "HUD Compat Mode: " << edhmCompatModeToString(snap.edhmCompatMode);
    if (snap.edhmTier1Active) {
        oss << " (Tier-1 Context-Gated VS Fallback active)";
    }
    if (snap.structuralHudMatchEnabled) {
        oss << " [VIS-04 structural=1]";
    }
    oss << "\r\n";

    oss << "Local NVAPI: ";
    if (snap.localNvapiDetected) {
        oss << "detected (System32\\nvapi64.dll isolation active)";
    } else {
        oss << "none";
    }
    oss << "\r\n";

    std::vector<std::string> overlays;
    if (snap.reShadeDetected) overlays.push_back("ReShade");
    if (snap.specialKDetected) overlays.push_back("SpecialK (warn: disable Flip/FPS cap; unstable with FG)");
    if (snap.rtssDetected) overlays.push_back("RTSS (warn: verify RTSS FPS cap=0)");
    if (snap.steamOverlayDetected) overlays.push_back("Steam");
    if (snap.discordOverlayDetected) overlays.push_back("Discord");
    if (snap.nvidiaOverlayDetected) overlays.push_back("NVIDIA");
    if (snap.amdOverlayDetected) overlays.push_back("AMD");
    if (snap.renderDocDetected) overlays.push_back("RenderDoc");

    oss << "Overlays & Injectors: ";
    if (overlays.empty()) {
        oss << "None";
    } else {
        for (size_t i = 0; i < overlays.size(); ++i) {
            if (i > 0) oss << ", ";
            oss << overlays[i];
        }
    }
    oss << "\r\n";

    if (snap.isWineOrProton || snap.mangoHudActive || snap.vkBasaltActive || snap.gamescopeActive) {
        oss << "Linux Layers: MangoHud=" << (snap.mangoHudActive ? 1 : 0)
            << ", vkBasalt=" << (snap.vkBasaltActive ? 1 : 0)
            << ", Gamescope=" << (snap.gamescopeActive ? 1 : 0);
        if (snap.dxvkVendorSpoofDisabled) {
            oss << ", DXVK_VendorSpoof=Off";
        }
        oss << "\r\n";
    }
    oss << "------------------------------------------------------------\r\n";
    return oss.str();
}

// ReShade's D3D12 backend hardcodes api_version = D3D_FEATURE_LEVEL_12_0 (0xC000),
// while its D3D11 backend reports _orig->GetFeatureLevel(). ReShade's effect cache
// keys compiled .cso blobs solely by `_renderer_id` (not shader model / API).
// When a D3D11 game creates a FL 12_0 (0xC000) device alongside EDPE's D3D12 FG
// presenter, both runtimes collide on the `-49152-` cache prefix: D3D12 writes SM 5.1
// DXBC that ID3D11Device::Create*Shader rejects ("Failed to create graphics pipeline
// for pass 0"). Capping D3D11 requested feature levels to <= 11_1 (0xB100) gives
// D3D11 its own `-45312-` SM 5.0 cache while D3D12 keeps `-49152-` SM 5.1.
constexpr uint32_t kD3DFeatureLevel11_0 = 0xB000u;
constexpr uint32_t kD3DFeatureLevel11_1 = 0xB100u;
constexpr uint32_t kD3DFeatureLevel12_0 = 0xC000u;

inline bool capD3D11FeatureLevelsForReShade(const uint32_t* requested,
                                            size_t count,
                                            bool reShadeActive,
                                            std::vector<uint32_t>& outLevels) {
    outLevels.clear();
    if (!reShadeActive || !requested || count == 0) {
        return false;
    }
    bool hadLevel12 = false;
    outLevels.reserve(count);
    for (size_t i = 0; i < count; ++i) {
        if (requested[i] >= kD3DFeatureLevel12_0) {
            hadLevel12 = true;
        } else {
            outLevels.push_back(requested[i]);
        }
    }
    if (!hadLevel12) {
        outLevels.clear();
        return false;
    }
    if (outLevels.empty()) {
        outLevels.push_back(kD3DFeatureLevel11_1);
        outLevels.push_back(kD3DFeatureLevel11_0);
    }
    return true;
}

} // namespace edpe::mod_compat
