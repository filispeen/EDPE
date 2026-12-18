#include "edhm_hud_compat.h"

#include <cstdint>
#include <iostream>

#define EXPECT_TRUE(cond)                                                                \
    do {                                                                                 \
        if (!(cond)) {                                                                   \
            std::cerr << "FAIL at line " << __LINE__ << ": condition false: " #cond "\n";\
            return 1;                                                                    \
        }                                                                                \
    } while (0)

#define EXPECT_FALSE(cond) EXPECT_TRUE(!(cond))

int main() {
    using namespace edpe::edhm_hud;
    using edpe::mod_compat::EdhmCompatMode;

    constexpr uint64_t kMutatedEdhmPs = 0xDEADBEEF12345678ull;

    // 1. All 16 pure UI VS-only hashes match regardless of psHash
    const uint64_t vsOnlyHashes[16] = {
        0x81216C77F90DEDD6ull, 0x9A80F437CC6C9D3Cull,
        0x1989E6D3B405FDE0ull, 0x925ACEDA0153AA5Bull,
        0xB7790CBFC6554097ull,
        0xE508648660A352B2ull, 0x1A6EE8FA9FE4F7B6ull,
        0x5DA53D8B0133341Eull, 0x78851FEC3D9213EDull,
        0xDF3503CD07F9B10Cull, 0x5453D19B6D362364ull,
        0x44DDCDEBAEA137D8ull, 0xA2C2D5510BF1926Dull,
        0x9B34C331902DC1EDull, 0x9611A454527F7FEBull,
        0xB932058F26B76691ull
    };
    for (uint64_t vs : vsOnlyHashes) {
        EXPECT_TRUE(isPureUiVsOnly(vs));
        EXPECT_TRUE(isHudShaderPairExact(vs, kMutatedEdhmPs));
        EXPECT_TRUE(isCandidateHudGlassOrStencilVs(vs));
    }

    // 2. Orphaned 0xCC5404AECB474CECull and Issue #11 world shader 0xB12F7A618E1BDE98ull are rejected
    EXPECT_FALSE(isCandidateHudGlassOrStencilVs(0xCC5404AECB474CECull));
    EXPECT_FALSE(isHudShaderPairExact(0xB12F7A618E1BDE98ull, kMutatedEdhmPs));
    EXPECT_FALSE(isPairedHudVsForTier1Fallback(0xB12F7A618E1BDE98ull, true));

    // 3. Paired HUD VS hashes fail exact match on mutated PS, but succeed via Tier-1 ONLY when gated
    const uint64_t pairedNonWorldSharedVs[] = {
        0x2CECEC3065EF0D4Aull, 0x0465548F9DE478A3ull,
        0xF8D8A92E96419901ull, 0x1989B75BF034ECC3ull,
        0xC7FA0C0F5DD49180ull, 0x922068CF3AB866A7ull,
        0xA47A3315FFF5E2E4ull,
        0x27CC03C6B975C020ull, 0x320587120A79EEC0ull,
        0x1012E00B3CB44469ull, 0xA3E5D3FCBC1165F8ull, 0x1E8D013722FE71B8ull,
        0x12382D2EA45E9632ull, 0xF576B509683F05FCull,
        0xC31238331D8AC3D4ull, 0x9B1195D037242B7Aull
    };

    HudCompatEvalContext ctx{};
    ctx.mode = EdhmCompatMode::Auto;
    ctx.edhmDetected = true;
    ctx.isHdrTarget = true;
    ctx.pass35Latched = true;
    ctx.cockpitHoloLatched = false;
    ctx.depthWriteZero = true;
    ctx.isFrostedBackdrop = false;
    ctx.isDarkenBlend = false;

    for (uint64_t vs : pairedNonWorldSharedVs) {
        EXPECT_FALSE(isHudShaderPairExact(vs, kMutatedEdhmPs));
        EXPECT_TRUE(evaluateHudDrawCompat(vs, kMutatedEdhmPs, ctx) == HudMatchKind::Tier1VsFallback);

        // Must reject if Pass 35 is not latched
        auto noLatch = ctx;
        noLatch.pass35Latched = false;
        EXPECT_TRUE(evaluateHudDrawCompat(vs, kMutatedEdhmPs, noLatch) == HudMatchKind::None);

        // Must reject if DepthWriteMask != ZERO
        auto depthWriteOn = ctx;
        depthWriteOn.depthWriteZero = false;
        EXPECT_TRUE(evaluateHudDrawCompat(vs, kMutatedEdhmPs, depthWriteOn) == HudMatchKind::None);

        // Must reject if frosted backdrop or darken blend
        auto frosted = ctx;
        frosted.isFrostedBackdrop = true;
        EXPECT_TRUE(evaluateHudDrawCompat(vs, kMutatedEdhmPs, frosted) == HudMatchKind::None);

        auto darken = ctx;
        darken.isDarkenBlend = true;
        EXPECT_TRUE(evaluateHudDrawCompat(vs, kMutatedEdhmPs, darken) == HudMatchKind::None);
    }

    // 4. World-shared 3D holo VS and space-dust VS require cockpitHoloLatched
    const uint64_t cockpitLatchedVs[5] = {
        0x5559BD94B6852E83ull, 0x8F0406C30FE7F2DCull,
        0x9BFC7FD232328391ull, 0x72A645B0F8726E57ull, 0xE904D334BC8B11EAull
    };
    for (uint64_t vs : cockpitLatchedVs) {
        EXPECT_TRUE(evaluateHudDrawCompat(vs, kMutatedEdhmPs, ctx) == HudMatchKind::None);
        auto cockpitCtx = ctx;
        cockpitCtx.cockpitHoloLatched = true;
        EXPECT_TRUE(evaluateHudDrawCompat(vs, kMutatedEdhmPs, cockpitCtx) == HudMatchKind::Tier1VsFallback);
    }

    // 5. Mode gating: Auto without EDHM = Off; Force without EDHM = On; Off with EDHM = Off
    {
        auto autoNoEdhm = ctx;
        autoNoEdhm.edhmDetected = false;
        autoNoEdhm.structuralHudMatchEnabled = false;
        EXPECT_TRUE(evaluateHudDrawCompat(0x1989B75BF034ECC3ull, kMutatedEdhmPs, autoNoEdhm) == HudMatchKind::None);

        auto forceNoEdhm = autoNoEdhm;
        forceNoEdhm.mode = EdhmCompatMode::Force;
        EXPECT_TRUE(evaluateHudDrawCompat(0x1989B75BF034ECC3ull, kMutatedEdhmPs, forceNoEdhm) == HudMatchKind::Tier1VsFallback);

        auto offWithEdhm = ctx;
        offWithEdhm.mode = EdhmCompatMode::Off;
        offWithEdhm.structuralHudMatchEnabled = false;
        EXPECT_TRUE(evaluateHudDrawCompat(0x1989B75BF034ECC3ull, kMutatedEdhmPs, offWithEdhm) == HudMatchKind::None);
    }

    // 6. Exact pairs still return ExactMatch even when EdhmCompatMode == Off
    {
        auto offCtx = ctx;
        offCtx.mode = EdhmCompatMode::Off;
        EXPECT_TRUE(evaluateHudDrawCompat(0x1989B75BF034ECC3ull, 0xDB79AE788E049DFDull, offCtx) == HudMatchKind::ExactMatch);
        EXPECT_TRUE(evaluateHudDrawCompat(0x5559BD94B6852E83ull, 0xEA02FAC2BD6C643Cull, offCtx) == HudMatchKind::ExactMatch);
    }

    // 7. Phase 19.3: VIS-04 resolution-independent blurred HDR t0 backdrop size check
    EXPECT_TRUE(isBlurredHdrBackdropTextureSize(240, 135, 1920, 1080));   // 1080p
    EXPECT_TRUE(isBlurredHdrBackdropTextureSize(320, 180, 2560, 1440));   // 1440p
    EXPECT_TRUE(isBlurredHdrBackdropTextureSize(480, 270, 3840, 2160));   // 4K
    EXPECT_TRUE(isBlurredHdrBackdropTextureSize(430, 180, 3440, 1440));   // Ultrawide
    EXPECT_TRUE(isBlurredHdrBackdropTextureSize(242, 133, 1920, 1080));   // +/- 2px tolerance
    EXPECT_FALSE(isBlurredHdrBackdropTextureSize(243, 135, 1920, 1080));  // > 2px
    EXPECT_FALSE(isBlurredHdrBackdropTextureSize(128, 128, 1920, 1080));  // UI icon
    EXPECT_FALSE(isBlurredHdrBackdropTextureSize(1920, 1080, 1920, 1080));// Fullscreen
    EXPECT_FALSE(isBlurredHdrBackdropTextureSize(0, 0, 1920, 1080));      // Zero tex
    EXPECT_FALSE(isBlurredHdrBackdropTextureSize(8, 8, 32, 32));          // Tiny render target

    // 8. Phase 19.3: Custom [HUD] hex shader allowlist parser and matching
    {
        const auto parsed = parseHexShaderHashList("0x1122334455667788, AABBCCDDEEFF0011 ; invalid, 0x0, 0x1122334455667788");
        EXPECT_TRUE(parsed.size() == 2);
        EXPECT_TRUE(parsed[0] == 0x1122334455667788ull);
        EXPECT_TRUE(parsed[1] == 0xAABBCCDDEEFF0011ull);

        CustomHudShaderAllowlist allow{};
        allow.pixelShaders = parsed;
        allow.vertexShaders = parseHexShaderHashList("0xFEEDFACECAFEBABE");
        EXPECT_TRUE(allow.matches(0x1234ull, 0x1122334455667788ull));
        EXPECT_TRUE(allow.matches(0xFEEDFACECAFEBABEull, 0x5678ull));
        EXPECT_FALSE(allow.matches(0x1234ull, 0x5678ull));

        auto customCtx = ctx;
        customCtx.edhmDetected = false;
        customCtx.structuralHudMatchEnabled = false;
        customCtx.customAllowlist = &allow;
        EXPECT_TRUE(evaluateHudDrawCompat(0xFEEDFACECAFEBABEull, 0x9999ull, customCtx) == HudMatchKind::CustomAllowlist);

        // Must still reject blurred t0 backdrop when structuralHudMatchEnabled is on
        auto blurredCtx = customCtx;
        blurredCtx.structuralHudMatchEnabled = true;
        blurredCtx.isBlurredBackdropT0 = true;
        EXPECT_TRUE(evaluateHudDrawCompat(0xFEEDFACECAFEBABEull, 0x9999ull, blurredCtx) == HudMatchKind::None);
    }

    // 9. Phase 19.3: StructuralMatch covers Frontier PS churn when EDHM is not installed
    {
        auto structCtx = ctx;
        structCtx.edhmDetected = false;
        structCtx.structuralHudMatchEnabled = true;
        EXPECT_TRUE(evaluateHudDrawCompat(0x1989B75BF034ECC3ull, kMutatedEdhmPs, structCtx) == HudMatchKind::StructuralMatch);

        auto blurredStruct = structCtx;
        blurredStruct.isBlurredBackdropT0 = true;
        EXPECT_TRUE(evaluateHudDrawCompat(0x1989B75BF034ECC3ull, kMutatedEdhmPs, blurredStruct) == HudMatchKind::None);

        auto offStruct = structCtx;
        offStruct.structuralHudMatchEnabled = false;
        EXPECT_TRUE(evaluateHudDrawCompat(0x1989B75BF034ECC3ull, kMutatedEdhmPs, offStruct) == HudMatchKind::None);
    }

    // 10. 3D ship/target hologram billboards: preserve in scene + HoloMotionMask when EDHM is armed
    {
        EXPECT_TRUE(isHoloBillboardVs(0x5559BD94B6852E83ull));
        EXPECT_TRUE(isHoloBillboardVs(0x8F0406C30FE7F2DCull));
        EXPECT_FALSE(isHoloBillboardVs(0x81216C77F90DEDD6ull));
        EXPECT_TRUE(shouldPreserveHoloBillboardInScene(0x5559BD94B6852E83ull, EdhmCompatMode::Auto, true));
        EXPECT_TRUE(shouldPreserveHoloBillboardInScene(0x8F0406C30FE7F2DCull, EdhmCompatMode::Auto, true));
        EXPECT_FALSE(shouldPreserveHoloBillboardInScene(0x5559BD94B6852E83ull, EdhmCompatMode::Auto, false));
        EXPECT_TRUE(shouldPreserveHoloBillboardInScene(0x5559BD94B6852E83ull, EdhmCompatMode::Force, false));
        EXPECT_FALSE(shouldPreserveHoloBillboardInScene(0x5559BD94B6852E83ull, EdhmCompatMode::Off, true));
        EXPECT_FALSE(shouldPreserveHoloBillboardInScene(0x81216C77F90DEDD6ull, EdhmCompatMode::Auto, true));
    }

    std::cout << "All edhm_hud_compat_test checks passed successfully\n";
    return 0;
}
