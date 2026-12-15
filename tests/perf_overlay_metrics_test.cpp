#include "pacing_metrics.h"

#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>

namespace {

int fail(int code, const char* msg) {
    std::fprintf(stderr, "perf_overlay_metrics_test FAILED (%d): %s\n", code, msg);
    return code;
}

} // namespace

int main() {
    using namespace edpe;

    // 1. Empty / < 5 samples -> invalid summary, passes through avg FPS.
    {
        PacingMetricsRing ring;
        const auto s0 = ring.compute(60.0f);
        if (s0.valid || s0.sampleCount != 0 || std::fabs(s0.zeroPointOnePercentLowFps - 60.0f) > 0.01f) {
            return fail(1, "empty ring summary mismatch");
        }
        for (int i = 0; i < 4; ++i) ring.push(16.67f);
        const auto s4 = ring.compute(60.0f);
        if (s4.valid || s4.sampleCount != 4) {
            return fail(2, "under-min-samples should stay invalid");
        }
    }

    // 2. Invalid/non-finite samples rejected cleanly.
    {
        PacingMetricsRing ring;
        ring.push(std::numeric_limits<float>::quiet_NaN());
        ring.push(std::numeric_limits<float>::infinity());
        ring.push(0.1f);
        ring.push(1500.0f);
        if (ring.size() != 0) {
            return fail(10, "invalid frametimes must be rejected");
        }
    }

    // 3. Steady 10.0 ms distribution (1000 samples): 0.1% low == 100 FPS, p99 == 10.0, jitter == 0.0.
    {
        PacingMetricsRing ring;
        for (size_t i = 0; i < 1000; ++i) ring.push(10.0f);
        const auto s = ring.compute(100.0f);
        if (!s.valid || s.sampleCount != 1000) return fail(20, "steady 1000-sample count mismatch");
        if (std::fabs(s.zeroPointOnePercentLowFps - 100.0f) > 0.05f ||
            std::fabs(s.p99FrametimeMs - 10.0f) > 0.01f ||
            std::fabs(s.jitterMs) > 0.001f) {
            return fail(21, "steady 10ms metrics mismatch");
        }
    }

    // 4. Single 50.0 ms spike in 1000 samples (rest 10.0 ms):
    //    0.1% of 1000 = 1 slowest sample (50 ms -> 20 FPS), p99 (rank 990, 0-idx 989) == 10.0 ms, MAD == 0.0 ms.
    {
        PacingMetricsRing ring;
        for (size_t i = 0; i < 999; ++i) ring.push(10.0f);
        ring.push(50.0f);
        const auto s = ring.compute(99.6f);
        if (!s.valid || std::fabs(s.zeroPointOnePercentLowFps - 20.0f) > 0.05f ||
            std::fabs(s.p99FrametimeMs - 10.0f) > 0.01f ||
            std::fabs(s.jitterMs) > 0.001f) {
            std::fprintf(stderr, "0.1%%=%.2f p99=%.2f jit=%.3f\n",
                s.zeroPointOnePercentLowFps, s.p99FrametimeMs, s.jitterMs);
            return fail(30, "single spike 0.1% low / p99 mismatch");
        }
    }

    // 5. 10 spikes of 40.0 ms + 1 spike of 50.0 ms (11 spikes in 1000 samples):
    //    0.1% low = 20.0 FPS (1 slowest = 50.0 ms), p99 = 40.0 ms (rank 990 sits in the 40ms tail).
    {
        PacingMetricsRing ring;
        for (size_t i = 0; i < 989; ++i) ring.push(10.0f);
        for (size_t i = 0; i < 10; ++i) ring.push(40.0f);
        ring.push(50.0f);
        const auto s = ring.compute(96.7f);
        if (!s.valid || std::fabs(s.zeroPointOnePercentLowFps - 20.0f) > 0.05f ||
            std::fabs(s.p99FrametimeMs - 40.0f) > 0.01f) {
            return fail(40, "multi-spike p99 mismatch");
        }
    }

    // 6. Alternating jitter (8.0 ms / 12.0 ms) + ring wraparound (>1000 pushes):
    //    median = 10 or 12 (with 500x8 + 500x12, index 500 = 12.0 or 8.0 depending on nth_element?
    //    Wait: 500x8 + 500x12 -> sorted[500] == 12.0 -> |8-12|=4, |12-12|=0 -> 500 zeros + 500 fours -> MAD at idx 500 == 4.0;
    //    Better: odd/unambiguous 333x8, 334x10, 333x12 -> median == 10.0 -> MAD == 2.0!).
    {
        PacingMetricsRing ring;
        // Push 500 stale huge values first so ring wraps completely!
        for (size_t i = 0; i < 500; ++i) ring.push(80.0f);
        for (size_t i = 0; i < 333; ++i) ring.push(8.0f);
        for (size_t i = 0; i < 334; ++i) ring.push(10.0f);
        for (size_t i = 0; i < 333; ++i) ring.push(12.0f);

        const auto s = ring.compute(100.0f);
        if (!s.valid || s.sampleCount != 1000 ||
            std::fabs(s.jitterMs - 2.0f) > 0.01f ||
            std::fabs(s.p99FrametimeMs - 12.0f) > 0.01f) {
            std::fprintf(stderr, "wrap jit=%.3f p99=%.2f\n", s.jitterMs, s.p99FrametimeMs);
            return fail(50, "wraparound MAD jitter mismatch");
        }
    }

    // 7. Fixed-width formatting keeps strlen invariant across single/double/triple-digit swings.
    {
        char latA[64]{}, latB[64]{}, latC[64]{};
        formatDriverLatencyLine(latA, sizeof(latA), 3.4f, 8.2f, 7.3f);
        formatDriverLatencyLine(latB, sizeof(latB), 4.0f, 10.2f, 7.8f);
        formatDriverLatencyLine(latC, sizeof(latC), 12.3f, 99.9f, 15.0f);
        if (std::strlen(latA) != std::strlen(latB) || std::strlen(latB) != std::strlen(latC)) {
            std::fprintf(stderr, "latA='%s' latB='%s' latC='%s'\n", latA, latB, latC);
            return fail(60, "driver latency formatted width changed across digits");
        }

        char pacA[64]{}, pacB[64]{}, pacC[64]{};
        formatPacingDetailLine(pacA, sizeof(pacA), 67.1f, 8.8f, 0.25f);
        formatPacingDetailLine(pacB, sizeof(pacB), 106.7f, 12.3f, 2.34f);
        formatPacingDetailLine(pacC, sizeof(pacC), 240.5f, 100.2f, 12.34f);
        if (std::strlen(pacA) != std::strlen(pacB) || std::strlen(pacB) != std::strlen(pacC)) {
            std::fprintf(stderr, "pacA='%s' pacB='%s' pacC='%s'\n", pacA, pacB, pacC);
            return fail(61, "pacing detail formatted width changed across digits");
        }
    }

    std::printf("perf_overlay_metrics_test PASSED\n");
    return 0;
}
