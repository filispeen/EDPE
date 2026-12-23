// Offline test for the developer test module (tools/test_module): loads the freshly built
// edpe_debug.dll and parses a fixture self-test report through its exported
// EdpeDebugParseReport. No GPU, no game session, no desktop: the fixture is a real report body
// trimmed to representative lines (PASS with gpu, SKIP without gpu, stress block with switches).
// Exits non-zero on the first failure; prints one line per case. Built by CMake target
// test_module_report_test (only under -DEDPE_BUILD_TEST_MODULE=ON).
#include "edpe_debug_api.h"

#include <cstdio>
#include <cstring>
#include <windows.h>

namespace {

int g_fail = 0;

void check(bool ok, const char* what) {
    std::printf("%s  %s\n", ok ? "ok  " : "FAIL", what);
    if (!ok) ++g_fail;
}

// Representative block lines, copied from a real report (the writer lives in test_module.cpp;
// the parser lives beside it, so this fixture pins the contract between them).
const char* kReport =
    "EDPE self-test  2026-12-09 12:41:11\n"
    "build: perf/fsr4-memo-on-45@a0af653\n"
    "mode: 4 (Performance)  sharpness: 0.00  render 1920x1080 -> output 3840x2160\n"
    "settings: warm=120 hold=600 rounds=2 stress=on\n"
    "\n"
    "Summary (mean of per-block median frame time; spread = max-min across rounds, a drift indicator)\n"
    "  Bypass (no reconstruction)   mean 2.46 ms  spread 0.46 ms  p99 3.20 ms  gpu 1.86 ms  (2 blocks)\n"
    "\n"
    "Blocks\n"
    "SKIP  NVIDIA DLSS                            frames=0 median=0.00 ms p99=0.00 ms max=0.00 ms gpu=0.00 ms switches=0\n"
    "      unavailable: NVIDIA DLSS unavailable: detected AMD GPU; skipping NGX init\n"
    "PASS  R1 Bypass (no reconstruction)          frames=600 median=2.23 ms p99=2.97 ms max=48.40 ms gpu=3.08 ms switches=0\n"
    "PASS  R1 AMD FSR 4.1.2                       frames=600 median=5.73 ms p99=11.64 ms max=60.46 ms gpu=2.87 ms switches=0\n"
    "PASS  switch stress (FSR 3.1.2 <-> 4.1.2)    frames=600 median=3.04 ms p99=102.71 ms max=108.15 ms gpu=0.96 ms switches=60\n"
    // Long-name SKIP row: the parser must keep a 140+ char label whole (regression: fixed buffers truncated mid-object).
    "SKIP  AMD FSR unavailable: host refused the switch: backend or mode unsupported (\"quoted\", back\\slash, 1234567890abcdefghijklmnopqrstuvwxyz) frames=0 median=0.00 ms p99=0.00 ms max=0.00 ms switches=0\n"
    // Unsigned-domain pin: frames > INT_MAX must survive the %u producer/consumer round trip intact.
    "PASS  R2 unsigned domain pin                 frames=4294967295 median=1.00 ms p99=1.50 ms max=2.00 ms gpu=0.50 ms switches=0\n";

int run(HMODULE dll) {
    const auto parse = reinterpret_cast<EdpeDebugParseReportFn>(GetProcAddress(dll, EDPE_DEBUG_PARSE_REPORT_NAME));
    check(parse != nullptr, "EdpeDebugParseReport is exported");
    if (!parse) return 1;

    EdpeDebugBlockStat blocks[8]{};
    const int n = parse(kReport, blocks, 8);
    if (n != 6) {
        std::printf("FAIL  expected 6 blocks, got %d\n", n);
        for (int i = 0; i < n && i < 8; ++i) {
            std::printf("      [%d] status=%d frames=%llu median=%.2f gpu=%.2f switches=%u name='%s'\n",
                       i, blocks[i].status, blocks[i].frames, blocks[i].medianMs, blocks[i].gpuMs,
                       blocks[i].switches, blocks[i].name);
        }
    } else {
        check(true, "parses the six block lines (summary/continuation lines are skipped)");
        check(blocks[0].status == 2 && blocks[0].frames == 0, "SKIP block: status SKIP, zero frames");
        check(strcmp(blocks[0].name, "NVIDIA DLSS") == 0, "SKIP block: name 'NVIDIA DLSS'");
        // r10 :40: the first SKIP row carries gpu=0.00, so gpuMs must pin 0.0 — the -1 absent-field
        // sentinel is pinned separately at the long-name SKIP row below.
        check(blocks[0].gpuMs == 0.0, "SKIP block: gpu=0.00 parses to 0.0, not the -1 absent sentinel");
        check(blocks[1].status == 0 && blocks[1].frames == 600, "PASS block: status PASS, 600 frames");
        check(blocks[1].medianMs > 2.22 && blocks[1].medianMs < 2.24, "PASS block: median 2.23");
        check(strcmp(blocks[1].name, "R1 Bypass (no reconstruction)") == 0, "PASS block: name with parentheses");
        check(blocks[2].gpuMs > 2.86 && blocks[2].gpuMs < 2.88, "FSR4 block: gpu 2.87");
        check(strcmp(blocks[2].name, "R1 AMD FSR 4.1.2") == 0, "FSR4 block: name 'R1 AMD FSR 4.1.2'");
        check(blocks[3].switches == 60, "stress block: switches=60");
        check(strcmp(blocks[3].name, "switch stress (FSR 3.1.2 <-> 4.1.2)") == 0, "stress block: label kept whole");
        check(blocks[4].status == 2 && blocks[4].frames == 0, "long-name SKIP block: status SKIP, zero frames");
        check(blocks[4].gpuMs == -1.0, "long-name SKIP block: gpu absent -> -1");
        check(strncmp(blocks[4].name, "AMD FSR unavailable: host refused the switch", 44) == 0, "long-name SKIP block: label starts intact");
        check(blocks[5].status == 0 && blocks[5].frames == 4294967295ULL, "unsigned-domain block: frames=4294967295 (> INT_MAX) survives round trip");
    }

    check(parse("not a report", blocks, 8) == -1, "non-report text returns -1");
    check(parse(nullptr, blocks, 8) == -1, "null text returns -1");
    check(parse(kReport, nullptr, 8) == 6, "null output counts instead of filling");
    // Canary: blocks[2..7] must stay untouched when capacity is 2. Proves the parser stops
    // filling at outCapacity, not just that it reports the limited count.
    for (int i = 2; i < 8; ++i) blocks[i].status = 7;
    check(parse(kReport, blocks, 2) == 2, "capacity limits the count");
    {
        bool untouched = true;
        for (int i = 2; i < 8; ++i) if (blocks[i].status != 7) untouched = false;
        check(untouched, "capacity: no write at or past the limit");
    }

    return g_fail == 0 ? 0 : 1;
}

} // namespace

int wmain(int argc, wchar_t** argv) {
    if (argc != 2) return 2;
    const HMODULE dll = LoadLibraryExW(argv[1], nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!dll) {
        std::printf("FAIL  cannot load %ls (err %lu)\n", argv[1], GetLastError());
        return 1;
    }
    const int rc = run(dll);
    std::printf("%s\n", rc == 0 ? "test_module_report: all checks passed" : "test_module_report: FAILURES");
    return rc;
}
