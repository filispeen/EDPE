#include "ab_perf_telemetry.h"

#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>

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

bool approx(float a, float b, float eps = 0.02f) {
    return std::fabs(a - b) <= eps;
}

void testFrameWindowEdgeCases() {
    edpe::FrameWindowAccumulator acc;
    CHECK(acc.count() == 0u);
    auto empty = acc.computeAndReset();
    CHECK(!empty.valid && empty.sampleCount == 0u && empty.stutterCount25Ms == 0u);

    for (int i = 0; i < 4; ++i) {
        acc.push(16.0f);
    }
    CHECK(acc.count() == 4u);
    auto tooFew = acc.computeAndReset();
    CHECK(!tooFew.valid && tooFew.sampleCount == 4u);
    CHECK(acc.count() == 0u);

    acc.push(std::numeric_limits<float>::quiet_NaN());
    acc.push(std::numeric_limits<float>::infinity());
    acc.push(-std::numeric_limits<float>::infinity());
    acc.push(0.5f);
    acc.push(0.1f);
    acc.push(1000.0f);
    acc.push(1500.0f);
    CHECK(acc.count() == 0u);
}

void testSteadyAndOverflowCap() {
    edpe::FrameWindowAccumulator acc;
    for (int i = 0; i < 350; ++i) {
        acc.push(10.0f);
    }
    CHECK(acc.count() == edpe::FrameWindowAccumulator::kCapacity);
    const auto s = acc.computeAndReset();
    CHECK(s.valid);
    CHECK(s.sampleCount == 300u);
    CHECK(s.stutterCount25Ms == 0u);
    CHECK(approx(s.avgMs, 10.0f, 0.001f));
    CHECK(approx(s.avgFps, 100.0f, 0.05f));
    CHECK(approx(s.medianMs, 10.0f, 0.001f));
    CHECK(approx(s.p95Ms, 10.0f, 0.001f));
    CHECK(approx(s.p99Ms, 10.0f, 0.001f));
    CHECK(approx(s.maxMs, 10.0f, 0.001f));
    CHECK(approx(s.madJitterMs, 0.0f, 0.001f));
    CHECK(approx(s.onePercentLowFps, 100.0f, 0.05f));
    CHECK(approx(s.zeroPointOnePercentLowFps, 100.0f, 0.05f));
    CHECK(acc.count() == 0u);
}

void testEvenAndOddMedianMad() {
    // Even count = 6: {8, 10, 10, 14, 14, 16} -> median = (10+14)/2 = 12
    // Abs deviations: {4, 2, 2, 2, 2, 4} -> MAD = (2+2)/2 = 2
    edpe::FrameWindowAccumulator acc;
    const float valsEven[6] = {16.0f, 8.0f, 14.0f, 10.0f, 14.0f, 10.0f};
    for (float v : valsEven) {
        acc.push(v);
    }
    const auto se = acc.computeAndReset();
    CHECK(se.valid && se.sampleCount == 6u);
    CHECK(approx(se.medianMs, 12.0f, 0.001f));
    CHECK(approx(se.madJitterMs, 2.0f, 0.001f));
    CHECK(approx(se.avgMs, 12.0f, 0.001f));
    CHECK(approx(se.maxMs, 16.0f, 0.001f));

    // Odd count = 5: {6, 8, 10, 12, 30} -> median = 10, devs = {4, 2, 0, 2, 20} -> MAD = 2, stut25 = 1
    const float valsOdd[5] = {30.0f, 6.0f, 12.0f, 8.0f, 10.0f};
    for (float v : valsOdd) {
        acc.push(v);
    }
    const auto so = acc.computeAndReset();
    CHECK(so.valid && so.sampleCount == 5u);
    CHECK(so.stutterCount25Ms == 1u);
    CHECK(approx(so.medianMs, 10.0f, 0.001f));
    CHECK(approx(so.madJitterMs, 2.0f, 0.001f));
    CHECK(approx(so.maxMs, 30.0f, 0.001f));
}

