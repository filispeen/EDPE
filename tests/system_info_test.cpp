#include "system_info.h"

#include <d3dcommon.h>
#include <cstdio>
#include <cstring>
#include <iostream>
#include <string>

#define EXPECT_EQ(actual, expected)                                                      \
    do {                                                                                 \
        if ((actual) != (expected)) {                                                    \
            std::cerr << "FAIL at line " << __LINE__ << ": got '" << (actual)            \
                      << "', expected '" << (expected) << "'\n";                         \
            return 1;                                                                    \
        }                                                                                \
    } while (0)

#define EXPECT_TRUE(cond)                                                                \
    do {                                                                                 \
        if (!(cond)) {                                                                   \
            std::cerr << "FAIL at line " << __LINE__ << ": condition false: " #cond "\n";\
            return 1;                                                                    \
        }                                                                                \
    } while (0)

int main() {
    // 1. Proton name extraction from STEAM_COMPAT_TOOL_PATHS
    EXPECT_EQ(
        edpe::extractProtonNameFromCompatPaths(
            "/home/cmdr/.steam/root/compatibilitytools.d/GE-Proton9-20:/home/cmdr/.steam/root/steamapps/common/SteamLinuxRuntime_sniper"),
        std::string("GE-Proton9-20"));
    EXPECT_EQ(
        edpe::extractProtonNameFromCompatPaths(
            "/mnt/games/SteamLibrary/steamapps/common/Proton - Experimental/"),
        std::string("Proton - Experimental"));
    EXPECT_EQ(
        edpe::extractProtonNameFromCompatPaths(
            "Z:\\home\\user\\.steam\\common\\SteamLinuxRuntime_sniper"),
        std::string(""));
    EXPECT_EQ(edpe::extractProtonNameFromCompatPaths(nullptr), std::string(""));

    // 2. NVIDIA WDDM -> user-facing driver version conversion
    EXPECT_EQ(edpe::formatNvidiaUserDriverVersion(32, 0, 15, 6636), std::string("566.36"));
    EXPECT_EQ(edpe::formatNvidiaUserDriverVersion(31, 0, 15, 5123), std::string("551.23"));
    EXPECT_EQ(edpe::formatNvidiaUserDriverVersion(32, 0, 15, 105), std::string("501.05"));
    EXPECT_EQ(edpe::formatNvidiaUserDriverVersion(32, 0, 9, 1000), std::string(""));

    // 3. OS version formatting (Windows 10 vs Windows 11 build threshold)
    char osBuf[128] = {};
    edpe::formatOsVersionString(10, 0, 19045, osBuf, sizeof(osBuf));
    EXPECT_EQ(std::string(osBuf), std::string("Windows 10 10.0 (Build 19045)"));
    edpe::formatOsVersionString(10, 0, 26100, osBuf, sizeof(osBuf));
    EXPECT_EQ(std::string(osBuf), std::string("Windows 11 10.0 (Build 26100)"));

    // 4. Feature level formatting
    EXPECT_EQ(std::string(edpe::formatFeatureLevel(D3D_FEATURE_LEVEL_11_0)), std::string("11_0"));
    EXPECT_EQ(std::string(edpe::formatFeatureLevel(D3D_FEATURE_LEVEL_11_1)), std::string("11_1"));
    EXPECT_EQ(std::string(edpe::formatFeatureLevel(0)), std::string("Unknown"));

    // 5. Phase 1 live snapshot + formatters
    edpe::initSystemInfo(nullptr);
    const auto& info = edpe::getSystemInfo();
    EXPECT_TRUE(info.initialized);
    EXPECT_TRUE(info.pid != 0);
    EXPECT_TRUE(info.cpuThreads > 0);
    EXPECT_TRUE(info.ramTotalMB > 0);
    EXPECT_TRUE(info.osVersion[0] != '\0');
    EXPECT_TRUE(info.runtime[0] != '\0');
    EXPECT_TRUE(info.cpuName[0] != '\0');

    char header[2048] = {};
    const size_t hLen = edpe::formatLogSessionHeader(header, sizeof(header));
    EXPECT_TRUE(hLen > 0);
    const std::string headerStr(header);
    EXPECT_TRUE(headerStr.find("EDPE Session Start") != std::string::npos);
    EXPECT_TRUE(headerStr.find("  Build:   ") != std::string::npos);
    EXPECT_TRUE(headerStr.find("  OS:      ") != std::string::npos);
    EXPECT_TRUE(headerStr.find("  Runtime: ") != std::string::npos);
    EXPECT_TRUE(headerStr.find("  CPU:     ") != std::string::npos);
    EXPECT_TRUE(headerStr.find("  RAM:     ") != std::string::npos);

    char crashSec[2048] = {};
    const size_t cLen = edpe::formatCrashSystemSection(crashSec, sizeof(crashSec));
    EXPECT_TRUE(cLen > 0);
    const std::string crashStr(crashSec);
    EXPECT_TRUE(crashStr.find("--- System & Hardware ---") != std::string::npos);
    EXPECT_TRUE(crashStr.find("OS Version:") != std::string::npos);
    EXPECT_TRUE(crashStr.find("Runtime:") != std::string::npos);
    EXPECT_TRUE(crashStr.find("CPU:") != std::string::npos);
    EXPECT_TRUE(crashStr.find("RAM:") != std::string::npos);
    EXPECT_TRUE(crashStr.find("D3D11:") != std::string::npos);

    std::cout << "All system_info checks passed successfully\n";
    return 0;
}
