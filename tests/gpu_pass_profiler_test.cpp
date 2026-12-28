#include "gpu_pass_profiler.h"

#include <atomic>
#include <cmath>
#include <iostream>

#ifdef _WIN32
#include <d3d11.h>
#include <wrl/client.h>
#endif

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
    EXPECT_TRUE(sum.topShaderCount == 0u);
    EXPECT_TRUE(agg.sampleFrames() == 0u);

    // 10. Target-bucket shader-hash attribution (DefLight PS/CS, SSAO CS, OthCS) ignores non-target buckets.
    const Gpu01PassSignature sigDefLightPs{Gpu01PassKind::Rtv, 2, kSceneW, kSceneH, 26};
    const Gpu01PassSignature sigDefLightCs{Gpu01PassKind::Cs, 0, kSceneW, kSceneH, 26};
    const Gpu01PassSignature sigOthCs{Gpu01PassKind::Cs, 0, 0, 0, 0};

    agg.beginFrameSample(18.0, 6);
    agg.addSpan(Gpu01Bucket::DeferredLight, sigDefLightPs, 4.6, 0x1111222233334444ull);
    agg.addSpan(Gpu01Bucket::DeferredLight, sigDefLightCs, 1.6, 0x5555666677778888ull);
    agg.addSpan(Gpu01Bucket::OtherCompute, sigOthCs, 1.3, 0x9999AAAABBBBCCCCull);
    agg.addSpan(Gpu01Bucket::Ssao, sigSsao, 0.7, 0xDDDDEEEEFFFF0001ull);
    agg.addSpan(Gpu01Bucket::Bloom, sigBloom, 9.9, 0xCAFEBABE12345678ull);

    agg.beginFrameSample(20.0, 6);
    agg.addSpan(Gpu01Bucket::DeferredLight, sigDefLightPs, 4.4, 0x1111222233334444ull);
    agg.addSpan(Gpu01Bucket::DeferredLight, sigDefLightCs, 1.8, 0x5555666677778888ull);
    agg.addSpan(Gpu01Bucket::OtherCompute, sigOthCs, 1.1, 0x9999AAAABBBBCCCCull);
    agg.addSpan(Gpu01Bucket::Ssao, sigSsao, 0.9, 0xDDDDEEEEFFFF0001ull);
    agg.addSpan(Gpu01Bucket::Bloom, sigBloom, 9.9, 0xCAFEBABE12345678ull);

    const auto shSum = agg.takeSummary();
    EXPECT_TRUE(shSum.topShaderCount == 4u);
    EXPECT_TRUE(shSum.topShaders[0].key.bucket == Gpu01Bucket::DeferredLight);
    EXPECT_TRUE(shSum.topShaders[0].key.kind == Gpu01PassKind::Rtv);
    EXPECT_TRUE(shSum.topShaders[0].key.hash == 0x1111222233334444ull);
    EXPECT_TRUE(shSum.topShaders[0].key.sig == sigDefLightPs);
    EXPECT_NEAR(shSum.topShaders[0].avgMs, 4.5, 1e-6);
    EXPECT_TRUE(shSum.topShaders[1].key.bucket == Gpu01Bucket::DeferredLight);
    EXPECT_TRUE(shSum.topShaders[1].key.kind == Gpu01PassKind::Cs);
    EXPECT_TRUE(shSum.topShaders[1].key.hash == 0x5555666677778888ull);
    EXPECT_TRUE(shSum.topShaders[1].key.sig == sigDefLightCs);
    EXPECT_NEAR(shSum.topShaders[1].avgMs, 1.7, 1e-6);
    EXPECT_TRUE(shSum.topShaders[2].key.bucket == Gpu01Bucket::OtherCompute);
    EXPECT_TRUE(shSum.topShaders[2].key.hash == 0x9999AAAABBBBCCCCull);
    EXPECT_NEAR(shSum.topShaders[2].avgMs, 1.2, 1e-6);
    EXPECT_TRUE(shSum.topShaders[3].key.bucket == Gpu01Bucket::Ssao);
    EXPECT_TRUE(shSum.topShaders[3].key.hash == 0xDDDDEEEEFFFF0001ull);
    EXPECT_NEAR(shSum.topShaders[3].avgMs, 0.8, 1e-6);

    // 11. Dropped-span accounting and top-16 shader tracking beyond 64 unique shaders.
    agg.beginFrameSample(20.0, 1024, 10);
    for (uint64_t i = 1; i <= 80; ++i) {
        agg.addSpan(Gpu01Bucket::DeferredLight, sigDefLightPs, static_cast<double>(i) * 0.01, 0x1000000000000000ull + i);
    }
    agg.beginFrameSample(20.0, 1024, 14);
    for (uint64_t i = 1; i <= 80; ++i) {
        agg.addSpan(Gpu01Bucket::DeferredLight, sigDefLightPs, static_cast<double>(i) * 0.01, 0x1000000000000000ull + i);
    }
    const auto capSum = agg.takeSummary();
    EXPECT_NEAR(capSum.avgDroppedSpansPerFrame, 12.0, 1e-6);
    EXPECT_TRUE(capSum.topShaderCount == Gpu01WindowSummary::kTopShaderCount);
    EXPECT_TRUE(capSum.topShaderCount == 16u);
    EXPECT_TRUE(capSum.topShaders[0].key.hash == 0x1000000000000000ull + 80u);
    EXPECT_NEAR(capSum.topShaders[0].avgMs, 0.80, 1e-6);
    EXPECT_TRUE(capSum.topShaders[15].key.hash == 0x1000000000000000ull + 65u);
    EXPECT_NEAR(capSum.topShaders[15].avgMs, 0.65, 1e-6);

    // 12. resolveEffectiveSceneSize: native, DLSS Performance, fallbacks, and invalid-size guard.
    EXPECT_TRUE((resolveEffectiveSceneSize(2560, 1440, 2560, 1440, 2560, 1440) == SceneSize2D{2560, 1440}));
    EXPECT_TRUE((resolveEffectiveSceneSize(1280, 720, 2560, 1440, 2560, 1440) == SceneSize2D{1280, 720}));
    EXPECT_TRUE((resolveEffectiveSceneSize(0, 0, 1920, 1080, 2560, 1440) == SceneSize2D{1920, 1080}));
    EXPECT_TRUE((resolveEffectiveSceneSize(0, 0, 0, 0, 2560, 1440) == SceneSize2D{2560, 1440}));
    EXPECT_TRUE((resolveEffectiveSceneSize(3840, 2160, 1280, 720, 2560, 1440) == SceneSize2D{1280, 720}));
    EXPECT_TRUE((resolveEffectiveSceneSize(3840, 2160, 3840, 2160, 2560, 1440) == SceneSize2D{2560, 1440}));
    EXPECT_TRUE((resolveEffectiveSceneSize(1280, 720, 0, 0, 0, 0) == SceneSize2D{1280, 720}));

    // 13. classifyRasterPass under DLSS Performance (scene=1280x720, swap=2560x1440).
    constexpr uint32_t kDlssW = 1280u;
    constexpr uint32_t kDlssH = 720u;
    EXPECT_TRUE(classifyRasterPass(4, kDlssW, kDlssH, 24, true, kDlssW, kDlssH, 20, kDlssW, kDlssH, kSceneW, kSceneH)
        == Gpu01Bucket::GBuffer);
    EXPECT_TRUE(classifyRasterPass(1, kDlssW, kDlssH, 26, true, kDlssW, kDlssH, 20, kDlssW, kDlssH, kSceneW, kSceneH)
        == Gpu01Bucket::DeferredLight);
    EXPECT_TRUE(classifyRasterPass(1, kDlssW, kDlssH, 10, true, kDlssW, kDlssH, 20, kDlssW, kDlssH, kSceneW, kSceneH)
        == Gpu01Bucket::DeferredLight);
    EXPECT_TRUE(classifyRasterPass(3, 320, 180, 10, false, 0, 0, 0, kDlssW, kDlssH, kSceneW, kSceneH)
        == Gpu01Bucket::OtherRaster);
    EXPECT_TRUE(classifyRasterPass(1, kSceneW, kSceneH, 28, false, 0, 0, 0, kDlssW, kDlssH, kSceneW, kSceneH)
        == Gpu01Bucket::Tonemap);

    // 14. shouldTrackGpu01RasterShader and shouldTrackGpu01Shader filtering.
    const Gpu01PassSignature sigRingVol{Gpu01PassKind::Rtv, 3, 320, 180, 10};
    const Gpu01PassSignature sigRingAlt{Gpu01PassKind::Rtv, 2, 640, 360, 26};
    const Gpu01PassSignature sigLdrRgba{Gpu01PassKind::Rtv, 1, 1280, 720, 28};
    const Gpu01PassSignature sigLdrSrgb{Gpu01PassKind::Rtv, 1, 1280, 720, 29};
    const Gpu01PassSignature sigLdrBgra{Gpu01PassKind::Rtv, 1, 1280, 720, 87};
    const Gpu01PassSignature sigDsvHdrFmt{Gpu01PassKind::Dsv, 0, 320, 180, 10};

    EXPECT_TRUE(shouldTrackGpu01RasterShader(Gpu01Bucket::DeferredLight, sigDefLightPs));
    EXPECT_TRUE(shouldTrackGpu01RasterShader(Gpu01Bucket::OtherRaster, sigRingVol));
    EXPECT_TRUE(shouldTrackGpu01RasterShader(Gpu01Bucket::OtherRaster, sigRingAlt));
    EXPECT_TRUE(!shouldTrackGpu01RasterShader(Gpu01Bucket::OtherRaster, sigLdrRgba));
    EXPECT_TRUE(!shouldTrackGpu01RasterShader(Gpu01Bucket::OtherRaster, sigLdrSrgb));
    EXPECT_TRUE(!shouldTrackGpu01RasterShader(Gpu01Bucket::OtherRaster, sigLdrBgra));
    EXPECT_TRUE(!shouldTrackGpu01RasterShader(Gpu01Bucket::OtherRaster, sigDsvHdrFmt));
    EXPECT_TRUE(!shouldTrackGpu01RasterShader(Gpu01Bucket::GBuffer, sigRingVol));
    EXPECT_TRUE(!shouldTrackGpu01RasterShader(Gpu01Bucket::Tonemap, sigLdrRgba));
    EXPECT_TRUE(!shouldTrackGpu01RasterShader(Gpu01Bucket::DirShadow, sigSpot));
    EXPECT_TRUE(!shouldTrackGpu01RasterShader(Gpu01Bucket::Bloom, sigBloom));
    EXPECT_TRUE(shouldTrackGpu01Shader(Gpu01Bucket::OtherRaster, sigRingVol));
    EXPECT_TRUE(!shouldTrackGpu01Shader(Gpu01Bucket::OtherRaster, sigLdrRgba));
    EXPECT_TRUE(shouldTrackGpu01Shader(Gpu01Bucket::Ssao, sigSsao));
    EXPECT_TRUE(!shouldTrackGpu01Shader(Gpu01Bucket::DeferredLight, Gpu01PassSignature{}));

    // 15. OtherRaster HDR PS aggregation with distinct RTV signatures (including same hash on two RTVs).
    constexpr uint64_t kSharedRingHash = 0xABCDEF0123456789ull;
    constexpr uint64_t kLdrUiHash = 0x0011223344556677ull;
    const Gpu01PassSignature sigRingFull{Gpu01PassKind::Rtv, 1, kDlssW, kDlssH, 10};

    agg.beginFrameSample(12.0, 5);
    agg.addSpan(Gpu01Bucket::OtherRaster, sigRingVol, 0.50, kSharedRingHash);
    agg.addSpan(Gpu01Bucket::OtherRaster, sigRingAlt, 0.30, kSharedRingHash);
    agg.addSpan(Gpu01Bucket::DeferredLight, sigRingFull, 0.40, 0xFEDCBA9876543210ull);
    agg.addSpan(Gpu01Bucket::OtherRaster, sigLdrRgba, 2.50, kLdrUiHash);

    agg.beginFrameSample(14.0, 5);
    agg.addSpan(Gpu01Bucket::OtherRaster, sigRingVol, 0.70, kSharedRingHash);
    agg.addSpan(Gpu01Bucket::OtherRaster, sigRingAlt, 0.10, kSharedRingHash);
    agg.addSpan(Gpu01Bucket::DeferredLight, sigRingFull, 0.60, 0xFEDCBA9876543210ull);
    agg.addSpan(Gpu01Bucket::OtherRaster, sigLdrRgba, 2.50, kLdrUiHash);

    const auto ringSum = agg.takeSummary();
    EXPECT_TRUE(ringSum.topShaderCount == 3u);
    EXPECT_TRUE(ringSum.topShaders[0].key.bucket == Gpu01Bucket::OtherRaster);
    EXPECT_TRUE(ringSum.topShaders[0].key.hash == kSharedRingHash);
    EXPECT_TRUE(ringSum.topShaders[0].key.sig == sigRingVol);
    EXPECT_NEAR(ringSum.topShaders[0].avgMs, 0.60, 1e-6);
    EXPECT_NEAR(ringSum.topShaders[0].avgSpans, 1.0, 1e-6);

    EXPECT_TRUE(ringSum.topShaders[1].key.bucket == Gpu01Bucket::DeferredLight);
    EXPECT_TRUE(ringSum.topShaders[1].key.hash == 0xFEDCBA9876543210ull);
    EXPECT_TRUE(ringSum.topShaders[1].key.sig == sigRingFull);
    EXPECT_NEAR(ringSum.topShaders[1].avgMs, 0.50, 1e-6);

    EXPECT_TRUE(ringSum.topShaders[2].key.bucket == Gpu01Bucket::OtherRaster);
    EXPECT_TRUE(ringSum.topShaders[2].key.hash == kSharedRingHash);
    EXPECT_TRUE(ringSum.topShaders[2].key.sig == sigRingAlt);
    EXPECT_NEAR(ringSum.topShaders[2].avgMs, 0.20, 1e-6);

    // Verify reset() after takeSummary() leaves aggregator clean.
    EXPECT_TRUE(agg.sampleFrames() == 0u);
    const auto emptySum = agg.takeSummary();
    EXPECT_TRUE(emptySum.sampleFrames == 0u);
    EXPECT_TRUE(emptySum.topShaderCount == 0u);
    EXPECT_TRUE(emptySum.topSigCount == 0u);

    // 16. GPU-09: Sub-sampling gate (1-in-16 for F7 overlay, 1/1 for DEV=1 benchmark).
    {
        uint32_t sampledOverlay = 0u;
        uint32_t sampledDev = 0u;
        for (uint64_t f = 0u; f < 64u; ++f) {
            EXPECT_TRUE(!shouldSampleGpuTimersThisFrame(f, false, false));
            const bool ov = shouldSampleGpuTimersThisFrame(f, false, true);
            EXPECT_TRUE(ov == ((f & 15u) == 0u));
            if (ov) ++sampledOverlay;
            if (shouldSampleGpuTimersThisFrame(f, true, false)) ++sampledDev;
            EXPECT_TRUE(shouldSampleGpuTimersThisFrame(f, true, true));
        }
        EXPECT_TRUE(sampledOverlay == 4u);
        EXPECT_TRUE(sampledDev == 64u);
    }

    // 17. GPU-09: Unified DisjointClockRing across 3 consumers (valid + disjoint + shutdown release).
    {
        DisjointClockRing<4u> ring;
        uint32_t s0 = 99u, s1 = 99u, s2 = 99u;
        uint64_t t0 = 0u, t1 = 0u, t2 = 0u;
        bool needBegin0 = false, needBegin1 = false, needBegin2 = false;

        EXPECT_TRUE(ring.ensureOpen(kGpuTimerConsumerPass, s0, t0, needBegin0));
        EXPECT_TRUE(needBegin0);
        EXPECT_TRUE(ring.ensureOpen(kGpuTimerConsumerGpu01, s1, t1, needBegin1));
        EXPECT_TRUE(!needBegin1 && s1 == s0 && t1 == t0);
        EXPECT_TRUE(ring.ensureOpen(kGpuTimerConsumerGpu05, s2, t2, needBegin2));
        EXPECT_TRUE(!needBegin2 && s2 == s0 && t2 == t0);

        uint32_t closedIdx = 99u;
        EXPECT_TRUE(ring.closeFrame(closedIdx));
        EXPECT_TRUE(closedIdx == s0);
        EXPECT_TRUE(ring.inFlightCount() == 1u);

        uint64_t freq = 0u;
        EXPECT_TRUE(ring.querySlot(s0, t0, freq) == DisjointPollState::kPending);
        uint32_t pendingIdx = 99u;
        EXPECT_TRUE(ring.peekPendingResolve(pendingIdx) && pendingIdx == s0);

        // Disjoint == FALSE -> all 3 consumers share frequency; slot retires only after all 3 release.
        ring.markResolved(pendingIdx, false, 1000000000ull);
        EXPECT_TRUE(!ring.peekPendingResolve(pendingIdx));
        EXPECT_TRUE(ring.querySlot(s0, t0, freq) == DisjointPollState::kValid && freq == 1000000000ull);
        ring.releaseConsumer(s0, t0, kGpuTimerConsumerPass);
        EXPECT_TRUE(ring.inFlightCount() == 1u);
        ring.releaseConsumer(s1, t1, kGpuTimerConsumerGpu01);
        EXPECT_TRUE(ring.inFlightCount() == 1u);
        ring.releaseConsumer(s2, t2, kGpuTimerConsumerGpu05);
        EXPECT_TRUE(ring.inFlightCount() == 0u);

        // Disjoint == TRUE -> ignored cleanly.
        EXPECT_TRUE(ring.ensureOpen(kGpuTimerConsumerPass, s0, t0, needBegin0) && needBegin0);
        EXPECT_TRUE(ring.ensureOpen(kGpuTimerConsumerGpu01, s1, t1, needBegin1) && !needBegin1);
        EXPECT_TRUE(ring.closeFrame(closedIdx));
        ring.markResolved(closedIdx, true, 1000000000ull);
        EXPECT_TRUE(ring.querySlot(s0, t0, freq) == DisjointPollState::kDisjoint);
        ring.releaseConsumer(s0, t0, kGpuTimerConsumerPass);
        ring.releaseAllForConsumer(kGpuTimerConsumerGpu01); // unblocks retirement on shutdown/reset
        EXPECT_TRUE(ring.inFlightCount() == 0u);
    }