void testTailPercentilesAndResetIndependence() {
    // 300 samples: 284x10.0 + 13x20.0 + 2x40.0 + 1x50.0
    // Slowest 1% (ceil(3.0) = 3): {50, 40, 40} -> avg = 43.333 ms -> 23.077 fps
    // Slowest 0.1% (ceil(0.3) = 1): {50} -> 20.0 fps
    // p95 rank = ceil(285.0) = 285 (idx 284) -> 20.0 ms
    // p99 rank = ceil(297.0) = 297 (idx 296) -> 20.0 ms
    // stutters (>=25ms): 3
    edpe::FrameWindowAccumulator acc;
    for (int i = 0; i < 284; ++i) acc.push(10.0f);
    for (int i = 0; i < 13; ++i) acc.push(20.0f);
    acc.push(40.0f);
    acc.push(40.0f);
    acc.push(50.0f);
    const auto s1 = acc.computeAndReset();
    CHECK(s1.valid && s1.sampleCount == 300u);
    CHECK(s1.stutterCount25Ms == 3u);
    CHECK(approx(s1.p95Ms, 20.0f, 0.01f));
    CHECK(approx(s1.p99Ms, 20.0f, 0.01f));
    CHECK(approx(s1.maxMs, 50.0f, 0.01f));
    CHECK(approx(s1.zeroPointOnePercentLowFps, 20.0f, 0.05f));
    CHECK(approx(s1.onePercentLowFps, 1000.0f / (130.0f / 3.0f), 0.1f));

    // Next window must be completely isolated from the first window.
    for (int i = 0; i < 10; ++i) acc.push(5.0f);
    const auto s2 = acc.computeAndReset();
    CHECK(s2.valid && s2.sampleCount == 10u && s2.stutterCount25Ms == 0u);
    CHECK(approx(s2.avgMs, 5.0f, 0.001f));
    CHECK(approx(s2.maxMs, 5.0f, 0.001f));
}

void testSafeDelta() {
    CHECK(edpe::safeDeltaU64(100u, 40u) == 60u);
    CHECK(edpe::safeDeltaU64(40u, 40u) == 0u);
    CHECK(edpe::safeDeltaU64(10u, 40u) == 0u);
}

