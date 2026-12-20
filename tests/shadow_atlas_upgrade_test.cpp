#include "shadow_atlas_upgrade.h"

#include <cstdint>
#include <cstdio>
#include <limits>
#include <memory>
#include <string_view>

namespace {

int g_failures = 0;

#define EXPECT_TRUE(cond)                                                                \
    do {                                                                                 \
        if (!(cond)) {                                                                   \
            std::fprintf(stderr, "FAIL %s:%d: expected true: %s\n", __FILE__, __LINE__,  \
                         #cond);                                                         \
            ++g_failures;                                                                \
        }                                                                                \
    } while (0)

#define EXPECT_EQ(actual, expected)                                                      \
    do {                                                                                 \
        const auto a_ = (actual);                                                        \
        const auto e_ = (expected);                                                      \
        if (!(a_ == e_)) {                                                               \
            std::fprintf(stderr, "FAIL %s:%d: %s != %s\n", __FILE__, __LINE__,           \
                         #actual, #expected);                                            \
            ++g_failures;                                                                \
        }                                                                                \
    } while (0)

using namespace edpe::vis02;

ShadowAtlasTextureDesc makeValidSunAtlasDesc(uint32_t w = 3072u, uint32_t h = 1024u) {
    ShadowAtlasTextureDesc d{};
    d.width = w;
    d.height = h;
    d.mipLevels = 1u;
    d.arraySize = 1u;
    d.format = kDxgiFormatR16TypelessFmt;
    d.sampleCount = 1u;
    d.bindFlags = kBindDepthStencilFlag | kBindShaderResourceFlag;
    return d;
}

void testModeSanitizationAndNames() {
    EXPECT_EQ(sanitizeShadowAtlasPrecisionMode(-1), ShadowAtlasPrecisionMode::Off);
    EXPECT_EQ(sanitizeShadowAtlasPrecisionMode(0), ShadowAtlasPrecisionMode::Off);
    EXPECT_EQ(sanitizeShadowAtlasPrecisionMode(1), ShadowAtlasPrecisionMode::R24G8);
    EXPECT_EQ(sanitizeShadowAtlasPrecisionMode(2), ShadowAtlasPrecisionMode::R32);
    EXPECT_EQ(sanitizeShadowAtlasPrecisionMode(3), ShadowAtlasPrecisionMode::Off);
    EXPECT_EQ(sanitizeShadowAtlasPrecisionMode(99), ShadowAtlasPrecisionMode::Off);

    EXPECT_EQ(std::string_view(shadowAtlasPrecisionModeName(ShadowAtlasPrecisionMode::Off)), "Off");
    EXPECT_EQ(std::string_view(shadowAtlasPrecisionModeName(ShadowAtlasPrecisionMode::R24G8)), "R24G8");
    EXPECT_EQ(std::string_view(shadowAtlasPrecisionModeName(ShadowAtlasPrecisionMode::R32)), "R32");
}

void testShouldPromoteShadowAtlas() {
    const auto d3072 = makeValidSunAtlasDesc(3072u, 1024u);
    const auto d6144 = makeValidSunAtlasDesc(6144u, 2048u);
    const auto dSquare = makeValidSunAtlasDesc(3072u, 3072u);

    const auto d3072x2048 = makeValidSunAtlasDesc(3072u, 2048u);
    const auto d6144x4096 = makeValidSunAtlasDesc(6144u, 4096u);

    // Off never promotes.
    EXPECT_TRUE(!shouldPromoteShadowAtlas(d3072, ShadowAtlasPrecisionMode::Off));
    EXPECT_TRUE(!shouldPromoteShadowAtlas(d6144x4096, ShadowAtlasPrecisionMode::Off));

    // Valid Cobra sun shadow atlases promote in both R24G8 and R32.
    EXPECT_TRUE(shouldPromoteShadowAtlas(d3072, ShadowAtlasPrecisionMode::R24G8));
    EXPECT_TRUE(shouldPromoteShadowAtlas(d3072, ShadowAtlasPrecisionMode::R32));
    EXPECT_TRUE(shouldPromoteShadowAtlas(d6144, ShadowAtlasPrecisionMode::R24G8));
    EXPECT_TRUE(shouldPromoteShadowAtlas(dSquare, ShadowAtlasPrecisionMode::R32));
    EXPECT_TRUE(shouldPromoteShadowAtlas(d3072x2048, ShadowAtlasPrecisionMode::R24G8));
    EXPECT_TRUE(shouldPromoteShadowAtlas(d3072x2048, ShadowAtlasPrecisionMode::R32));
    EXPECT_TRUE(shouldPromoteShadowAtlas(d6144x4096, ShadowAtlasPrecisionMode::R24G8));
    EXPECT_TRUE(shouldPromoteShadowAtlas(d6144x4096, ShadowAtlasPrecisionMode::R32));

    // Reject MSAA / missing DSV or SRV on 3x2 planetary atlas.
    auto msaa6144x4096 = d6144x4096;
    msaa6144x4096.sampleCount = 2u;
    EXPECT_TRUE(!shouldPromoteShadowAtlas(msaa6144x4096, ShadowAtlasPrecisionMode::R32));
    auto noDsv6144x4096 = d6144x4096;
    noDsv6144x4096.bindFlags = kBindShaderResourceFlag;
    EXPECT_TRUE(!shouldPromoteShadowAtlas(noDsv6144x4096, ShadowAtlasPrecisionMode::R24G8));
    auto noSrv6144x4096 = d6144x4096;
    noSrv6144x4096.bindFlags = kBindDepthStencilFlag;
    EXPECT_TRUE(!shouldPromoteShadowAtlas(noSrv6144x4096, ShadowAtlasPrecisionMode::R32));

    // Reject D16_UNORM (non-typeless).
    auto nonTypeless = d3072;
    nonTypeless.format = kDxgiFormatD16UnormFmt;
    EXPECT_TRUE(!shouldPromoteShadowAtlas(nonTypeless, ShadowAtlasPrecisionMode::R24G8));

    // Reject MSAA.
    auto msaa = d3072;
    msaa.sampleCount = 2u;
    EXPECT_TRUE(!shouldPromoteShadowAtlas(msaa, ShadowAtlasPrecisionMode::R24G8));

    // Reject mip chains or texture arrays.
    auto mipped = d3072;
    mipped.mipLevels = 2u;
    EXPECT_TRUE(!shouldPromoteShadowAtlas(mipped, ShadowAtlasPrecisionMode::R24G8));

    auto arrayed = d3072;
    arrayed.arraySize = 3u;
    EXPECT_TRUE(!shouldPromoteShadowAtlas(arrayed, ShadowAtlasPrecisionMode::R32));

    // Reject missing SRV or DSV bind flags.
    auto dsvOnly = d3072;
    dsvOnly.bindFlags = kBindDepthStencilFlag;
    EXPECT_TRUE(!shouldPromoteShadowAtlas(dsvOnly, ShadowAtlasPrecisionMode::R24G8));

    auto srvOnly = d3072;
    srvOnly.bindFlags = kBindShaderResourceFlag;
    EXPECT_TRUE(!shouldPromoteShadowAtlas(srvOnly, ShadowAtlasPrecisionMode::R24G8));

    // Reject local shadow / viewport / generic 3:2 sizes.
    EXPECT_TRUE(!shouldPromoteShadowAtlas(makeValidSunAtlasDesc(512u, 512u), ShadowAtlasPrecisionMode::R24G8));
    EXPECT_TRUE(!shouldPromoteShadowAtlas(makeValidSunAtlasDesc(1024u, 1024u), ShadowAtlasPrecisionMode::R32));
    EXPECT_TRUE(!shouldPromoteShadowAtlas(makeValidSunAtlasDesc(2560u, 1440u), ShadowAtlasPrecisionMode::R32));
    EXPECT_TRUE(!shouldPromoteShadowAtlas(makeValidSunAtlasDesc(1440u, 960u), ShadowAtlasPrecisionMode::R32));
    EXPECT_TRUE(!shouldPromoteShadowAtlas(makeValidSunAtlasDesc(2160u, 1440u), ShadowAtlasPrecisionMode::R32));
    EXPECT_TRUE(!shouldPromoteShadowAtlas(makeValidSunAtlasDesc(3000u, 2000u), ShadowAtlasPrecisionMode::R24G8));
}

void testFormatMappings() {
    EXPECT_EQ(promotedTextureFormat(ShadowAtlasPrecisionMode::Off), kDxgiFormatR16TypelessFmt);
    EXPECT_EQ(promotedTextureFormat(ShadowAtlasPrecisionMode::R24G8), kDxgiFormatR24G8Typeless);
    EXPECT_EQ(promotedTextureFormat(ShadowAtlasPrecisionMode::R32), kDxgiFormatR32Typeless);

    // DSV mapping.
    EXPECT_EQ(mapPromotedDsvFormat(kDxgiFormatD16UnormFmt, ShadowAtlasPrecisionMode::Off),
              kDxgiFormatD16UnormFmt);
    EXPECT_EQ(mapPromotedDsvFormat(kDxgiFormatD16UnormFmt, ShadowAtlasPrecisionMode::R24G8),
              kDxgiFormatD24UnormS8Uint);
    EXPECT_EQ(mapPromotedDsvFormat(kDxgiFormatUnknown, ShadowAtlasPrecisionMode::R24G8),
              kDxgiFormatD24UnormS8Uint);
    EXPECT_EQ(mapPromotedDsvFormat(kDxgiFormatR16TypelessFmt, ShadowAtlasPrecisionMode::R24G8),
              kDxgiFormatD24UnormS8Uint);
    EXPECT_EQ(mapPromotedDsvFormat(kDxgiFormatD16UnormFmt, ShadowAtlasPrecisionMode::R32),
              kDxgiFormatD32Float);
    EXPECT_EQ(mapPromotedDsvFormat(kDxgiFormatUnknown, ShadowAtlasPrecisionMode::R32),
              kDxgiFormatD32Float);
    // Unexpected format passes through unchanged.
    EXPECT_EQ(mapPromotedDsvFormat(28u, ShadowAtlasPrecisionMode::R24G8), 28u);

    // SRV mapping.
    EXPECT_EQ(mapPromotedSrvFormat(kDxgiFormatR16Unorm, ShadowAtlasPrecisionMode::Off),
              kDxgiFormatR16Unorm);
    EXPECT_EQ(mapPromotedSrvFormat(kDxgiFormatR16Unorm, ShadowAtlasPrecisionMode::R24G8),
              kDxgiFormatR24UnormX8Typeless);
    EXPECT_EQ(mapPromotedSrvFormat(kDxgiFormatUnknown, ShadowAtlasPrecisionMode::R24G8),
              kDxgiFormatR24UnormX8Typeless);
    EXPECT_EQ(mapPromotedSrvFormat(kDxgiFormatR16TypelessFmt, ShadowAtlasPrecisionMode::R24G8),
              kDxgiFormatR24UnormX8Typeless);
    EXPECT_EQ(mapPromotedSrvFormat(kDxgiFormatR16Unorm, ShadowAtlasPrecisionMode::R32),
              kDxgiFormatR32Float);
    EXPECT_EQ(mapPromotedSrvFormat(kDxgiFormatUnknown, ShadowAtlasPrecisionMode::R32),
              kDxgiFormatR32Float);
    EXPECT_EQ(mapPromotedSrvFormat(28u, ShadowAtlasPrecisionMode::R32), 28u);

    // SunShadowCascadeTracker format predicate.
    EXPECT_TRUE(isSunShadowDsvFormat(kDxgiFormatR16TypelessFmt));
    EXPECT_TRUE(isSunShadowDsvFormat(kDxgiFormatD16UnormFmt));
    EXPECT_TRUE(isSunShadowDsvFormat(kDxgiFormatR24G8Typeless));
    EXPECT_TRUE(isSunShadowDsvFormat(kDxgiFormatD24UnormS8Uint));
    EXPECT_TRUE(isSunShadowDsvFormat(kDxgiFormatR32Typeless));
    EXPECT_TRUE(isSunShadowDsvFormat(kDxgiFormatD32Float));
    EXPECT_TRUE(!isSunShadowDsvFormat(kDxgiFormatR16Unorm));
    EXPECT_TRUE(!isSunShadowDsvFormat(28u));
}

void testDepthBiasScalingAndCopyCompatibility() {
    EXPECT_EQ(scaleDepthBiasForR24G8(0), 0);
    EXPECT_EQ(scaleDepthBiasForR24G8(1), 256);
    EXPECT_EQ(scaleDepthBiasForR24G8(-1), -256);
    EXPECT_EQ(scaleDepthBiasForR24G8(100), 25600);
    EXPECT_EQ(scaleDepthBiasForR24G8(-500), -128000);

    // Overflow clamping.
    EXPECT_EQ(scaleDepthBiasForR24G8(10000000), std::numeric_limits<int32_t>::max());
    EXPECT_EQ(scaleDepthBiasForR24G8(std::numeric_limits<int32_t>::max()),
              std::numeric_limits<int32_t>::max());
    EXPECT_EQ(scaleDepthBiasForR24G8(-10000000), std::numeric_limits<int32_t>::min());
    EXPECT_EQ(scaleDepthBiasForR24G8(std::numeric_limits<int32_t>::min()),
              std::numeric_limits<int32_t>::min());

    EXPECT_TRUE(!needsCompanionRasterizerState(ShadowAtlasPrecisionMode::Off, 10));
    EXPECT_TRUE(!needsCompanionRasterizerState(ShadowAtlasPrecisionMode::R32, 10));
    EXPECT_TRUE(!needsCompanionRasterizerState(ShadowAtlasPrecisionMode::R24G8, 0));
    EXPECT_TRUE(needsCompanionRasterizerState(ShadowAtlasPrecisionMode::R24G8, 1));
    EXPECT_TRUE(needsCompanionRasterizerState(ShadowAtlasPrecisionMode::R24G8, -5));

    // Copy compatibility matrix.
    EXPECT_TRUE(!isIncompatibleShadowAtlasCopy(
        ShadowAtlasPrecisionMode::Off, kDxgiFormatR16TypelessFmt,
        ShadowAtlasPrecisionMode::Off, kDxgiFormatR16TypelessFmt));
    EXPECT_TRUE(!isIncompatibleShadowAtlasCopy(
        ShadowAtlasPrecisionMode::R24G8, kDxgiFormatR24G8Typeless,
        ShadowAtlasPrecisionMode::R24G8, kDxgiFormatR24G8Typeless));
    EXPECT_TRUE(isIncompatibleShadowAtlasCopy(
        ShadowAtlasPrecisionMode::R24G8, kDxgiFormatR24G8Typeless,
        ShadowAtlasPrecisionMode::R32, kDxgiFormatR32Typeless));
    EXPECT_TRUE(isIncompatibleShadowAtlasCopy(
        ShadowAtlasPrecisionMode::R24G8, kDxgiFormatR24G8Typeless,
        ShadowAtlasPrecisionMode::Off, kDxgiFormatR16TypelessFmt));
    EXPECT_TRUE(isIncompatibleShadowAtlasCopy(
        ShadowAtlasPrecisionMode::Off, kDxgiFormatD16UnormFmt,
        ShadowAtlasPrecisionMode::R32, kDxgiFormatR32Typeless));
    EXPECT_TRUE(!isIncompatibleShadowAtlasCopy(
        ShadowAtlasPrecisionMode::R32, kDxgiFormatR32Typeless,
        ShadowAtlasPrecisionMode::Off, kDxgiFormatR32Typeless));
}

void testRegistryLifecycleAndAbaSafety() {
    ShadowAtlasUpgradeRegistry reg;
    EXPECT_TRUE(!reg.hasPromotedTextures());
    EXPECT_EQ(reg.promotedTextureCount(), 0u);

    constexpr uintptr_t kTexA = 0x100000u;
    constexpr uintptr_t kTexB = 0x200000u;

    {
        auto sentinelA = reg.registerPromotedTextureWithSentinel(kTexA, ShadowAtlasPrecisionMode::R24G8);
        EXPECT_TRUE(reg.hasPromotedTextures());
        EXPECT_EQ(reg.promotedTextureCount(), 1u);
        EXPECT_EQ(reg.lookupPromotedTextureKey(kTexA), ShadowAtlasPrecisionMode::R24G8);
        EXPECT_EQ(reg.lookupPromotedTextureKey(kTexB), ShadowAtlasPrecisionMode::Off);
    }
    // Sentinel destroyed -> automatic eviction.
    EXPECT_TRUE(!reg.hasPromotedTextures());
    EXPECT_EQ(reg.lookupPromotedTextureKey(kTexA), ShadowAtlasPrecisionMode::Off);

    // ABA race test: stale sentinel from generation 1 must NOT evict generation 2 at same address.
    {
        auto sentinelOld = reg.registerPromotedTextureWithSentinel(kTexA, ShadowAtlasPrecisionMode::R24G8);
        auto sentinelNew = reg.registerPromotedTextureWithSentinel(kTexA, ShadowAtlasPrecisionMode::R32);
        EXPECT_EQ(reg.lookupPromotedTextureKey(kTexA), ShadowAtlasPrecisionMode::R32);

        sentinelOld.fire();
        EXPECT_EQ(reg.lookupPromotedTextureKey(kTexA), ShadowAtlasPrecisionMode::R32);
        EXPECT_EQ(reg.promotedTextureCount(), 1u);

        sentinelNew.fire();
        EXPECT_EQ(reg.lookupPromotedTextureKey(kTexA), ShadowAtlasPrecisionMode::Off);
        EXPECT_EQ(reg.promotedTextureCount(), 0u);
    }

    // Companion RS registration, ABA safety, and reset.
    constexpr uintptr_t kRs1 = 0x300000u;
    int fakeCompanion1 = 1;
    int fakeCompanion2 = 2;
    const uint64_t g1 = reg.registerCompanionRsKey(kRs1, &fakeCompanion1);
    EXPECT_TRUE(reg.hasCompanionRs());
    EXPECT_EQ(reg.lookupCompanionRsKeyRaw(kRs1), static_cast<void*>(&fakeCompanion1));

    const uint64_t g2 = reg.registerCompanionRsKey(kRs1, &fakeCompanion2);
    EXPECT_EQ(reg.lookupCompanionRsKeyRaw(kRs1), static_cast<void*>(&fakeCompanion2));
    // Stale generation unregister must be ignored.
    reg.unregisterCompanionRsKey(kRs1, g1);
    EXPECT_EQ(reg.lookupCompanionRsKeyRaw(kRs1), static_cast<void*>(&fakeCompanion2));
    // Current generation unregister removes it.
    reg.unregisterCompanionRsKey(kRs1, g2);
    EXPECT_TRUE(!reg.hasCompanionRs());
    EXPECT_EQ(reg.lookupCompanionRsKeyRaw(kRs1), static_cast<void*>(nullptr));

    // One-shot copy mismatch flag.
    EXPECT_TRUE(!reg.copyMismatchDetected());
    EXPECT_TRUE(reg.markCopyMismatchOnce());
    EXPECT_TRUE(reg.copyMismatchDetected());
    EXPECT_TRUE(!reg.markCopyMismatchOnce());

    reg.reset();
    EXPECT_TRUE(!reg.copyMismatchDetected());
    EXPECT_TRUE(!reg.hasPromotedTextures());
    EXPECT_TRUE(!reg.hasCompanionRs());

    // Sentinel outliving registry must be a safe no-op (no UAF).
    ShadowAtlasUpgradeRegistry::PortableTextureSentinel danglingSentinel;
    {
        auto tempReg = std::make_unique<ShadowAtlasUpgradeRegistry>();
        danglingSentinel = tempReg->registerPromotedTextureWithSentinel(kTexB, ShadowAtlasPrecisionMode::R32);
        EXPECT_EQ(tempReg->lookupPromotedTextureKey(kTexB), ShadowAtlasPrecisionMode::R32);
    }
    danglingSentinel.fire();
}

} // namespace

int main() {
    testModeSanitizationAndNames();
    testShouldPromoteShadowAtlas();
    testFormatMappings();
    testDepthBiasScalingAndCopyCompatibility();
    testRegistryLifecycleAndAbaSafety();

    if (g_failures != 0) {
        std::fprintf(stderr, "shadow_atlas_upgrade_test: %d failure(s)\n", g_failures);
        return 1;
    }
    std::printf("shadow_atlas_upgrade_test: ALL PASS\n");
    return 0;
}
