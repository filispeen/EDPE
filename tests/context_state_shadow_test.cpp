#include "context_state_shadow.h"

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
    edpe::ContextShadowState state{};

    // 1. Initially invalid: cannot reject by shadow.
    auto hint = state.snapshot();
    EXPECT_FALSE(hint.hasVs);
    EXPECT_TRUE(hint.vs == nullptr);
    EXPECT_FALSE(hint.hasDs);
    EXPECT_FALSE(hint.dsNonNull);
    EXPECT_FALSE(edpe::ContextShadowState::canRejectNonSkinnedByShadow(hint, true));
    EXPECT_FALSE(edpe::ContextShadowState::canRejectNonSkinnedByShadow(hint, false));

    // 2. Setting vertex shader marks VS valid (even nullptr for unbound VS).
    auto* fakeVs = reinterpret_cast<ID3D11VertexShader*>(0x12345670ull);
    state.onVSSetShader(fakeVs);
    hint = state.snapshot();
    EXPECT_TRUE(hint.hasVs);
    EXPECT_TRUE(hint.vs == static_cast<void*>(fakeVs));
    EXPECT_FALSE(hint.hasDs);

    state.onVSSetShader(nullptr);
    hint = state.snapshot();
    EXPECT_TRUE(hint.hasVs);
    EXPECT_TRUE(hint.vs == nullptr);
    state.onVSSetShader(fakeVs);

    // 3. Null depth-stencil state rejects non-skinned draws regardless of stencilRef / mode.
    state.onOMSetDepthStencilState(nullptr, 0x10u);
    hint = state.snapshot();
    EXPECT_TRUE(hint.hasDs);
    EXPECT_FALSE(hint.dsNonNull);
    EXPECT_TRUE(edpe::ContextShadowState::canRejectNonSkinnedByShadow(hint, true));
    EXPECT_TRUE(edpe::ContextShadowState::canRejectNonSkinnedByShadow(hint, false));

    // 4. Non-null depth-stencil state gating:
    //    onFoot == true  -> requires (stencilRef & 0x90) == 0x10 (rejects 0x00, 0x20, 0x80, 0x90)
    //    onFoot == false -> requires (stencilRef & 0x90) != 0x00 (accepts 0x10, 0x80, 0x90; rejects 0x00, 0x20)
    auto* fakeDs = reinterpret_cast<const ID3D11DepthStencilState*>(0xABCDEF00ull);

    state.onOMSetDepthStencilState(fakeDs, 0x00u);
    hint = state.snapshot();
    EXPECT_TRUE(hint.hasDs);
    EXPECT_TRUE(hint.dsNonNull);
    EXPECT_TRUE(edpe::ContextShadowState::canRejectNonSkinnedByShadow(hint, true));
    EXPECT_TRUE(edpe::ContextShadowState::canRejectNonSkinnedByShadow(hint, false));

    state.onOMSetDepthStencilState(fakeDs, 0x20u);
    hint = state.snapshot();
    EXPECT_TRUE(edpe::ContextShadowState::canRejectNonSkinnedByShadow(hint, true));
    EXPECT_TRUE(edpe::ContextShadowState::canRejectNonSkinnedByShadow(hint, false));

    state.onOMSetDepthStencilState(fakeDs, 0x10u);
    hint = state.snapshot();
    EXPECT_FALSE(edpe::ContextShadowState::canRejectNonSkinnedByShadow(hint, true));
    EXPECT_FALSE(edpe::ContextShadowState::canRejectNonSkinnedByShadow(hint, false));

    state.onOMSetDepthStencilState(fakeDs, 0x80u);
    hint = state.snapshot();
    EXPECT_TRUE(edpe::ContextShadowState::canRejectNonSkinnedByShadow(hint, true));
    EXPECT_FALSE(edpe::ContextShadowState::canRejectNonSkinnedByShadow(hint, false));

    state.onOMSetDepthStencilState(fakeDs, 0x90u);
    hint = state.snapshot();
    EXPECT_TRUE(edpe::ContextShadowState::canRejectNonSkinnedByShadow(hint, true));
    EXPECT_FALSE(edpe::ContextShadowState::canRejectNonSkinnedByShadow(hint, false));

    // 5. ExecuteCommandList(true) preserves shadow state; ExecuteCommandList(false) invalidates it.
    state.onExecuteCommandList(true);
    hint = state.snapshot();
    EXPECT_TRUE(hint.hasVs);
    EXPECT_TRUE(hint.vs == static_cast<void*>(fakeVs));
    EXPECT_TRUE(hint.hasDs);
    EXPECT_TRUE(hint.dsNonNull);
    EXPECT_TRUE(hint.stencilRef == 0x90u);

    state.onExecuteCommandList(false);
    hint = state.snapshot();
    EXPECT_FALSE(hint.hasVs);
    EXPECT_TRUE(hint.vs == nullptr);
    EXPECT_FALSE(hint.hasDs);
    EXPECT_FALSE(hint.dsNonNull);
    EXPECT_TRUE(hint.stencilRef == 0u);
    EXPECT_FALSE(edpe::ContextShadowState::canRejectNonSkinnedByShadow(hint, true));

    // 6. onClearState and invalidate reset both VS and DS shadow state.
    state.onVSSetShader(fakeVs);
    state.onOMSetDepthStencilState(fakeDs, 0x10u);
    state.onClearState();
    hint = state.snapshot();
    EXPECT_FALSE(hint.hasVs);
    EXPECT_FALSE(hint.hasDs);
    EXPECT_TRUE(hint.stencilRef == 0u);

    state.onVSSetShader(fakeVs);
    state.onOMSetDepthStencilState(fakeDs, 0x80u);
    state.invalidate();
    hint = state.snapshot();
    EXPECT_FALSE(hint.hasVs);
    EXPECT_FALSE(hint.hasDs);
    EXPECT_FALSE(hint.dsNonNull);

    // 7. depthWriteZero tracking (Phase 19.2)
    state.invalidate();
    EXPECT_FALSE(state.isDepthWriteZero());
    state.onOMSetDepthStencilState(nullptr, 0x00u, 0u, true);
    EXPECT_FALSE(state.isDepthWriteZero()); // nullptr DS uses D3D11 default DEPTH_WRITE_MASK_ALL
    state.onOMSetDepthStencilState(fakeDs, 0x00u, 0u, false);
    EXPECT_FALSE(state.isDepthWriteZero());
    state.onOMSetDepthStencilState(fakeDs, 0x00u, 0u, true);
    EXPECT_TRUE(state.isDepthWriteZero());
    state.onClearState();
    EXPECT_FALSE(state.isDepthWriteZero());

    // 7. GPU-02 Phase 1: PSSetShader duplicate detection, NumClassInstances reset, and ABA invalidation.
    auto* fakePsA = reinterpret_cast<ID3D11PixelShader*>(0x11110000ull);
    auto* fakePsB = reinterpret_cast<ID3D11PixelShader*>(0x22220000ull);
    EXPECT_FALSE(state.onPSSetShader(fakePsA, 0u));
    EXPECT_TRUE(state.onPSSetShader(fakePsA, 0u));
    EXPECT_FALSE(state.onPSSetShader(fakePsB, 0u));
    EXPECT_FALSE(state.onPSSetShader(fakePsB, 1u)); // class instances invalidate shadow
    EXPECT_FALSE(state.onPSSetShader(fakePsB, 0u)); // first bind after class-instance reset is not redundant
    EXPECT_TRUE(state.onPSSetShader(fakePsB, 0u));
    state.invalidatePs(); // ABA epoch bump
    EXPECT_FALSE(state.onPSSetShader(fakePsB, 0u));

    // 8. RSSetState duplicate detection and invalidation.
    auto* fakeRsA = reinterpret_cast<ID3D11RasterizerState*>(0x33330000ull);
    EXPECT_FALSE(state.onRSSetState(fakeRsA));
    EXPECT_TRUE(state.onRSSetState(fakeRsA));
    EXPECT_FALSE(state.onRSSetState(nullptr));
    EXPECT_TRUE(state.onRSSetState(nullptr));
    state.invalidateRs();
    EXPECT_FALSE(state.onRSSetState(nullptr));

    // 9. OMSetBlendState: nullptr BlendFactor == {1,1,1,1}, SampleMask mismatch is not redundant.
    auto* fakeBsA = reinterpret_cast<ID3D11BlendState*>(0x44440000ull);
    const float ones[4] = {1.0f, 1.0f, 1.0f, 1.0f};
    const float half[4] = {0.5f, 0.5f, 0.5f, 1.0f};
    EXPECT_FALSE(state.onOMSetBlendState(fakeBsA, nullptr, 0xFFFFFFFFu));
    EXPECT_TRUE(state.onOMSetBlendState(fakeBsA, ones, 0xFFFFFFFFu));
    EXPECT_FALSE(state.onOMSetBlendState(fakeBsA, ones, 0x0000000Fu));
    EXPECT_TRUE(state.onOMSetBlendState(fakeBsA, nullptr, 0x0000000Fu));
    EXPECT_FALSE(state.onOMSetBlendState(fakeBsA, half, 0x0000000Fu));
    state.invalidateBs();
    EXPECT_FALSE(state.onOMSetBlendState(fakeBsA, half, 0x0000000Fu));

    // 10. PSSetSamplers: slot ranges, partial overlap, nullptr unbind, and ClearState / ExecuteCommandList(false).
    auto* samp0 = reinterpret_cast<ID3D11SamplerState*>(0x55550000ull);
    auto* samp1 = reinterpret_cast<ID3D11SamplerState*>(0x55550010ull);
    ID3D11SamplerState* pairA[2] = {samp0, samp1};
    ID3D11SamplerState* pairB[2] = {samp0, samp0};
    EXPECT_FALSE(state.onPSSetSamplers(0u, 2u, pairA));
    EXPECT_TRUE(state.onPSSetSamplers(0u, 2u, pairA));
    EXPECT_TRUE(state.onPSSetSamplers(1u, 1u, &samp1));
    EXPECT_FALSE(state.onPSSetSamplers(0u, 2u, pairB));
    EXPECT_TRUE(state.onPSSetSamplers(0u, 1u, &samp0));
    EXPECT_FALSE(state.onPSSetSamplers(0u, 2u, nullptr));
    EXPECT_TRUE(state.onPSSetSamplers(0u, 2u, nullptr));
    state.onClearState();
    EXPECT_FALSE(state.onPSSetSamplers(0u, 2u, nullptr));
    state.onExecuteCommandList(true);
    EXPECT_TRUE(state.onPSSetSamplers(0u, 2u, nullptr));
    state.onExecuteCommandList(false);
    EXPECT_FALSE(state.onPSSetSamplers(0u, 2u, nullptr));

    const auto stats = state.takeBindStats();
    EXPECT_TRUE(stats.ps.total == 7u && stats.ps.redundant == 2u);
    EXPECT_TRUE(stats.rs.total == 5u && stats.rs.redundant == 2u);
    EXPECT_TRUE(stats.bs.total == 6u && stats.bs.redundant == 2u);
    EXPECT_TRUE(stats.psSamplers.total == 10u && stats.psSamplers.redundant == 5u);
    const auto cleared = state.takeBindStats();
    EXPECT_TRUE(cleared.ps.total == 0u && cleared.rs.total == 0u &&
                cleared.bs.total == 0u && cleared.psSamplers.total == 0u);

    // 11. CPU-01: snapshot() exposes PS/BS shadow state & canRejectByPsOrSampleMask without mutating stats.
    state.invalidate();
    hint = state.snapshot();
    EXPECT_FALSE(hint.hasPs);
    EXPECT_FALSE(hint.hasBs);
    EXPECT_FALSE(edpe::ContextShadowState::canRejectByPsOrSampleMask(hint));

    EXPECT_FALSE(state.onPSSetShader(nullptr, 0u, false));
    hint = state.snapshot();
    EXPECT_TRUE(hint.hasPs);
    EXPECT_TRUE(hint.ps == nullptr);
    EXPECT_TRUE(edpe::ContextShadowState::canRejectByPsOrSampleMask(hint));

    EXPECT_FALSE(state.onPSSetShader(fakePsA, 0u, false));
    hint = state.snapshot();
    EXPECT_TRUE(hint.hasPs);
    EXPECT_TRUE(hint.ps == static_cast<void*>(fakePsA));
    EXPECT_FALSE(edpe::ContextShadowState::canRejectByPsOrSampleMask(hint));

    EXPECT_FALSE(state.onOMSetBlendState(fakeBsA, nullptr, 0u, false));
    hint = state.snapshot();
    EXPECT_TRUE(hint.hasBs);
    EXPECT_TRUE(hint.bs == static_cast<void*>(fakeBsA));
    EXPECT_TRUE(hint.bsSampleMask == 0u);
    EXPECT_TRUE(edpe::ContextShadowState::canRejectByPsOrSampleMask(hint));

    EXPECT_FALSE(state.onOMSetBlendState(fakeBsA, nullptr, 0xFFFFFFFFu, false));
    hint = state.snapshot();
    EXPECT_TRUE(hint.hasBs);
    EXPECT_TRUE(hint.bsSampleMask == 0xFFFFFFFFu);
    EXPECT_FALSE(edpe::ContextShadowState::canRejectByPsOrSampleMask(hint));

    state.invalidatePs();
    state.invalidateBs();
    hint = state.snapshot();
    EXPECT_FALSE(hint.hasPs);
    EXPECT_FALSE(hint.hasBs);
    EXPECT_FALSE(edpe::ContextShadowState::canRejectByPsOrSampleMask(hint));

    const auto noStats = state.takeBindStats();
    EXPECT_TRUE(noStats.ps.total == 0u && noStats.bs.total == 0u);

    // 12. Stage 3: OM/DS/BS shadow fields and shouldSkipWeaponCaptureFast gate.
    auto* fakeDsvScene = reinterpret_cast<const void*>(0xDEADBEEF00ull);
    auto* fakeDsvShadow = reinterpret_cast<const void*>(0xCAFEBABE00ull);
    state.invalidate();
    state.onOMSetRenderTargets(true, fakeDsvScene);
    state.onOMSetDepthStencilState(fakeDs, 0x10u, 0x0Fu); // valid | depthOk | stencilWrites | weaponMask
    state.onOMSetBlendState(fakeBsA, nullptr, 0xFFFFFFFFu, false, true);
    state.onPSSetShader(fakePsA, 0u, false);
    state.onVSSetShader(fakeVs);
    hint = state.snapshot();
    EXPECT_TRUE(hint.hasOm && hint.rtv0NonNull && hint.dsv == fakeDsvScene);
    EXPECT_TRUE(hint.hasDs && hint.dsFlags == 0x0Fu);
    EXPECT_TRUE(hint.hasBs && hint.bsOpaque);

    // ExecuteCommandList(true) preserves OM/DS/BS; invalidateOm clears only OM.
    state.onExecuteCommandList(true);
    hint = state.snapshot();
    EXPECT_TRUE(hint.hasOm && hint.dsv == fakeDsvScene && hint.dsFlags == 0x0Fu && hint.bsOpaque);
    state.invalidateOm();
    hint = state.snapshot();
    EXPECT_FALSE(hint.hasOm);
    EXPECT_TRUE(hint.hasDs && hint.dsFlags == 0x0Fu);
    state.onOMSetRenderTargets(true, fakeDsvScene);
    state.onClearState();
    hint = state.snapshot();
    EXPECT_FALSE(hint.hasOm || hint.hasDs || hint.dsFlags != 0u);

    auto makeGate = [&]() {
        edpe::WeaponCaptureFastGate g{};
        g.reconstructionActive = true;
        g.fgMotionNeeded = false;
        g.isEvaluatingUpscaler = false;
        g.upscaleEvaluatedThisFrame = false;
        g.sceneDepthBound = true;
        g.hasSceneDepthTex = true;
        g.indexCount = 1200u;
        g.instanceCount = 1u;
        g.hasShadow = true;
        g.expectedDsv = fakeDsvScene;
        g.shadow.hasVs = true; g.shadow.vs = fakeVs;
        g.shadow.hasPs = true; g.shadow.ps = fakePsA;
        g.shadow.hasBs = true; g.shadow.bs = fakeBsA; g.shadow.bsSampleMask = 0xFFFFFFFFu; g.shadow.bsOpaque = true;
        g.shadow.hasDs = true; g.shadow.dsNonNull = true; g.shadow.stencilRef = 0x10u; g.shadow.dsFlags = 0x0Fu;
        g.shadow.hasOm = true; g.shadow.rtv0NonNull = true; g.shadow.dsv = fakeDsvScene;
        return g;
    };

    // Valid on-foot weapon draw passes fast gate.
    EXPECT_FALSE(edpe::shouldSkipWeaponCaptureFast(makeGate()));
    // Valid skinned NPC draw (no weapon stencil bit, instanced) passes fast gate.
    {
        auto g = makeGate();
        g.instanceCount = 4u;
        g.shadow.stencilRef = 0x00u;
        g.shadow.dsFlags = 0x03u; // valid | depthOk
        EXPECT_FALSE(edpe::shouldSkipWeaponCaptureFast(g));
    }
    // Native + FG OFF bypass.
    { auto g = makeGate(); g.reconstructionActive = false; g.fgMotionNeeded = false; EXPECT_TRUE(edpe::shouldSkipWeaponCaptureFast(g)); }
    // FG ON keeps capture active even if reconstruction is off.
    { auto g = makeGate(); g.reconstructionActive = false; g.fgMotionNeeded = true; EXPECT_FALSE(edpe::shouldSkipWeaponCaptureFast(g)); }
    // Non-scene DSV (shadow pass / post-process / UI).
    { auto g = makeGate(); g.sceneDepthBound = false; EXPECT_TRUE(edpe::shouldSkipWeaponCaptureFast(g)); }
    { auto g = makeGate(); g.shadow.dsv = fakeDsvShadow; EXPECT_TRUE(edpe::shouldSkipWeaponCaptureFast(g)); }
    // Depth-only prepass (rtv0 == nullptr with alpha-test PS).
    { auto g = makeGate(); g.shadow.rtv0NonNull = false; EXPECT_TRUE(edpe::shouldSkipWeaponCaptureFast(g)); }
    // Translucent / write-masked draw.
    { auto g = makeGate(); g.shadow.bsOpaque = false; EXPECT_TRUE(edpe::shouldSkipWeaponCaptureFast(g)); }
    { auto g = makeGate(); g.shadow.bsSampleMask = 0u; EXPECT_TRUE(edpe::shouldSkipWeaponCaptureFast(g)); }
    // Depth-disabled draw (HUD/UI overlay).
    { auto g = makeGate(); g.shadow.dsFlags = 0x01u; EXPECT_TRUE(edpe::shouldSkipWeaponCaptureFast(g)); }
    // Null PS / VS.
    { auto g = makeGate(); g.shadow.ps = nullptr; EXPECT_TRUE(edpe::shouldSkipWeaponCaptureFast(g)); }
    { auto g = makeGate(); g.shadow.vs = nullptr; EXPECT_TRUE(edpe::shouldSkipWeaponCaptureFast(g)); }
    // Already evaluated / evaluating upscaler.
    { auto g = makeGate(); g.upscaleEvaluatedThisFrame = true; EXPECT_TRUE(edpe::shouldSkipWeaponCaptureFast(g)); }
    { auto g = makeGate(); g.isEvaluatingUpscaler = true; EXPECT_TRUE(edpe::shouldSkipWeaponCaptureFast(g)); }

    std::cout << "All context_state_shadow checks passed successfully\n";
    return 0;
}
