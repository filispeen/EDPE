#include "thread_affinity.h"

#ifdef _WIN32
#include "config.h"
#include <filesystem>
#include <fstream>
#include <string>
#include <windows.h>
#endif

#include <bit>
#include <cstdio>
#include <vector>

namespace {

int g_checks = 0;
int g_failures = 0;

#define CHECK(cond)                                                                      \
    do {                                                                                 \
        ++g_checks;                                                                      \
        if (!(cond)) {                                                                   \
            std::fprintf(stderr, "FAIL at line %d: %s\n", __LINE__, #cond);              \
            ++g_failures;                                                                \
        }                                                                                \
    } while (0)

void testHybridI9_14900K() {
    // 8 P-cores (2 threads each, eff=1, bits 0..15) + 16 E-cores (1 thread each, eff=0, bits 16..31), unified L3.
    std::vector<edpe::PhysicalCoreInfo> cores;
    for (uint32_t p = 0u; p < 8u; ++p) {
        cores.push_back({0u, 0x3ull << (p * 2u), 1u});
    }
    for (uint32_t e = 0u; e < 16u; ++e) {
        cores.push_back({0u, 1ull << (16u + e), 0u});
    }
    std::vector<edpe::L3CacheGroupInfo> l3 = {{0u, 0xFFFFFFFFull, 36u * 1024u * 1024u}};

    const auto plan = edpe::analyzeCpuTopology(
        cores, l3, 0xFFFFFFFFull, edpe::ThreadAffinityMode::kAuto, false);
    CHECK(plan.topology == edpe::TopologyKind::kHybridPE);
    CHECK(plan.outcome == edpe::ThreadAffinityOutcome::kPending);
    CHECK(plan.shouldApply);
    CHECK(plan.preferredAffinityMask == 0xFFFFull);
    CHECK(plan.totalPhysicalCores == 24u);
    CHECK(plan.preferredPhysicalCores == 8u);
    CHECK(plan.renderIdealCpu == 0u);
    CHECK(plan.mainIdealCpu == 2u);
}

void testRyzen7950X3D_VcacheCcd0AndCcd1() {
    // CCD0: 8 SMT cores (bits 0..15); CCD1: 8 SMT cores (bits 16..31).
    std::vector<edpe::PhysicalCoreInfo> cores;
    for (uint32_t c = 0u; c < 16u; ++c) {
        cores.push_back({0u, 0x3ull << (c * 2u), 0u});
    }
    // Scenario A: V-Cache (96 MiB) on CCD0.
    std::vector<edpe::L3CacheGroupInfo> l3Ccd0 = {
        {0u, 0x0000FFFFull, 96u * 1024u * 1024u},
        {0u, 0xFFFF0000ull, 32u * 1024u * 1024u},
    };
    const auto plan0 = edpe::analyzeCpuTopology(
        cores, l3Ccd0, 0xFFFFFFFFull, edpe::ThreadAffinityMode::kAuto, false);
    CHECK(plan0.topology == edpe::TopologyKind::kAsymmetricVcache);
    CHECK(plan0.outcome == edpe::ThreadAffinityOutcome::kPending);
    CHECK(plan0.shouldApply);
    CHECK(plan0.preferredAffinityMask == 0x0000FFFFull);
    CHECK(plan0.renderIdealCpu == 0u);
    CHECK(plan0.mainIdealCpu == 2u);

    // Scenario B: V-Cache (96 MiB) on CCD1.
    std::vector<edpe::L3CacheGroupInfo> l3Ccd1 = {
        {0u, 0x0000FFFFull, 32u * 1024u * 1024u},
        {0u, 0xFFFF0000ull, 96u * 1024u * 1024u},
    };
    const auto plan1 = edpe::analyzeCpuTopology(
        cores, l3Ccd1, 0xFFFFFFFFull, edpe::ThreadAffinityMode::kAuto, false);
    CHECK(plan1.topology == edpe::TopologyKind::kAsymmetricVcache);
    CHECK(plan1.shouldApply);
    CHECK(plan1.preferredAffinityMask == 0xFFFF0000ull);
    CHECK(plan1.renderIdealCpu == 16u);
    CHECK(plan1.mainIdealCpu == 18u);

    // Scenario C: Process mask leaves 4 cores on 96 MiB CCD0 and only 1 core on 32 MiB CCD1.
    const auto planPartial = edpe::analyzeCpuTopology(
        cores, l3Ccd0, 0x000300FFull, edpe::ThreadAffinityMode::kAuto, false);
    CHECK(planPartial.topology == edpe::TopologyKind::kAsymmetricVcache);
    CHECK(planPartial.shouldApply);
    CHECK(planPartial.preferredAffinityMask == 0x000000FFull);
}

void testSymmetricCPUs() {
    // Intel i7-10700K: 8 SMT cores, single L3.
    std::vector<edpe::PhysicalCoreInfo> cores8;
    for (uint32_t c = 0u; c < 8u; ++c) {
        cores8.push_back({0u, 0x3ull << (c * 2u), 0u});
    }
    std::vector<edpe::L3CacheGroupInfo> l3Single16 = {{0u, 0xFFFFull, 16u * 1024u * 1024u}};
    const auto p10700 = edpe::analyzeCpuTopology(
        cores8, l3Single16, 0xFFFFull, edpe::ThreadAffinityMode::kAuto, false);
    CHECK(p10700.topology == edpe::TopologyKind::kSymmetric);
    CHECK(p10700.outcome == edpe::ThreadAffinityOutcome::kSkippedSymmetric);
    CHECK(!p10700.shouldApply);

    // AMD Ryzen 7 7800X3D: 8 SMT cores, single 96 MiB L3.
    std::vector<edpe::L3CacheGroupInfo> l3Single96 = {{0u, 0xFFFFull, 96u * 1024u * 1024u}};
    const auto p7800 = edpe::analyzeCpuTopology(
        cores8, l3Single96, 0xFFFFull, edpe::ThreadAffinityMode::kPreferSingleCcd, false);
    CHECK(p7800.topology == edpe::TopologyKind::kSymmetric);
    CHECK(p7800.outcome == edpe::ThreadAffinityOutcome::kSkippedSymmetric);
    CHECK(!p7800.shouldApply);
}

void testSymmetricDualCcd7950X() {
    std::vector<edpe::PhysicalCoreInfo> cores;
    for (uint32_t c = 0u; c < 16u; ++c) {
        cores.push_back({0u, 0x3ull << (c * 2u), 0u});
    }
    std::vector<edpe::L3CacheGroupInfo> l3Eq = {
        {0u, 0x0000FFFFull, 32u * 1024u * 1024u},
        {0u, 0xFFFF0000ull, 32u * 1024u * 1024u},
    };
    const auto pAuto = edpe::analyzeCpuTopology(
        cores, l3Eq, 0xFFFFFFFFull, edpe::ThreadAffinityMode::kAuto, false);
    CHECK(pAuto.topology == edpe::TopologyKind::kSymmetricMultiCcd);
    CHECK(pAuto.outcome == edpe::ThreadAffinityOutcome::kSkippedSymmetric);
    CHECK(!pAuto.shouldApply);

    const auto pPref = edpe::analyzeCpuTopology(
        cores, l3Eq, 0xFFFFFFFFull, edpe::ThreadAffinityMode::kPreferSingleCcd, false);
    CHECK(pPref.topology == edpe::TopologyKind::kSymmetricMultiCcd);
    CHECK(pPref.outcome == edpe::ThreadAffinityOutcome::kPending);
    CHECK(pPref.shouldApply);
    CHECK(pPref.preferredAffinityMask == 0x0000FFFFull);
    CHECK(pPref.renderIdealCpu == 0u);
    CHECK(pPref.mainIdealCpu == 2u);
}

void testPolicyAndEdgeCases() {
    std::vector<edpe::PhysicalCoreInfo> cores;
    for (uint32_t p = 0u; p < 4u; ++p) cores.push_back({0u, 0x3ull << (p * 2u), 1u});
    for (uint32_t e = 0u; e < 4u; ++e) cores.push_back({0u, 1ull << (8u + e), 0u});
    std::vector<edpe::L3CacheGroupInfo> l3 = {{0u, 0xFFFull, 24u * 1024u * 1024u}};

    // kOff -> disabled, preserves detected topology for UI readout.
    {
        const auto p = edpe::analyzeCpuTopology(cores, l3, 0xFFFull, edpe::ThreadAffinityMode::kOff, false);
        CHECK(p.topology == edpe::TopologyKind::kHybridPE);
        CHECK(p.outcome == edpe::ThreadAffinityOutcome::kSkippedDisabled);
        CHECK(!p.shouldApply);
    }
    // Wine + kAuto -> skipped, preserves detected topology.
    {
        const auto p = edpe::analyzeCpuTopology(cores, l3, 0xFFFull, edpe::ThreadAffinityMode::kAuto, true);
        CHECK(p.topology == edpe::TopologyKind::kHybridPE);
        CHECK(p.outcome == edpe::ThreadAffinityOutcome::kSkippedWine);
        CHECK(!p.shouldApply);
    }
    // Wine + kPreferSingleCcd -> allowed explicit override.
    {
        const auto p = edpe::analyzeCpuTopology(cores, l3, 0xFFFull, edpe::ThreadAffinityMode::kPreferSingleCcd, true);
        CHECK(p.outcome == edpe::ThreadAffinityOutcome::kPending);
        CHECK(p.shouldApply);
    }
    // Process already restricted to P-cores -> kSkippedProcessMask (topology still detected as kHybridPE).
    {
        const auto p = edpe::analyzeCpuTopology(cores, l3, 0xFFull, edpe::ThreadAffinityMode::kAuto, false);
        CHECK(p.topology == edpe::TopologyKind::kHybridPE);
        CHECK(p.outcome == edpe::ThreadAffinityOutcome::kSkippedProcessMask);
        CHECK(!p.shouldApply);
    }
    // Single core / empty process mask -> kSkippedUnsupported.
    {
        const auto p0 = edpe::analyzeCpuTopology(cores, l3, 0u, edpe::ThreadAffinityMode::kAuto, false);
        CHECK(p0.outcome == edpe::ThreadAffinityOutcome::kSkippedUnsupported);
        std::vector<edpe::PhysicalCoreInfo> oneCore = {{0u, 0x3ull, 1u}};
        const auto p1 = edpe::analyzeCpuTopology(oneCore, l3, 0x3ull, edpe::ThreadAffinityMode::kAuto, false);
        CHECK(p1.outcome == edpe::ThreadAffinityOutcome::kSkippedUnsupported);
    }
    // Hybrid + asymmetric multi-CCD L3 narrowing selects single max-size L3 CCD.
    {
        std::vector<edpe::PhysicalCoreInfo> hybCcd = {
            {0u, 0x03ull, 1u}, {0u, 0x0Cull, 1u}, // P-cores on CCD0 (96 MiB)
            {0u, 0x30ull, 1u}, {0u, 0xC0ull, 1u}, // P-cores on CCD1 (96 MiB)
            {0u, 0x100ull, 0u}, {0u, 0x200ull, 0u}, // E-cores on small L3
        };
        std::vector<edpe::L3CacheGroupInfo> l3Hyb = {
            {0u, 0x00Full, 96u * 1024u * 1024u},
            {0u, 0x0F0ull, 96u * 1024u * 1024u},
            {0u, 0x300ull, 16u * 1024u * 1024u},
        };
        const auto p = edpe::analyzeCpuTopology(hybCcd, l3Hyb, 0x3FFull, edpe::ThreadAffinityMode::kAuto, false);
        CHECK(p.topology == edpe::TopologyKind::kHybridPE);
        CHECK(p.shouldApply);
        CHECK(p.preferredAffinityMask == 0x00Full);
    }
    // Overlapping core mask strips duplicate bits without dropping non-overlapping bits.
    {
        std::vector<edpe::PhysicalCoreInfo> ov = {
            {0u, 0x03ull, 1u},
            {0u, 0x06ull, 1u}, // overlaps bit 1, keeps bit 2
            {0u, 0x08ull, 0u},
        };
        std::vector<edpe::L3CacheGroupInfo> ovL3 = {{0u, 0x0Full, 16u * 1024u * 1024u}};
        const auto p = edpe::analyzeCpuTopology(ov, ovL3, 0x0Full, edpe::ThreadAffinityMode::kAuto, false);
        CHECK(p.topology == edpe::TopologyKind::kHybridPE);
        CHECK(p.shouldApply);
        CHECK(p.preferredAffinityMask == 0x07ull);
        CHECK(p.renderIdealCpu == 0u);
        CHECK(p.mainIdealCpu == 2u);
    }
}

#ifdef _WIN32
void testWin32QueryAndApplyRestore() {
    std::vector<edpe::PhysicalCoreInfo> cores;
    std::vector<edpe::L3CacheGroupInfo> l3;
    uint64_t procMask = 0u;
    CHECK(edpe::ThreadAffinityController::querySystemTopology(cores, l3, procMask));
    CHECK(!cores.empty() && procMask != 0u);

    // Verify apply + restore on current thread using process mask (safe on any CI runner).
    const uint8_t firstCpu = static_cast<uint8_t>(std::countr_zero(procMask));
    edpe::SavedThreadState saved{};
    const DWORD tid = GetCurrentThreadId();
    const bool applied = edpe::ThreadAffinityController::applyToThreadHandle(
        GetCurrentThread(), tid, procMask, firstCpu, saved);
    CHECK(applied && saved.valid && saved.tid == tid && saved.prevMask != 0u);
    const bool restored = edpe::ThreadAffinityController::restoreThreadState(saved);
    CHECK(restored && !saved.valid);

    // Exercise controller lifecycle.
    auto& ctl = edpe::ThreadAffinityController::instance();
    ctl.initialize(edpe::ThreadAffinityMode::kOff, false);
    CHECK(ctl.status().plan.outcome == edpe::ThreadAffinityOutcome::kSkippedDisabled);
    ctl.setMode(edpe::ThreadAffinityMode::kAuto);
    ctl.onPresent(nullptr);
    ctl.restore();
    ctl.shutdown();
}

void testConfigRoundTrip() {
    namespace fs = std::filesystem;
    const std::wstring name =
        L"edpe_thread_affinity_test_" + std::to_wstring(GetCurrentProcessId()) + L".ini";
    const fs::path tmpPath = fs::temp_directory_path() / name;
    std::error_code ec;
    fs::remove(tmpPath, ec);

    auto& cfg = edpe::Config::instance();
    const int origMode = cfg.engineThreadAffinity;

    // Absent key -> default 1 (Auto).
    {
        std::ofstream f(tmpPath);
        f << "[Upscaler]\nBackend=0\n";
    }
    cfg.loadFrom(tmpPath.wstring());
    CHECK(cfg.engineThreadAffinity == 1);

    // Out-of-range high and negative clamps.
    {
        std::ofstream f(tmpPath);
        f << "[Engine]\nThreadAffinity=99\n";
    }
    cfg.loadFrom(tmpPath.wstring());
    CHECK(cfg.engineThreadAffinity == 2);
    {
        std::ofstream f(tmpPath);
        f << "[Engine]\nThreadAffinity=-5\n";
    }
    cfg.loadFrom(tmpPath.wstring());
    CHECK(cfg.engineThreadAffinity == 0);

    // saveTo -> loadFrom round-trip for 0 and 2.
    cfg.engineThreadAffinity = 0;
    CHECK(cfg.saveTo(tmpPath.wstring()));
    cfg.engineThreadAffinity = 2;
    cfg.loadFrom(tmpPath.wstring());
    CHECK(cfg.engineThreadAffinity == 0);

    cfg.engineThreadAffinity = 2;
    CHECK(cfg.saveTo(tmpPath.wstring()));
    cfg.engineThreadAffinity = 0;
    cfg.loadFrom(tmpPath.wstring());
    CHECK(cfg.engineThreadAffinity == 2);

    cfg.engineThreadAffinity = origMode;
    fs::remove(tmpPath, ec);
}
#endif

} // namespace

int main() {
    testHybridI9_14900K();
    testRyzen7950X3D_VcacheCcd0AndCcd1();
    testSymmetricCPUs();
    testSymmetricDualCcd7950X();
    testPolicyAndEdgeCases();
#ifdef _WIN32
    testWin32QueryAndApplyRestore();
    testConfigRoundTrip();
#endif
    std::printf("thread_affinity_test: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