#ifdef _WIN32
    // 18. GPU-09: WARP D3D11 unified query lifecycle, DONOTFLUSH poll, and COM destruction proof.
    {
        struct DestroySentinel final : IUnknown {
            std::atomic<ULONG> refs{1};
            std::atomic<int>* destroyed = nullptr;
            explicit DestroySentinel(std::atomic<int>* d) : destroyed(d) {}
            HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
                if (!ppv) return E_POINTER;
                if (riid == __uuidof(IUnknown)) { *ppv = static_cast<IUnknown*>(this); AddRef(); return S_OK; }
                *ppv = nullptr;
                return E_NOINTERFACE;
            }
            ULONG STDMETHODCALLTYPE AddRef() override { return refs.fetch_add(1u) + 1u; }
            ULONG STDMETHODCALLTYPE Release() override {
                const ULONG r = refs.fetch_sub(1u) - 1u;
                if (r == 0u) {
                    if (destroyed) destroyed->fetch_add(1);
                    delete this;
                }
                return r;
            }
        };
        static const GUID kSentinelGuid =
            {0x91e4b3c0, 0x7a21, 0x4b9d, {0x8e, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77}};

        std::atomic<int> destroyedCount{0};
        Microsoft::WRL::ComPtr<ID3D11Device> dev;
        Microsoft::WRL::ComPtr<ID3D11DeviceContext> ctx;
        wchar_t dbgEnv[8]{};
        const DWORD dbgLen = GetEnvironmentVariableW(L"EDPE_TEST_D3D11_DEBUG", dbgEnv, 8);
        const bool wantDebug = (dbgLen == 1u && dbgEnv[0] == L'1');
        HRESULT hr = E_FAIL;
        if (wantDebug) {
            hr = D3D11CreateDevice(
                nullptr, D3D_DRIVER_TYPE_WARP, nullptr, D3D11_CREATE_DEVICE_DEBUG,
                nullptr, 0u, D3D11_SDK_VERSION, dev.GetAddressOf(), nullptr, ctx.GetAddressOf());
        }
        if (FAILED(hr)) {
            hr = D3D11CreateDevice(
                nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0u,
                nullptr, 0u, D3D11_SDK_VERSION, dev.GetAddressOf(), nullptr, ctx.GetAddressOf());
        }
        EXPECT_TRUE(SUCCEEDED(hr) && dev && ctx);

        {
            Microsoft::WRL::ComPtr<ID3D11Query> qDisjoint;
            Microsoft::WRL::ComPtr<ID3D11Query> qStart;
            Microsoft::WRL::ComPtr<ID3D11Query> qEnd;
            D3D11_QUERY_DESC dq{D3D11_QUERY_TIMESTAMP_DISJOINT, 0};
            D3D11_QUERY_DESC tq{D3D11_QUERY_TIMESTAMP, 0};
            EXPECT_TRUE(SUCCEEDED(dev->CreateQuery(&dq, qDisjoint.GetAddressOf())));
            EXPECT_TRUE(SUCCEEDED(dev->CreateQuery(&tq, qStart.GetAddressOf())));
            EXPECT_TRUE(SUCCEEDED(dev->CreateQuery(&tq, qEnd.GetAddressOf())));

            for (ID3D11Query* q : {qDisjoint.Get(), qStart.Get(), qEnd.Get()}) {
                auto* s = new DestroySentinel(&destroyedCount);
                EXPECT_TRUE(SUCCEEDED(q->SetPrivateDataInterface(kSentinelGuid, s)));
                s->Release();
            }

            ctx->Begin(qDisjoint.Get());
            ctx->End(qStart.Get());
            ctx->End(qEnd.Get());
            ctx->End(qDisjoint.Get());
            ctx->Flush();

            D3D11_QUERY_DATA_TIMESTAMP_DISJOINT dData{};
            HRESULT pollHr = S_FALSE;
            for (int tries = 0; tries < 200; ++tries) {
                pollHr = ctx->GetData(qDisjoint.Get(), &dData, sizeof(dData), D3D11_ASYNC_GETDATA_DONOTFLUSH);
                if (pollHr == S_OK) break;
                SwitchToThread();
            }
            EXPECT_TRUE(pollHr == S_OK);
            qDisjoint.Reset();
            qStart.Reset();
            qEnd.Reset();
        }
        ctx->ClearState();
        ctx->Flush();
        EXPECT_TRUE(destroyedCount.load() == 3);
    }
#endif

    std::cout << "All gpu_pass_profiler checks passed successfully\n";
    return 0;
}