void testFormattersAndWiden() {
    edpe::FrameWindowSummary fw{};
    fw.sampleCount = 300u;
    fw.stutterCount25Ms = 2u;
    fw.avgMs = 10.0f;
    fw.avgFps = 100.0f;
    fw.medianMs = 9.5f;
    fw.p95Ms = 14.0f;
    fw.p99Ms = 22.0f;
    fw.maxMs = 31.5f;
    fw.madJitterMs = 0.75f;
    fw.onePercentLowFps = 45.2f;
    fw.zeroPointOnePercentLowFps = 31.7f;
    fw.valid = true;

    constexpr uint64_t kMiB = 1024ULL * 1024ULL;
    edpe::AbVramSnapshot vram{};
    vram.localUsedBytes = 6144ULL * kMiB;
    vram.localBudgetBytes = 10240ULL * kMiB;
    vram.localBudgetAvailable = true;
    vram.sharedUsedBytes = 512ULL * kMiB;
    vram.sharedAvailable = true;

    char buf[512]{};
    const size_t n1 = edpe::formatAbFrameLogLine(buf, sizeof(buf), 600u, fw, vram, "applied");
    CHECK(n1 > 0u && n1 < sizeof(buf));
    CHECK(std::strstr(buf, "EDPE PROFILE_FRAME (300f) frame=600 n=300") != nullptr);
    CHECK(std::strstr(buf, "vram=6144/10240MB shared=512MB | aff=applied") != nullptr);
    CHECK(std::strstr(buf, "stut25=2") != nullptr);

    wchar_t wbuf[512]{};
    edpe::widenAsciiLine(buf, wbuf, sizeof(wbuf) / sizeof(wbuf[0]));
    CHECK(wbuf[0] == L'E' && wbuf[n1] == L'\0');

    // No budget, no shared, null affinity.
    vram.localBudgetAvailable = false;
    vram.sharedAvailable = false;
    edpe::formatAbFrameLogLine(buf, sizeof(buf), 900u, fw, vram, nullptr);
    CHECK(std::strstr(buf, "vram=6144/n/a shared=n/a | aff=unknown") != nullptr);

    // No VRAM data at all.
    vram.localUsedBytes = 0u;
    edpe::formatAbFrameLogLine(buf, sizeof(buf), 900u, fw, vram, "skipped (symmetric)");
    CHECK(std::strstr(buf, "vram=n/a shared=n/a | aff=skipped (symmetric)") != nullptr);

    // Small buffer truncation safety.
    char tiny[24]{};
    const size_t nt = edpe::formatAbFrameLogLine(tiny, sizeof(tiny), 1200u, fw, vram, "applied");
    CHECK(nt == sizeof(tiny) - 1u && tiny[sizeof(tiny) - 1u] == '\0');
    CHECK(edpe::formatAbFrameLogLine(nullptr, 10u, 0u, fw, vram, "x") == 0u);
    CHECK(edpe::formatAbFrameLogLine(tiny, 0u, 0u, fw, vram, "x") == 0u);

    edpe::AbOptWindowReport r{};
    r.windowFrames = 300u;
    r.mem04Releases = 3u;
    r.mem04Reallocs = 1u;
    r.mem04FreedBytes = 48ULL * kMiB;
    r.poolHits = 280u;
    r.poolMisses = 4u;
    r.poolEvictions = 2u;
    r.poolCurrentSlots = 5u;
    r.cbSkips = 190u;
    r.cbTotal = 200u;
    r.uiScissorFrames = 140u;
    r.spaceDustSkippedDraws = 600u;
    r.standDownFrames = 12u;
    r.standDownTransitions = 2u;
    r.dsvMemoHits = 1500u;
    r.dsvMemoMisses = 30u;
    r.disjointBegins = 300u;
    r.disjointPolls = 310u;
    r.disjointResolved = 298u;
    r.disjointDropped = 2u;

    const size_t n2 = edpe::formatAbOptSubLogLine(buf, sizeof(buf), 600u, r);
    CHECK(n2 > 0u && n2 < sizeof(buf));
    CHECK(std::strstr(buf, "EDPE PROFILE_SUB (300f OPT) frame=600") != nullptr);
    CHECK(std::strstr(buf, "MEM04(rel=3 realloc=1 freed=48.0MB)") != nullptr);
    CHECK(std::strstr(buf, "MEM05(pool=280/4 ev=2 cur=5 cbSkip=190/200 sci=140 dust=600)") != nullptr);
    CHECK(std::strstr(buf, "CPU02(sd=12/300 tr=2)") != nullptr);
    CHECK(std::strstr(buf, "CPU03(dsvMemo=1500/30)") != nullptr);
    CHECK(std::strstr(buf, "GPU09(disjB=300 poll=310 ok=298 drop=2)") != nullptr);

    const size_t n2t = edpe::formatAbOptSubLogLine(tiny, sizeof(tiny), 600u, r);
    CHECK(n2t == sizeof(tiny) - 1u && tiny[sizeof(tiny) - 1u] == '\0');
    CHECK(edpe::formatAbOptSubLogLine(nullptr, 10u, 0u, r) == 0u);
}

} // namespace

int main() {
    testFrameWindowEdgeCases();
    testSteadyAndOverflowCap();
    testEvenAndOddMedianMad();
    testTailPercentilesAndResetIndependence();
    testSafeDelta();
    testFormattersAndWiden();
    std::printf("ab_perf_telemetry_test: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
