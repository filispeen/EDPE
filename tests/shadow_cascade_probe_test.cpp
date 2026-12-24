#include "shadow_cascade_probe.h"

#include <cmath>
#include <cstdio>
#include <limits>

static int g_failures = 0;

#define CHECK(cond)                                                              \
    do {                                                                         \
        if (!(cond)) {                                                           \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            ++g_failures;                                                        \
        }                                                                        \
    } while (0)

static bool approxEqual(double a, double b, double eps = 1e-6) {
    return std::fabs(a - b) <= eps;
}

int main() {
    using namespace edpe::gpu05;

    // 1. Horizontal 3x1 atlas classification (3072x1024 and 6144x2048).
    {
        CHECK(classifyShadowCascadeViewport(3072u, 1024u, 0.0f, 0.0f, 1024.0f, 1024.0f) ==
              ShadowCascadeBucket::C0);
        CHECK(classifyShadowCascadeViewport(3072u, 1024u, 1024.0f, 0.0f, 1024.0f, 1024.0f) ==
              ShadowCascadeBucket::C1);
        CHECK(classifyShadowCascadeViewport(3072u, 1024u, 2048.0f, 0.0f, 1024.0f, 1024.0f) ==
              ShadowCascadeBucket::C2);
        // Full-atlas viewport -> Other.
        CHECK(classifyShadowCascadeViewport(3072u, 1024u, 0.0f, 0.0f, 3072.0f, 1024.0f) ==
              ShadowCascadeBucket::Other);
        // Out-of-bounds horizontal tile -> Other.
        CHECK(classifyShadowCascadeViewport(3072u, 1024u, 3072.0f, 0.0f, 1024.0f, 1024.0f) ==
              ShadowCascadeBucket::Other);
        CHECK(classifyShadowCascadeViewport(3072u, 1024u, 0.0f, 1024.0f, 1024.0f, 1024.0f) ==
              ShadowCascadeBucket::Other);

        // 6144x2048 high-res 3x1 atlas.
        CHECK(classifyShadowCascadeViewport(6144u, 2048u, 0.0f, 0.0f, 2048.0f, 2048.0f) ==
              ShadowCascadeBucket::C0);
        CHECK(classifyShadowCascadeViewport(6144u, 2048u, 2048.0f, 0.0f, 2048.0f, 2048.0f) ==
              ShadowCascadeBucket::C1);
        CHECK(classifyShadowCascadeViewport(6144u, 2048u, 4096.0f, 0.0f, 2048.0f, 2048.0f) ==
              ShadowCascadeBucket::C2);
        CHECK(classifyShadowCascadeViewport(6144u, 2048u, 0.0f, 0.0f, 6144.0f, 2048.0f) ==
              ShadowCascadeBucket::Other);

        // Zero atlas -> Other.
        CHECK(classifyShadowCascadeViewport(0u, 0u, 0.0f, 0.0f, 1024.0f, 1024.0f) ==
              ShadowCascadeBucket::Other);
        CHECK(classifyShadowCascadeViewport(3072u, 0u, 0.0f, 0.0f, 1024.0f, 1024.0f) ==
              ShadowCascadeBucket::Other);
    }

    // 2. Square atlas classification (3072x3072 with 1024x1024 and 1536x1536 tiles) & edge cases.
    {
        // 3x3 tiles of 1024x1024.
        CHECK(classifyShadowCascadeViewport(3072u, 3072u, 0.0f, 0.0f, 1024.0f, 1024.0f) ==
              ShadowCascadeBucket::C0);
        CHECK(classifyShadowCascadeViewport(3072u, 3072u, 1024.0f, 0.0f, 1024.0f, 1024.0f) ==
              ShadowCascadeBucket::C1);
        CHECK(classifyShadowCascadeViewport(3072u, 3072u, 2048.0f, 0.0f, 1024.0f, 1024.0f) ==
              ShadowCascadeBucket::C2);
        CHECK(classifyShadowCascadeViewport(3072u, 3072u, 0.0f, 1024.0f, 1024.0f, 1024.0f) ==
              ShadowCascadeBucket::Other);

        // 2x2 tiles of 1536x1536.
        CHECK(classifyShadowCascadeViewport(3072u, 3072u, 0.0f, 0.0f, 1536.0f, 1536.0f) ==
              ShadowCascadeBucket::C0);
        CHECK(classifyShadowCascadeViewport(3072u, 3072u, 1536.0f, 0.0f, 1536.0f, 1536.0f) ==
              ShadowCascadeBucket::C1);
        CHECK(classifyShadowCascadeViewport(3072u, 3072u, 0.0f, 1536.0f, 1536.0f, 1536.0f) ==
              ShadowCascadeBucket::C2);
        CHECK(classifyShadowCascadeViewport(3072u, 3072u, 1536.0f, 1536.0f, 1536.0f, 1536.0f) ==
              ShadowCascadeBucket::Other);
        // Full square atlas -> Other.
        CHECK(classifyShadowCascadeViewport(3072u, 3072u, 0.0f, 0.0f, 3072.0f, 3072.0f) ==
              ShadowCascadeBucket::Other);

        // Negative coordinates, NaN, Inf, zero width/height.
        const float kNan = std::numeric_limits<float>::quiet_NaN();
        const float kInf = std::numeric_limits<float>::infinity();
        CHECK(classifyShadowCascadeViewport(3072u, 1024u, -10.0f, 0.0f, 1024.0f, 1024.0f) ==
              ShadowCascadeBucket::Other);
        CHECK(classifyShadowCascadeViewport(3072u, 1024u, 0.0f, -1.0f, 1024.0f, 1024.0f) ==
              ShadowCascadeBucket::Other);
        CHECK(classifyShadowCascadeViewport(3072u, 1024u, kNan, 0.0f, 1024.0f, 1024.0f) ==
              ShadowCascadeBucket::Other);
        CHECK(classifyShadowCascadeViewport(3072u, 1024u, 0.0f, 0.0f, kNan, 1024.0f) ==
              ShadowCascadeBucket::Other);
        CHECK(classifyShadowCascadeViewport(3072u, 1024u, 0.0f, 0.0f, kInf, 1024.0f) ==
              ShadowCascadeBucket::Other);
        CHECK(classifyShadowCascadeViewport(3072u, 1024u, 0.0f, 0.0f, 0.0f, 1024.0f) ==
              ShadowCascadeBucket::Other);
        CHECK(classifyShadowCascadeViewport(3072u, 1024u, 0.0f, 0.0f, 1024.0f, 0.0f) ==
              ShadowCascadeBucket::Other);
        CHECK(classifyShadowCascadeViewport(3072u, 3072u, 0.0f, 0.0f, 0.0001f, 1024.0f) ==
              ShadowCascadeBucket::Other);
        // Extreme dimensions must not overflow or trigger UB.
        CHECK(classifyShadowCascadeViewport(0xFFFFFFFFu, 0xFFFFFFFFu, 0.0f, 0.0f, 1.0f, 1.0f) ==
              ShadowCascadeBucket::Other);
        CHECK(classifyShadowCascadeViewport(65536u, 65536u, 65535.0f, 65535.0f, 1.0f, 1.0f) ==
              ShadowCascadeBucket::Other);
    }

    // 2b. 3x2 planetary atlas classification (6144x4096 with 2048x2048 tiles, 3072x2048 with 1024x1024 tiles).
    {
        CHECK(classifyShadowCascadeViewport(6144u, 4096u, 0.0f, 0.0f, 2048.0f, 2048.0f) ==
              ShadowCascadeBucket::C0);
        CHECK(classifyShadowCascadeViewport(6144u, 4096u, 2048.0f, 0.0f, 2048.0f, 2048.0f) ==
              ShadowCascadeBucket::C1);
        CHECK(classifyShadowCascadeViewport(6144u, 4096u, 4096.0f, 0.0f, 2048.0f, 2048.0f) ==
              ShadowCascadeBucket::C2);
        CHECK(classifyShadowCascadeViewport(6144u, 4096u, 0.0f, 2048.0f, 2048.0f, 2048.0f) ==
              ShadowCascadeBucket::Other);
        CHECK(classifyShadowCascadeViewport(6144u, 4096u, 2048.0f, 2048.0f, 2048.0f, 2048.0f) ==
              ShadowCascadeBucket::Other);
        CHECK(classifyShadowCascadeViewport(6144u, 4096u, 4096.0f, 2048.0f, 2048.0f, 2048.0f) ==
              ShadowCascadeBucket::Other);
        CHECK(classifyShadowCascadeViewport(6144u, 4096u, 0.0f, 0.0f, 6144.0f, 4096.0f) ==
              ShadowCascadeBucket::Other);
        CHECK(classifyShadowCascadeViewport(6144u, 4096u, 0.0f, 0.0f, 4096.0f, 2048.0f) ==
              ShadowCascadeBucket::Other);
        CHECK(classifyShadowCascadeViewport(6144u, 4096u, 6144.0f, 0.0f, 2048.0f, 2048.0f) ==
              ShadowCascadeBucket::Other);
        CHECK(classifyShadowCascadeViewport(6144u, 4096u, 0.0f, 4096.0f, 2048.0f, 2048.0f) ==
              ShadowCascadeBucket::Other);

        CHECK(classifyShadowCascadeViewport(3072u, 2048u, 0.0f, 0.0f, 1024.0f, 1024.0f) ==
              ShadowCascadeBucket::C0);
        CHECK(classifyShadowCascadeViewport(3072u, 2048u, 1024.0f, 0.0f, 1024.0f, 1024.0f) ==
              ShadowCascadeBucket::C1);
        CHECK(classifyShadowCascadeViewport(3072u, 2048u, 2048.0f, 0.0f, 1024.0f, 1024.0f) ==
              ShadowCascadeBucket::C2);
        CHECK(classifyShadowCascadeViewport(3072u, 2048u, 0.0f, 1024.0f, 1024.0f, 1024.0f) ==
              ShadowCascadeBucket::Other);
    }

    // 3. Multi-frame aggregation: exact draw averages, C2 share, valid vs invalid GPU samples.
    {
        ShadowCascadeProbeAggregator agg;
        // Frame 1: 10 C0, 20 C1, 30 C2, 0 Other; valid GPU sample (0.10, 0.20, 0.30, 0.00).
        agg.recordClear(0x1000u, 0x1u, 1.0f);
        for (int i = 0; i < 10; ++i) agg.recordDraw(3072u, 1024u, 0.0f, 0.0f, 1024.0f, 1024.0f);
        for (int i = 0; i < 20; ++i) agg.recordDraw(3072u, 1024u, 1024.0f, 0.0f, 1024.0f, 1024.0f);
        for (int i = 0; i < 30; ++i) agg.recordDraw(3072u, 1024u, 2048.0f, 0.0f, 1024.0f, 1024.0f);
        agg.recordFrameGpuMs({0.10, 0.20, 0.30, 0.00}, true);
        agg.endFrame(true);

        // Frame 2: 20 C0, 10 C1, 50 C2, 20 Other; invalid (disjoint) GPU sample -> ignored.
        agg.recordClear(0x1000u, 0x1u, 0.0f);
        for (int i = 0; i < 20; ++i) agg.recordDraw(3072u, 1024u, 0.0f, 0.0f, 1024.0f, 1024.0f);
        for (int i = 0; i < 10; ++i) agg.recordDraw(3072u, 1024u, 1024.0f, 0.0f, 1024.0f, 1024.0f);
        for (int i = 0; i < 50; ++i) agg.recordDraw(3072u, 1024u, 2048.0f, 0.0f, 1024.0f, 1024.0f);
        for (int i = 0; i < 20; ++i) agg.recordDraw(3072u, 1024u, 0.0f, 0.0f, 3072.0f, 1024.0f);
        agg.recordFrameGpuMs({99.0, 99.0, 99.0, 99.0}, false);
        agg.endFrame(false);

        // Frame 3: 0 draws; valid GPU sample (0.30, 0.40, 0.70, 0.00).
        agg.recordClear(0x1000u, 0x3u, 0.0f);
        agg.recordFrameGpuMs({0.30, 0.40, 0.70, 0.00}, true);
        agg.endFrame(true);

        // Frame 4: negative/NaN GPU sample -> ignored.
        agg.recordFrameGpuMs({-0.1, 0.2, 0.3, 0.0}, true);
        agg.recordFrameGpuMs({std::numeric_limits<double>::quiet_NaN(), 0.2, 0.3, 0.0}, true);
        agg.endFrame(true);

        CHECK(agg.frameCount() == 4u);
        const auto s = agg.takeSummary();
        CHECK(s.totalFrames == 4u);
        CHECK(s.gpuSamples == 2u);
        CHECK(s.drawHooksArmedFrames == 3u);
        CHECK(s.totalClears == 3u);
        CHECK(approxEqual(s.clearsPerFrame, 0.75));
        CHECK(s.lastClearFlags == 0x3u);
        CHECK(approxEqual(s.lastClearDepth, 0.0));
        // Total draws: C0=30, C1=30, C2=80, Other=20 -> sum=160; C2 share = 50%.
        CHECK(s.totalDraws == 160u);
        CHECK(approxEqual(s.avgDrawsPerFrame[0], 7.5));
        CHECK(approxEqual(s.avgDrawsPerFrame[1], 7.5));
        CHECK(approxEqual(s.avgDrawsPerFrame[2], 20.0));
        CHECK(approxEqual(s.avgDrawsPerFrame[3], 5.0));
        CHECK(approxEqual(s.c2DrawSharePct, 50.0));
        // Valid GPU samples: (0.10+0.30)/2=0.20, (0.20+0.40)/2=0.30, (0.30+0.70)/2=0.50, 0.00 -> sum=1.00, C2=50%.
        CHECK(approxEqual(s.avgGpuMs[0], 0.20));
        CHECK(approxEqual(s.avgGpuMs[1], 0.30));
        CHECK(approxEqual(s.avgGpuMs[2], 0.50));
        CHECK(approxEqual(s.avgGpuMs[3], 0.00));
        CHECK(approxEqual(s.c2GpuSharePct, 50.0));
        CHECK(s.uniqueViewportCount == 4u);
        CHECK(s.texPtrChanges == 0u);
        CHECK(s.uniqueTexCount == 1u);
    }

    // 4. texPtr persistence tracking: stable vs ping-pong.
    {
        ShadowCascadeProbeAggregator agg;
        agg.recordClear(0xAAA0u, 1u, 0.0f);
        agg.recordClear(0xAAA0u, 1u, 0.0f);
        agg.recordClear(0xAAA0u, 1u, 0.0f);
        agg.endFrame(true);
        const auto stable = agg.takeSummary();
        CHECK(stable.texPtrChanges == 0u);
        CHECK(stable.uniqueTexCount == 1u);

        // Reset and simulate ping-pong across 4 frames between 2 textures.
        agg.reset();
        agg.recordClear(0x1110u, 1u, 0.0f);
        agg.endFrame(true);
        agg.recordClear(0x2220u, 1u, 0.0f);
        agg.endFrame(true);
        agg.recordClear(0x1110u, 1u, 0.0f);
        agg.endFrame(true);
        agg.recordClear(0x2220u, 1u, 0.0f);
        agg.endFrame(true);
        const auto pingPong = agg.takeSummary();
        CHECK(pingPong.texPtrChanges == 3u);
        CHECK(pingPong.uniqueTexCount == 2u);

        // Unique texPtr cap (kMaxUniqueTexPtrs == 8).
        agg.reset();
        for (uintptr_t i = 1u; i <= 12u; ++i) {
            agg.recordClear(0x4000u + i * 0x10u, 1u, 0.0f);
        }
        agg.endFrame(true);
        const auto cappedTex = agg.takeSummary();
        CHECK(cappedTex.uniqueTexCount == ShadowCascadeProbeAggregator::kMaxUniqueTexPtrs);
        CHECK(cappedTex.texPtrChanges == 11u);
    }

    // 5. Unique viewport cap (> 16 distinct rects) and full clearing after takeSummary() and reset().
    {
        ShadowCascadeProbeAggregator agg;
        for (int i = 0; i < 24; ++i) {
            agg.recordDraw(3072u, 1024u, static_cast<float>(i * 10), 0.0f, 100.0f, 100.0f);
        }
        // Repeat first viewport to verify draw count increments even when cap is full.
        CHECK(agg.recordDraw(3072u, 1024u, 0.0f, 0.0f, 100.0f, 100.0f) == ShadowCascadeBucket::C0);
        agg.endFrame(true);

        const auto s1 = agg.takeSummary();
        CHECK(s1.uniqueViewportCount == ShadowCascadeProbeAggregator::kMaxUniqueViewports);
        CHECK(s1.totalDraws == 25u);
        CHECK(s1.uniqueViewports[0].draws == 2u);

        // Immediately after takeSummary(), window must be empty.
        CHECK(agg.frameCount() == 0u);
        const auto sEmpty = agg.takeSummary();
        CHECK(sEmpty.totalFrames == 0u);
        CHECK(sEmpty.totalDraws == 0u);
        CHECK(sEmpty.totalClears == 0u);
        CHECK(sEmpty.uniqueViewportCount == 0u);
        CHECK(sEmpty.uniqueTexCount == 0u);
        CHECK(sEmpty.texPtrChanges == 0u);

        // Verify reset() clears lastTexPtr_ as well.
        agg.recordClear(0xDEADu, 1u, 0.0f);
        agg.reset();
        agg.recordClear(0xBEEFu, 1u, 0.0f);
        agg.endFrame(true);
        const auto sAfterReset = agg.takeSummary();
        CHECK(sAfterReset.texPtrChanges == 0u);
        CHECK(sAfterReset.uniqueTexCount == 1u);
    }

    if (g_failures != 0) {
        std::fprintf(stderr, "shadow_cascade_probe_test: %d failure(s)\n", g_failures);
        return 1;
    }
    std::printf("shadow_cascade_probe_test: PASS\n");
    return 0;
}
