#include "stutter_probe.h"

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
    using namespace edpe::mem01;

    // 1. Spike threshold filtering and NaN/Inf/negative rejection.
    {
        StutterProbeAggregator agg;
        SpikeKey k{};
        k.kind = StutterCallKind::CreatePS;
        k.dimA = 4096u;
        k.postSwapChain = true;
        k.renderThread = true;

        const double kNan = std::numeric_limits<double>::quiet_NaN();
        const double kInf = std::numeric_limits<double>::infinity();

        CHECK(!agg.recordCallDuration(k, 0.99));
        CHECK(!agg.recordCallDuration(k, 0.0));
        CHECK(!agg.recordCallDuration(k, -5.0));
        CHECK(!agg.recordCallDuration(k, kNan));
        CHECK(!agg.recordCallDuration(k, kInf));
        CHECK(!agg.recordCallDuration(k, -kInf));

        CHECK(agg.recordCallDuration(k, 1.00));
        CHECK(agg.recordCallDuration(k, 25.5));

        agg.endFrame();
        const StutterProbeSummary s = agg.takeSummary();
        CHECK(s.totalFrames == 1u);
        CHECK(s.totalSpikes == 2u);
        CHECK(s.spikeCountsByKind[static_cast<size_t>(StutterCallKind::CreatePS)] == 2u);
        CHECK(approxEqual(s.maxSpikeMs, 25.5));
        CHECK(s.topSpikeCount == 1u);
        CHECK(s.topSpikes[0].count == 2u);
        CHECK(approxEqual(s.topSpikes[0].totalMs, 26.5));
        CHECK(approxEqual(s.topSpikes[0].maxMs, 25.5));
    }

    // 2. Immediate spike log anti-flood token bucket + window refill.
    {
        StutterProbeAggregator agg(1.0, /*burst=*/4u, /*refill=*/2u);
        SpikeKey k{};
        k.kind = StutterCallKind::CreateVS;
        k.dimA = 2048u;

        int emitted = 0;
        for (int i = 0; i < 10; ++i) {
            if (agg.recordCallDuration(k, 2.0)) {
                ++emitted;
            }
        }
        CHECK(emitted == 4);

        const StutterProbeSummary s1 = agg.takeSummary();
        CHECK(s1.totalSpikes == 10u);
        CHECK(s1.suppressedImmediateLogs == 6u);

        // After takeSummary(), token bucket refills by 2.
        int emittedAfterRefill = 0;
        for (int i = 0; i < 5; ++i) {
            if (agg.recordCallDuration(k, 3.0)) {
                ++emittedAfterRefill;
            }
        }
        CHECK(emittedAfterRefill == 2);
        const StutterProbeSummary s2 = agg.takeSummary();
        CHECK(s2.totalSpikes == 5u);
        CHECK(s2.suppressedImmediateLogs == 3u);
    }

    // 3. GPU-04 descriptor legality and eligibility rules (all 5 roadmap §4.2 gates).
    {
        // Legal BindFlags + allowlist MiscFlags.
        CHECK(isGpu04DescriptorLegal(0x4u, 0u));                                         // CONSTANT_BUFFER
        CHECK(isGpu04DescriptorLegal(0x1u, 0u));                                         // VERTEX_BUFFER
        CHECK(isGpu04DescriptorLegal(0x8u, d3d_flags::kMiscBufferStructured));           // SRV + STRUCTURED
        CHECK(isGpu04DescriptorLegal(0x8u, d3d_flags::kMiscBufferAllowRawViews));        // SRV + RAW
        CHECK(isGpu04DescriptorLegal(0x8u, d3d_flags::kAllowedGpu04MiscMask));           // SRV + both

        // Forbidden BindFlags: SO (0x10), RTV (0x20), DSV (0x40), UAV (0x80).
        CHECK(!isGpu04DescriptorLegal(d3d_flags::kBindStreamOutput, 0u));
        CHECK(!isGpu04DescriptorLegal(d3d_flags::kBindRenderTarget, 0u));
        CHECK(!isGpu04DescriptorLegal(d3d_flags::kBindDepthStencil, 0u));
        CHECK(!isGpu04DescriptorLegal(d3d_flags::kBindUnorderedAccess, 0u));
        CHECK(!isGpu04DescriptorLegal(0x8u | d3d_flags::kBindUnorderedAccess, 0u));

        // Disallowed MiscFlags: SHARED (0x2), DRAWINDIRECT_ARGS (0x10), SHARED_KEYEDMUTEX (0x100),
        // SHARED_NTHANDLE (0x800), TILED (0x40000).
        CHECK(!isGpu04DescriptorLegal(0x4u, 0x2u));
        CHECK(!isGpu04DescriptorLegal(0x8u, 0x10u));
        CHECK(!isGpu04DescriptorLegal(0x4u, 0x100u));
        CHECK(!isGpu04DescriptorLegal(0x4u, 0x800u));
        CHECK(!isGpu04DescriptorLegal(0x8u, 0x40000u));

        // 3a. Clean eligible bucket (CB, VB, SRV+STRUCTURED).
        {
            StutterProbeAggregator agg;
            const Gpu04BufferKey cbKey{256u, 0x4u, 0u};
            const Gpu04BufferKey srvKey{4096u, 0x8u, d3d_flags::kMiscBufferStructured};
            agg.recordPostSwapChainBufferDesc(cbKey);
            agg.recordPostSwapChainBufferDesc(srvKey);
            agg.recordUpdateSubresourceDefaultBuffer(cbKey, true, true, 0.05, false);
            agg.recordUpdateSubresourceDefaultBuffer(cbKey, true, true, 0.08, false);
            agg.recordUpdateSubresourceDefaultBuffer(srvKey, true, true, 0.12, false);

            const StutterProbeSummary s = agg.takeSummary();
            CHECK(s.updDefaultTotal == 3u);
            CHECK(s.updDefaultFullTotal == 3u);
            CHECK(s.topGpu04Count == 2u);
            CHECK(s.topGpu04[0].key == cbKey);
            CHECK(isGpu04BucketEligible(s.topGpu04[0]));
            CHECK(s.topGpu04[1].key == srvKey);
            CHECK(isGpu04BucketEligible(s.topGpu04[1]));
        }

        // 3b. Partial pDstBox != nullptr disqualifies bucket.
        {
            StutterProbeAggregator agg;
            const Gpu04BufferKey key{512u, 0x1u, 0u};
            agg.recordPostSwapChainBufferDesc(key);
            agg.recordUpdateSubresourceDefaultBuffer(key, true, true, 0.02, false);
            agg.recordUpdateSubresourceDefaultBuffer(key, false, true, 0.03, false);

            const StutterProbeSummary s = agg.takeSummary();
            CHECK(s.topGpu04Count == 1u);
            CHECK(s.topGpu04[0].partialBoxCalls == 1u);
            CHECK(!isGpu04BucketEligible(s.topGpu04[0]));
        }

        // 3c. Deferred context call disqualifies bucket.
        {
            StutterProbeAggregator agg;
            const Gpu04BufferKey key{512u, 0x4u, 0u};
            agg.recordPostSwapChainBufferDesc(key);
            agg.recordUpdateSubresourceDefaultBuffer(key, true, true, 0.02, false);
            agg.recordUpdateSubresourceDefaultBuffer(key, true, false, 0.02, false);

            const StutterProbeSummary s = agg.takeSummary();
            CHECK(s.topGpu04Count == 1u);
            CHECK(s.topGpu04[0].deferredCalls == 1u);
            CHECK(!isGpu04BucketEligible(s.topGpu04[0]));
        }

        // 3d. Copy* destination hit in a previous window stays sticky across takeSummary()!
        {
            StutterProbeAggregator agg;
            const Gpu04BufferKey key{1024u, 0x4u, 0u};
            agg.recordPostSwapChainBufferDesc(key);
            agg.recordCopyDstDefaultBuffer(key);
            (void)agg.takeSummary(); // Window 1 ends.

            // Window 2: only clean UpdateSubresource calls, but sticky copyDst must still disqualify.
            agg.recordUpdateSubresourceDefaultBuffer(key, true, true, 0.05, false);
            const StutterProbeSummary s2 = agg.takeSummary();
            CHECK(s2.topGpu04Count == 1u);
            CHECK(s2.topGpu04[0].createdPostSwapChain);
            CHECK(s2.topGpu04[0].copyDstHits >= 1u);
            CHECK(!isGpu04BucketEligible(s2.topGpu04[0]));
        }

        // 3e. Pre-swapchain buffer (never recorded via recordPostSwapChainBufferDesc) is ineligible.
        {
            StutterProbeAggregator agg;
            const Gpu04BufferKey key{2048u, 0x4u, 0u};
            agg.recordUpdateSubresourceDefaultBuffer(key, true, true, 0.05, false);
            const StutterProbeSummary s = agg.takeSummary();
            CHECK(s.topGpu04Count == 1u);
            CHECK(!s.topGpu04[0].createdPostSwapChain);
            CHECK(!isGpu04BucketEligible(s.topGpu04[0]));
        }

        // 3f. Forbidden BindFlags or MiscFlags disqualify bucket even with clean calls.
        {
            StutterProbeAggregator agg;
            const Gpu04BufferKey uavKey{4096u, 0x8u | d3d_flags::kBindUnorderedAccess, 0u};
            const Gpu04BufferKey indirectKey{256u, 0x8u, 0x10u};
            agg.recordPostSwapChainBufferDesc(uavKey);
            agg.recordPostSwapChainBufferDesc(indirectKey);
            agg.recordUpdateSubresourceDefaultBuffer(uavKey, true, true, 0.05, false);
            agg.recordUpdateSubresourceDefaultBuffer(indirectKey, true, true, 0.05, false);

            const StutterProbeSummary s = agg.takeSummary();
            CHECK(s.topGpu04Count == 2u);
            CHECK(!isGpu04BucketEligible(s.topGpu04[0]));
            CHECK(!isGpu04BucketEligible(s.topGpu04[1]));
        }
    }

    // 4. Table overflow handling (> 64 unique spike keys and > 64 unique GPU-04 keys).
    {
        StutterProbeAggregator agg;
        for (uint32_t i = 0; i < 80u; ++i) {
            SpikeKey sk{};
            sk.kind = StutterCallKind::CreateTex2D;
            sk.dimA = 64u + i;
            sk.dimB = 64u;
            agg.recordCallDuration(sk, 2.0 + static_cast<double>(i) * 0.1);

            Gpu04BufferKey gk{64u + i * 16u, 0x4u, 0u};
            agg.recordUpdateSubresourceDefaultBuffer(gk, true, true, 0.01, false);
        }

        const StutterProbeSummary s = agg.takeSummary();
        CHECK(s.totalSpikes == 80u);
        CHECK(s.overflowSpikes == 16u);
        CHECK(s.updDefaultTotal == 80u);
        CHECK(s.overflowGpu04 == 16u);
        CHECK(s.topSpikeCount == StutterProbeSummary::kMaxTopEntries);
        CHECK(s.topGpu04Count == StutterProbeSummary::kMaxTopEntries);
    }

    // 5. Top-8 sorting, MapRead/CopyStaging counters, window reset vs full reset().
    {
        StutterProbeAggregator agg;
        for (uint32_t i = 1; i <= 12u; ++i) {
            SpikeKey sk{};
            sk.kind = StutterCallKind::CreateCS;
            sk.dimA = i * 100u;
            agg.recordCallDuration(sk, static_cast<double>(i));

            Gpu04BufferKey gk{i * 64u, 0x4u, 0u};
            agg.recordPostSwapChainBufferDesc(gk);
            for (uint32_t c = 0; c < i; ++c) {
                agg.recordUpdateSubresourceDefaultBuffer(gk, true, true, 0.01, false);
            }
        }

        agg.recordMapRead(5.0, /*doNotWait=*/false, true, false, 1280u, 720u, 28u);
        agg.recordMapRead(0.2, /*doNotWait=*/true, true, false, 1280u, 720u, 28u);
        agg.recordCopyStaging(3.5, /*isSubRegion=*/false, true, false, 1280u, 720u, 28u);
        for (int f = 0; f < 300; ++f) agg.endFrame();

        const StutterProbeSummary s = agg.takeSummary();
        CHECK(s.totalFrames == 300u);
        CHECK(s.mapReadTotal == 2u);
        CHECK(s.mapReadBlockingTotal == 1u);
        CHECK(s.copyStagingTotal == 1u);
        CHECK(s.topSpikeCount == 8u);
        CHECK(approxEqual(s.topSpikes[0].totalMs, 12.0));
        CHECK(approxEqual(s.topSpikes[1].totalMs, 11.0));
        CHECK(s.topGpu04Count == 8u);
        CHECK(s.topGpu04[0].totalCalls == 12u);
        CHECK(s.topGpu04[1].totalCalls == 11u);

        // Next window starts clean while preserving postSwapChain registry.
        const Gpu04BufferKey k12{12u * 64u, 0x4u, 0u};
        agg.recordUpdateSubresourceDefaultBuffer(k12, true, true, 0.01, false);
        const StutterProbeSummary s2 = agg.takeSummary();
        CHECK(s2.totalFrames == 0u);
        CHECK(s2.topGpu04Count == 1u);
        CHECK(s2.topGpu04[0].createdPostSwapChain);
        CHECK(isGpu04BucketEligible(s2.topGpu04[0]));

        // Full reset() clears sticky registries as well.
        agg.reset();
        agg.recordUpdateSubresourceDefaultBuffer(k12, true, true, 0.01, false);
        const StutterProbeSummary s3 = agg.takeSummary();
        CHECK(s3.topGpu04Count == 1u);
        CHECK(!s3.topGpu04[0].createdPostSwapChain);
        CHECK(!isGpu04BucketEligible(s3.topGpu04[0]));
    }

    if (g_failures > 0) {
        std::fprintf(stderr, "stutter_probe_test: %d failure(s)\n", g_failures);
        return 1;
    }
    std::printf("stutter_probe_test: ALL PASS\n");
    return 0;
}
