#include "mod_compat_logic.h"

#include <iostream>
#include <string>
#include <vector>

#define EXPECT_TRUE(cond)                                                                \
    do {                                                                                 \
        if (!(cond)) {                                                                   \
            std::cerr << "FAIL at line " << __LINE__ << ": condition false: " #cond "\n";\
            return 1;                                                                    \
        }                                                                                \
    } while (0)

#define EXPECT_FALSE(cond) EXPECT_TRUE(!(cond))

#define EXPECT_EQ(actual, expected)                                                      \
    do {                                                                                 \
        if ((actual) != (expected)) {                                                    \
            std::cerr << "FAIL at line " << __LINE__ << ": mismatch\n";                  \
            return 1;                                                                    \
        }                                                                                \
    } while (0)

int main() {
    using namespace edpe::mod_compat;

    // 1. ChainD3D11Dll config parsing (happy path, empty, whitespace, Off, custom path)
    {
        std::string custom;
        EXPECT_TRUE(parseChainD3D11Setting("", &custom) == ChainD3D11Mode::Auto);
        EXPECT_TRUE(custom.empty());
        EXPECT_TRUE(parseChainD3D11Setting("  Auto  ", &custom) == ChainD3D11Mode::Auto);
        EXPECT_TRUE(parseChainD3D11Setting("1", &custom) == ChainD3D11Mode::Auto);
        EXPECT_TRUE(parseChainD3D11Setting("Off", &custom) == ChainD3D11Mode::Off);
        EXPECT_TRUE(parseChainD3D11Setting("0", &custom) == ChainD3D11Mode::Off);
        EXPECT_TRUE(parseChainD3D11Setting("false", &custom) == ChainD3D11Mode::Off);
        EXPECT_TRUE(parseChainD3D11Setting("  edhm_d3d11.dll  ", &custom) == ChainD3D11Mode::CustomPath);
        EXPECT_EQ(custom, std::string("edhm_d3d11.dll"));
    }

    // 2. EdhmCompatMode parsing & round-trip
    {
        EXPECT_TRUE(parseEdhmCompatMode("") == EdhmCompatMode::Auto);
        EXPECT_TRUE(parseEdhmCompatMode("Auto") == EdhmCompatMode::Auto);
        EXPECT_TRUE(parseEdhmCompatMode("Force") == EdhmCompatMode::Force);
        EXPECT_TRUE(parseEdhmCompatMode("1") == EdhmCompatMode::Force);
        EXPECT_TRUE(parseEdhmCompatMode("Off") == EdhmCompatMode::Off);
        EXPECT_TRUE(parseEdhmCompatMode("0") == EdhmCompatMode::Off);
        EXPECT_EQ(std::string(edhmCompatModeToString(EdhmCompatMode::Auto)), std::string("Auto"));
        EXPECT_EQ(std::string(edhmCompatModeToString(EdhmCompatMode::Force)), std::string("Force"));
        EXPECT_EQ(std::string(edhmCompatModeToString(EdhmCompatMode::Off)), std::string("Off"));
    }

    // 3. Path normalization & pre-load self-chain protection (paths + FileIdentity)
    {
        EXPECT_EQ(normalizePathForCompare("  \"C:/Games//Elite\\dxgi.dll\" "),
                  std::string("c:\\games\\elite\\dxgi.dll"));

        FileIdentity selfId{0x1234ABCDu, 0x0001u, 0x0002u, true};
        FileIdentity sameId{0x1234ABCDu, 0x0001u, 0x0002u, true};
        FileIdentity otherId{0x1234ABCDu, 0x0001u, 0x0003u, true};
        FileIdentity invalidId{};

        // Hardlink/copy with different path name but identical volume+index
        EXPECT_TRUE(isSelfChainTarget(
            "C:\\Games\\Elite\\dxgi.dll", "C:\\Games\\Elite\\dxgi_loop.dll", selfId, sameId));
        // Same canonical path with different slash/case even if FileIdentity unavailable
        EXPECT_TRUE(isSelfChainTarget(
            "C:\\Games\\Elite\\dxgi.dll", "c:/games/elite/DXGI.DLL", invalidId, invalidId));
        // Legitimate ReShade DLL in same directory
        EXPECT_FALSE(isSelfChainTarget(
            "C:\\Games\\Elite\\dxgi.dll", "C:\\Games\\Elite\\ReShade64.dll", selfId, otherId));
    }

    // 4. ReShade env flag & AutoDiscoverProxy priority
    {
        EXPECT_TRUE(shouldSetReShadeDisableLoadingCheck(true, "ReShade64.dll"));
        EXPECT_FALSE(shouldSetReShadeDisableLoadingCheck(false, "ReShade64.dll"));
        EXPECT_FALSE(shouldSetReShadeDisableLoadingCheck(true, "   "));
        EXPECT_TRUE(isKnownReShadeFilename("C:\\Games\\Elite\\dxgi_reshade.dll"));
        EXPECT_FALSE(isKnownReShadeFilename("C:\\Windows\\System32\\dxgi.dll"));

        EXPECT_EQ(selectAutoDiscoverProxyCandidate({"dxgi_reshade.dll", "ReShade64.dll"}),
                  std::string("ReShade64.dll"));
        EXPECT_EQ(selectAutoDiscoverProxyCandidate({"dxgi_reshade.dll"}),
                  std::string("dxgi_reshade.dll"));
        EXPECT_EQ(selectAutoDiscoverProxyCandidate({"d3d11.dll", "nvapi64.dll"}),
                  std::string(""));
    }

    // 5. Module classification (EDHM, ReShade, Special K, RTSS, local nvapi64, overlays)
    {
        ModEcosystemSnapshot snap{};
        const std::vector<std::string> mods = {
            "C:\\Windows\\System32\\d3d11.dll",
            "C:\\Games\\Elite\\d3d11.dll",
            "C:\\Games\\Elite\\nvapi64.dll",
            "C:\\Games\\Elite\\ReShade64.dll",
            "C:\\Program Files\\RTSS\\RTSSHooks64.dll",
            "C:\\Program Files (x86)\\Steam\\GameOverlayRenderer64.dll",
            "C:\\Users\\cmdr\\AppData\\Local\\Discord\\DiscordHook64.dll"
        };
        classifyLoadedModules(mods, "C:\\Windows\\System32", "C:\\Games\\Elite", snap);
        EXPECT_TRUE(snap.edhmDetected);
        EXPECT_TRUE(snap.localNvapiDetected);
        EXPECT_TRUE(snap.reShadeDetected);
        EXPECT_TRUE(snap.rtssDetected);
        EXPECT_TRUE(snap.steamOverlayDetected);
        EXPECT_TRUE(snap.discordOverlayDetected);
        EXPECT_FALSE(snap.specialKDetected);
        EXPECT_FALSE(snap.renderDocDetected);

        // System32 nvapi64.dll must NOT flag localNvapiDetected
        ModEcosystemSnapshot cleanSnap{};
        classifyLoadedModules(
            {"C:\\Windows\\System32\\nvapi64.dll", "C:\\Windows\\System32\\d3d11.dll"},
            "C:\\Windows\\System32", "C:\\Games\\Elite", cleanSnap);
        EXPECT_FALSE(cleanSnap.localNvapiDetected);
        EXPECT_FALSE(cleanSnap.edhmDetected);
    }

    // 6. Linux / Proton env parsing
    {
        ModEcosystemSnapshot snap{};
        snap.isWineOrProton = true;
        parseLinuxLayerEnv("1", "1", "gamescope-0", "dxgi.customVendorId=-1;dxgi.hideAmdGpu=False", snap);
        EXPECT_TRUE(snap.mangoHudActive);
        EXPECT_TRUE(snap.vkBasaltActive);
        EXPECT_TRUE(snap.gamescopeActive);
        EXPECT_TRUE(snap.dxvkVendorSpoofDisabled);
    }

    // 7. Conflict & stand-down policy matrix
    {
        ModEcosystemSnapshot snap{};
        snap.specialKDetected = true;
        snap.rtssDetected = true;
        snap.reShadeDetected = true;
        snap.dxgiChained = true;
        snap.localNvapiDetected = true;

        ConflictPolicyInput in{};
        in.fgActive = true;
        in.frameLimiterActive = true;
        in.flipModelRequested = true;
        in.chainedDxgiActive = true;

        const auto policy = evaluateConflictPolicy(snap, in);
        EXPECT_TRUE(policy.standDownFlipModel);
        EXPECT_TRUE(policy.standDownWaitableSwapChain);
        EXPECT_TRUE(policy.warnExternalFpsLimiter);
        EXPECT_TRUE(policy.warnSpecialKWithFg);
        EXPECT_TRUE(policy.infoReShadePausedByFg);
        EXPECT_TRUE(policy.infoLocalNvapiPinned);
    }

    // 8. Structured Mod Ecosystem log formatting
    {
        ModEcosystemSnapshot snap{};
        snap.dxgiChained = true;
        snap.dxgiChainTarget = "ReShade64.dll";
        snap.dxgiReShadeEnvSet = true;
        snap.d3d11Chained = true;
        snap.d3d11ChainTarget = "d3d11.dll";
        snap.edhmDetected = true;
        snap.d3dxIniPresent = true;
        snap.localNvapiDetected = true;
        snap.rtssDetected = true;
        snap.isWineOrProton = true;
        snap.vkBasaltActive = true;

        const std::string logBlock = formatModEcosystemLogBlock(snap);
        EXPECT_TRUE(logBlock.find("--- Mod Ecosystem ---") != std::string::npos);
        EXPECT_TRUE(logBlock.find("Proxy Chain DXGI: ReShade64.dll (RESHADE_DISABLE_LOADING_CHECK=1)") != std::string::npos);
        EXPECT_TRUE(logBlock.find("Proxy Chain D3D11: d3d11.dll (EDHM / 3Dmigoto detected; d3dx.ini=yes)") != std::string::npos);
        EXPECT_TRUE(logBlock.find("Local NVAPI: detected") != std::string::npos);
        EXPECT_TRUE(logBlock.find("Linux Layers: MangoHud=0, vkBasalt=1, Gamescope=0") != std::string::npos);
        EXPECT_TRUE(logBlock.find("------------------------------------------------------------") != std::string::npos);
    }

    // 7. Phase 19.3: Read-only d3dx.ini diagnostics parser
    {
        const char* cleanIni =
            "; 3Dmigoto EDHM config\n"
            "[System]\n"
            "; proxy_d3d11 = dxgi.dll\n"
            "[ShaderOverrideCockpit]\n"
            "hash = 12345678\n"
            "[ShaderOverrideRadar]\n"
            "hash = 87654321\n";
        const auto d1 = parseD3dxIniDiagnostics(cleanIni);
        EXPECT_TRUE(d1.parsed);
        EXPECT_FALSE(d1.proxyD3d11Configured);
        EXPECT_FALSE(d1.proxyLoopRisk);
        EXPECT_TRUE(d1.shaderOverrideCount == 2);

        const char* loopIni =
            "[System]\n"
            "proxy_d3d11 = edpe_d3d11.dll ; loop risk\n"
            "[ShaderOverride1]\n";
        const auto d2 = parseD3dxIniDiagnostics(loopIni);
        EXPECT_TRUE(d2.proxyD3d11Configured);
        EXPECT_TRUE(d2.proxyLoopRisk);
        EXPECT_TRUE(d2.shaderOverrideCount == 1);

        const char* benignIni =
            "[System]\n"
            "proxy_d3d11 = custom_helper.dll\n";
        const auto d3 = parseD3dxIniDiagnostics(benignIni);
        EXPECT_TRUE(d3.proxyD3d11Configured);
        EXPECT_FALSE(d3.proxyLoopRisk);

        const char* bomIni =
            "\xEF\xBB\xBF[System]\n"
            "proxy_d3d11 = dxgi.dll\n";
        const auto d4 = parseD3dxIniDiagnostics(bomIni);
        EXPECT_TRUE(d4.proxyD3d11Configured);
        EXPECT_TRUE(d4.proxyLoopRisk);
    }

    // 9. ReShade D3D11/D3D12 shader cache isolation (cap D3D11 FL 12_0 -> 11_1)
    {
        const uint32_t eliteLevels[] = { kD3DFeatureLevel12_0, kD3DFeatureLevel11_1, kD3DFeatureLevel11_0 };
        std::vector<uint32_t> out;

        EXPECT_FALSE(capD3D11FeatureLevelsForReShade(eliteLevels, 3, false, out));
        EXPECT_TRUE(out.empty());

        EXPECT_TRUE(capD3D11FeatureLevelsForReShade(eliteLevels, 3, true, out));
        EXPECT_TRUE(out.size() == 2);
        EXPECT_TRUE(out[0] == kD3DFeatureLevel11_1);
        EXPECT_TRUE(out[1] == kD3DFeatureLevel11_0);

        const uint32_t only12[] = { 0xC100u, kD3DFeatureLevel12_0 };
        EXPECT_TRUE(capD3D11FeatureLevelsForReShade(only12, 2, true, out));
        EXPECT_TRUE(out.size() == 2);
        EXPECT_TRUE(out[0] == kD3DFeatureLevel11_1);
        EXPECT_TRUE(out[1] == kD3DFeatureLevel11_0);

        const uint32_t already11[] = { kD3DFeatureLevel11_1, kD3DFeatureLevel11_0 };
        EXPECT_FALSE(capD3D11FeatureLevelsForReShade(already11, 2, true, out));
        EXPECT_TRUE(out.empty());

        EXPECT_FALSE(capD3D11FeatureLevelsForReShade(nullptr, 0, true, out));
        EXPECT_TRUE(out.empty());
    }

    std::cout << "All proxy_chaining_test checks passed successfully\n";
    return 0;
}
