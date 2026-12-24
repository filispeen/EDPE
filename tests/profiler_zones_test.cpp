#include "profiler.h"

#include <cmath>
#include <cstdio>

namespace {

int g_beginCalls = 0;
int g_endCalls = 0;
edpe::GpuProfileZone g_lastBeginZone = edpe::GpuProfileZone::Count;
edpe::GpuProfileZone g_lastEndZone = edpe::GpuProfileZone::Count;

void testBeginHook(void*, void*, edpe::GpuProfileZone zone) {
    ++g_beginCalls;
    g_lastBeginZone = zone;
}

void testEndHook(void*, edpe::GpuProfileZone zone) {
    ++g_endCalls;
    g_lastEndZone = zone;
}

bool approxEqual(float a, float b, float eps = 1e-4f) {
    return std::fabs(a - b) <= eps;
}

} // namespace

int main() {
    auto& prof = edpe::Profiler::instance();
    prof.setGpuZoneHooks(testBeginHook, testEndHook);

    int dummyCtx = 1;
    int dummyDev = 2;

    // 1. Disabled profiler must not invoke hooks.
    prof.setEnabled(false);
    g_beginCalls = g_endCalls = 0;
    {
        edpe::ScopedGpuProfileZone guard(&dummyCtx, &dummyDev, edpe::GpuProfileZone::TaaPrepass);
    }
    if (g_beginCalls != 0 || g_endCalls != 0) {
        std::printf("FAIL: hooks invoked while profiler disabled (%d/%d)\n", g_beginCalls, g_endCalls);
        return 1;
    }

    // 2. Enabled profiler must invoke begin and end hooks for matching zone.
    prof.setEnabled(true);
    {
        edpe::ScopedGpuProfileZone guard(&dummyCtx, &dummyDev, edpe::GpuProfileZone::RFlowApply);
    }
    if (g_beginCalls != 1 || g_endCalls != 1 ||
        g_lastBeginZone != edpe::GpuProfileZone::RFlowApply ||
        g_lastEndZone != edpe::GpuProfileZone::RFlowApply) {
        std::printf("FAIL: unexpected hook calls (%d/%d)\n", g_beginCalls, g_endCalls);
        return 1;
    }

    // 3. GPU averaging across all zones (including new sub-pass zones).
    constexpr size_t kCount = static_cast<size_t>(edpe::GpuProfileZone::Count);
    double sampleA[kCount]{};
    double sampleB[kCount]{};
    for (size_t i = 0; i < kCount; ++i) {
        sampleA[i] = static_cast<double>(i) * 0.1;
        sampleB[i] = static_cast<double>(i) * 0.3;
    }
    prof.submitGpuSample(sampleA);
    prof.submitGpuSample(sampleB);

    bool rolled = false;
    for (int f = 0; f < 120; ++f) {
        if (prof.onFrameEnd()) {
            rolled = true;
            break;
        }
    }
    if (!rolled) {
        std::printf("FAIL: profiler window did not roll over at 120 frames\n");
        return 1;
    }
    for (size_t i = 0; i < kCount; ++i) {
        const float expected = static_cast<float>(i) * 0.2f;
        const float got = prof.getGpuAvgMs(static_cast<edpe::GpuProfileZone>(i));
        if (!approxEqual(got, expected)) {
            std::printf("FAIL: zone %zu expected %.4f got %.4f\n", i, expected, got);
            return 1;
        }
    }

    prof.setEnabled(false);
    prof.setGpuZoneHooks(nullptr, nullptr);
    std::printf("PASS: profiler_zones_test (%zu zones verified)\n", kCount);
    return 0;
}
