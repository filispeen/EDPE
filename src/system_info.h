#pragma once

#include <windows.h>
#include <cstddef>
#include <cstdint>
#include <string>

struct ID3D11Device;
struct IDXGISwapChain;

namespace edpe {

struct SystemInfoSnapshot {
    bool initialized = false;
    bool gpuInitialized = false;
    bool isWine = false;
    bool isProton = false;
    bool vendorSpoofed = false;
    bool dxvkAmdVendorSpoofed = false;

    DWORD pid = 0;
    uint32_t cpuThreads = 0;
    uint64_t ramTotalMB = 0;
    uint64_t ramAvailMB = 0;
    uint32_t pciVendorId = 0;
    uint32_t pciDeviceId = 0;
    uint64_t vramMB = 0;

    char buildSummary[256] = {};
    char processName[128] = {};
    char moduleName[64] = {};
    char osVersion[128] = {};
    char runtime[256] = {};
    char protonEnv[512] = {};
    char cpuName[128] = {};
    char gpuName[128] = {};
    char gpuVendor[32] = {};
    char driverVersion[96] = {};
    char featureLevel[32] = {};
    char renderDocStatus[48] = {};
};

// Phase 1 (loader-lock safe): captures build, OS, Wine/Proton, CPU, RAM, and registers
// the edpe.log session header provider. Safe to call multiple times (idempotent).
void initSystemInfo(HMODULE selfModule = nullptr);

// Phase 2 (call outside loader lock, after D3D11 device/swapchain creation):
// populates GPU, driver, VRAM, feature level, and logs the GPU summary block once.
void updateSystemGpuInfoFromDevice(ID3D11Device* device);
void updateSystemGpuInfo(IDXGISwapChain* swapChain);

const SystemInfoSnapshot& getSystemInfo();

// Formatting helpers (zero dynamic allocation, safe inside crash handlers).
size_t formatLogSessionHeader(char* buf, size_t cap);
size_t formatLogGpuBlock(char* buf, size_t cap);
size_t formatCrashSystemSection(char* buf, size_t cap);

// Pure helpers exposed for unit testing.
std::string extractProtonNameFromCompatPaths(const char* compatPaths);
std::string formatNvidiaUserDriverVersion(uint16_t hiHi, uint16_t hiLo, uint16_t loHi, uint16_t loLo);
const char* formatFeatureLevel(uint32_t featureLevel);
void formatOsVersionString(uint32_t major, uint32_t minor, uint32_t build, char* out, size_t cap);

} // namespace edpe
