#include "gpu_pass_profiler.h"

#include <cmath>
#include <iostream>

#define EXPECT_TRUE(cond)                                                                \
    do {                                                                                 \
        if (!(cond)) {                                                                   \
            std::cerr << "FAIL at line " << __LINE__ << ": condition false: " #cond "\n";\
            return 1;                                                                    \
        }                                                                                \
    } while (0)

#define EXPECT_NEAR(a, b, eps)                                                           \
    do {                                                                                 \
        if (std::fabs((a) - (b)) > (eps)) {                                              \
            std::cerr << "FAIL at line " << __LINE__ << ": " << (a) << " != " << (b) << "\n";\
            return 1;                                                                    \
        }                                                                                \
    } while (0)

int main() {
    using namespace edpe;
    constexpr uint32_t kSceneW = 2560u;
    constexpr uint32_t kSceneH = 1440u;

    // 1. Pass 06 Directional Shadow Atlas (3072x1024 D16_UNORM & 6144x2048 D24_UNORM_S8_UINT).
    EXPECT_TRUE(classifyRasterPass(0, 0, 0, 0, true, 3072, 1024, 55, kSceneW, kSceneH, kSceneW, kSceneH)
        == Gpu01Bucket::DirShadow);
    EXPECT_TRUE(classifyRasterPass(0, 0, 0, 0, true, 6144, 2048, 45, kSceneW, kSceneH, kSceneW, kSceneH)
        == Gpu01Bucket::DirShadow);

    // 2. Local Spot-Shadow Atlas (256x256, 512x512, 2048x2048 depth-only D16_UNORM; not main scene DSV).
    EXPECT_TRUE(classifyRasterPass(0, 0, 0, 0, true, 2048, 2048, 55, kSceneW, kSceneH, kSceneW, kSceneH)
        == Gpu01Bucket::SpotShadow);
    EXPECT_TRUE(classifyRasterPass(0, 0, 0, 0, true, 512, 512, 55, kSceneW, kSceneH, kSceneW, kSceneH)
        == Gpu01Bucket::SpotShadow);
    EXPECT_TRUE(classifyRasterPass(0, 0, 0, 0, true, 256, 256, 55, kSceneW, kSceneH, kSceneW, kSceneH)
        == Gpu01Bucket::SpotShadow);
    EXPECT_TRUE(classifyRasterPass(0, 0, 0, 0, true, kSceneW, kSceneH, 20, kSceneW, kSceneH, kSceneW, kSceneH)
        == Gpu01Bucket::OtherRaster);

    // 3. Pass 09-10 G-Buffer (4-MRT at scene resolution).
    EXPECT_TRUE(classifyRasterPass(4, kSceneW, kSceneH, 24, true, kSceneW, kSceneH, 20, kSceneW, kSceneH, kSceneW, kSceneH)
        == Gpu01Bucket::GBuffer);

    // 4. Pass 23-24 Deferred Lighting (1-2 HDR RTVs at scene resolution).
    EXPECT_TRUE(classifyRasterPass(1, kSceneW, kSceneH, 26, true, kSceneW, kSceneH, 20, kSceneW, kSceneH, kSceneW, kSceneH)
        == Gpu01Bucket::DeferredLight);

    // 5. Pass 36-45 Kawase Bloom pyramid (1280x720 down to 80x45 R11G11B10_FLOAT, no DSV).
    EXPECT_TRUE(classifyRasterPass(1, 1280, 720, 26, false, 0, 0, 0, kSceneW, kSceneH, kSceneW, kSceneH)
        == Gpu01Bucket::Bloom);
    EXPECT_TRUE(classifyRasterPass(1, 80, 45, 26, false, 0, 0, 0, kSceneW, kSceneH, kSceneW, kSceneH)
        == Gpu01Bucket::Bloom);

    // 6. Pass 25-26 Radar (512x512) & Pass 28-29 Env Probe (1024x1024 HDR).
    EXPECT_TRUE(classifyRasterPass(1, 512, 512, 41, true, 512, 512, 55, kSceneW, kSceneH, kSceneW, kSceneH)
        == Gpu01Bucket::EnvProbeRadar);
    EXPECT_TRUE(classifyRasterPass(1, 1024, 1024, 26, true, 1024, 1024, 55, kSceneW, kSceneH, kSceneW, kSceneH)
        == Gpu01Bucket::EnvProbeRadar);

    // 7. Pass 52-53 Tonemap / Backbuffer Blit.
    EXPECT_TRUE(classifyRasterPass(1, kSceneW, kSceneH, 28, false, 0, 0, 0, kSceneW, kSceneH, kSceneW, kSceneH)
        == Gpu01Bucket::Tonemap);

    // 8. Compute passes: Pass 07-08 Shadow Filter, Pass 14-16 SSAO, Deferred Light CS, Other CS.
    EXPECT_TRUE(classifyComputePass(1536, 512, 11, kSceneW, kSceneH) == Gpu01Bucket::ShadowFilter);
    EXPECT_TRUE(classifyComputePass(160, 90, 61, kSceneW, kSceneH) == Gpu01Bucket::Ssao);
    EXPECT_TRUE(classifyComputePass(640, 360, 61, kSceneW, kSceneH) == Gpu01Bucket::Ssao);
    EXPECT_TRUE(classifyComputePass(160, 90, 41, kSceneW, kSceneH) == Gpu01Bucket::Ssao);
    EXPECT_TRUE(classifyComputePass(kSceneW, kSceneH, 26, kSceneW, kSceneH) == Gpu01Bucket::DeferredLight);
    EXPECT_TRUE(classifyComputePass(320, 180, 28, kSceneW, kSceneH) == Gpu01Bucket::OtherCompute);

    // 9. Window aggregator averaging and top-K sorting.
    Gpu01WindowAggregator agg;
    const Gpu01PassSignature sigBloom{Gpu01PassKind::Rtv, 1, 1280, 720, 26};
    const Gpu01PassSignature sigSpot{Gpu01PassKind::Dsv, 0, 2048, 2048, 55};
    const Gpu01PassSignature sigSsao{Gpu01PassKind::Cs, 0, 640, 360, 61};

    agg.beginFrameSample(10.0, 4);
    agg.addSpan(Gpu01Bucket::Bloom, sigBloom, 1.2);
    agg.addSpan(Gpu01Bucket::SpotShadow, sigSpot, 3.0);
    agg.addSpan(Gpu01Bucket::Ssao, sigSsao, 0.8);

    agg.beginFrameSample(12.0, 6);
    agg.addSpan(Gpu01Bucket::Bloom, sigBloom, 1.6);
    agg.addSpan(Gpu01Bucket::SpotShadow, sigSpot, 3.4);
    agg.addSpan(Gpu01Bucket::Ssao, sigSsao, 1.0);

    const auto sum = agg.takeSummary();
    EXPECT_TRUE(sum.sampleFrames == 2u);
    EXPECT_NEAR(sum.frameTotalMs, 11.0, 1e-6);
    EXPECT_NEAR(sum.avgSpansPerFrame, 5.0, 1e-6);
    EXPECT_NEAR(sum.bucketMs[static_cast<size_t>(Gpu01Bucket::SpotShadow)], 3.2, 1e-6);
    EXPECT_NEAR(sum.bucketMs[static_cast<size_t>(Gpu01Bucket::Bloom)], 1.4, 1e-6);
    EXPECT_NEAR(sum.bucketMs[static_cast<size_t>(Gpu01Bucket::Ssao)], 0.9, 1e-6);
    EXPECT_TRUE(sum.topSigCount == 3u);
    EXPECT_TRUE(sum.topSigs[0].sig == sigSpot);
    EXPECT_TRUE(sum.topSigs[1].sig == sigBloom);
    EXPECT_TRUE(sum.topSigs[2].sig == sigSsao);
    EXPECT_TRUE(agg.sampleFrames() == 0u);

    std::cout << "All gpu_pass_profiler checks passed successfully\n";
    return 0;
}
