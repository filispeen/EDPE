#include "context_state_shadow.h"
#include "profiler.h"

#include <algorithm>
#include <cmath>
#include <iostream>
#include <random>
#include <vector>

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

    // 13. CPU-03: Split monotonic epochs & ABA-safe DsvResolutionMemo.
    {
        edpe::ContextShadowState ep{};
        EXPECT_TRUE(ep.omDepthEpoch == 1u);
        EXPECT_TRUE(ep.omOutputEpoch == 1u);
        EXPECT_TRUE(ep.auxStageEpoch == 1u);
        EXPECT_TRUE(ep.cb1Epoch == 1u);

        auto* cb1A = reinterpret_cast<ID3D11Buffer*>(0x10001000ull);
        auto* cb1B = reinterpret_cast<ID3D11Buffer*>(0x10002000ull);
        auto* rtvA = reinterpret_cast<const void*>(0x20001000ull);
        auto* rtvB = reinterpret_cast<const void*>(0x20002000ull);
        auto* dsvA = reinterpret_cast<const void*>(0x30001000ull);
        auto* dsvB = reinterpret_cast<const void*>(0x30002000ull);

        // Changing only VS b1 increments cb1Epoch, NOT omDepthEpoch / omOutputEpoch / auxStageEpoch.
        ep.onVSSetConstantBuffers(1u, 1u, &cb1A);
        EXPECT_TRUE(ep.cb1Epoch == 2u);
        EXPECT_TRUE(ep.omDepthEpoch == 1u);
        EXPECT_TRUE(ep.omOutputEpoch == 1u);
        EXPECT_TRUE(ep.auxStageEpoch == 1u);
        // Redundant same VS b1 bind does not increment.
        ep.onVSSetConstantBuffers(1u, 1u, &cb1A);
        EXPECT_TRUE(ep.cb1Epoch == 2u);
        // Slot 0/2 bind does not touch cb1Epoch (CPU-04 shadows slot 0, bumping auxStageEpoch).
        ep.onVSSetConstantBuffers(0u, 1u, &cb1B);
        EXPECT_TRUE(ep.cb1Epoch == 2u);
        EXPECT_TRUE(ep.auxStageEpoch == 2u);

        // First OM bind increments both omDepthEpoch and omOutputEpoch.
        ep.onOMSetRenderTargets(true, dsvA, rtvA);
        EXPECT_TRUE(ep.omDepthEpoch == 2u);
        EXPECT_TRUE(ep.omOutputEpoch == 2u);
        EXPECT_TRUE(ep.cb1Epoch == 2u);
        EXPECT_TRUE(ep.auxStageEpoch == 2u);

        // Redundant OM bind increments nothing.
        ep.onOMSetRenderTargets(true, dsvA, rtvA);
        EXPECT_TRUE(ep.omDepthEpoch == 2u);
        EXPECT_TRUE(ep.omOutputEpoch == 2u);

        // Changing only RTV0 increments omOutputEpoch, NOT omDepthEpoch.
        ep.onOMSetRenderTargets(true, dsvA, rtvB);
        EXPECT_TRUE(ep.omDepthEpoch == 2u);
        EXPECT_TRUE(ep.omOutputEpoch == 3u);

        // Changing DSV increments omDepthEpoch, NOT omOutputEpoch.
        ep.onOMSetRenderTargets(true, dsvB, rtvB);
        EXPECT_TRUE(ep.omDepthEpoch == 3u);
        EXPECT_TRUE(ep.omOutputEpoch == 3u);

        // Auxiliary stage changes increment auxStageEpoch only.
        const uint64_t aux0 = ep.auxStageEpoch;
        ep.onPSSetShader(fakePsA, 0u, false);
        EXPECT_TRUE(ep.auxStageEpoch == aux0 + 1u);
        ep.onPSSetShader(fakePsA, 0u, false); // redundant
        EXPECT_TRUE(ep.auxStageEpoch == aux0 + 1u);
        ep.onRSSetState(fakeRsA, false);
        EXPECT_TRUE(ep.auxStageEpoch == aux0 + 2u);
        ep.onOMSetBlendState(fakeBsA, nullptr, 0xFFFFFFFFu, false, true);
        EXPECT_TRUE(ep.auxStageEpoch == aux0 + 3u);
        ep.onOMSetDepthStencilState(fakeDs, 0x10u, 0x0Fu, false);
        EXPECT_TRUE(ep.auxStageEpoch == aux0 + 4u);
        EXPECT_TRUE(ep.omDepthEpoch == 3u);
        EXPECT_TRUE(ep.omOutputEpoch == 3u);
        EXPECT_TRUE(ep.cb1Epoch == 2u);

        // ClearState, ExecuteCommandList(false), ResizeBuffers, DeferredContextBoundary increment all 4 epochs (never 0).
        auto checkAllBumped = [&](auto&& fn) -> int {
            const uint64_t d0 = ep.omDepthEpoch;
            const uint64_t o0 = ep.omOutputEpoch;
            const uint64_t a0 = ep.auxStageEpoch;
            const uint64_t c0 = ep.cb1Epoch;
            fn();
            EXPECT_TRUE(ep.omDepthEpoch > d0 && ep.omDepthEpoch != 0u);
            EXPECT_TRUE(ep.omOutputEpoch > o0 && ep.omOutputEpoch != 0u);
            EXPECT_TRUE(ep.auxStageEpoch > a0 && ep.auxStageEpoch != 0u);
            EXPECT_TRUE(ep.cb1Epoch > c0 && ep.cb1Epoch != 0u);
            return 0;
        };
        if (checkAllBumped([&]() { ep.onClearState(); }) != 0) return 1;
        if (checkAllBumped([&]() { ep.onExecuteCommandList(false); }) != 0) return 1;
        if (checkAllBumped([&]() { ep.onResizeBuffers(); }) != 0) return 1;
        if (checkAllBumped([&]() { ep.onDeferredContextBoundary(); }) != 0) return 1;

        // DsvResolutionMemo hit/miss on omDepthEpoch (ABA-safe).
        edpe::DsvResolutionMemo memo{};
        EXPECT_FALSE(memo.matches(ep.omDepthEpoch, dsvA));
        memo.store(ep.omDepthEpoch, dsvA, reinterpret_cast<const void*>(0x40000000ull), true);
        EXPECT_TRUE(memo.matches(ep.omDepthEpoch, dsvA));
        EXPECT_FALSE(memo.matches(ep.omDepthEpoch, dsvB));
        ep.onOMSetRenderTargets(true, dsvA, rtvA); // bumps omDepthEpoch from invalidated state
        EXPECT_FALSE(memo.matches(ep.omDepthEpoch, dsvA));
        memo.store(ep.omDepthEpoch, dsvA, reinterpret_cast<const void*>(0x40000000ull), true);
        EXPECT_TRUE(memo.matches(ep.omDepthEpoch, dsvA));
        ep.onClearState(); // bumps omDepthEpoch -> recycled dsvA pointer MUST miss
        EXPECT_FALSE(memo.matches(ep.omDepthEpoch, dsvA));
    }

    // 14. CPU-03: computePercentilesNthElement matches reference std::sort on even & odd sizes.
    {
        std::mt19937 rng(0xC0FFEE42u);
        std::uniform_real_distribution<float> dist(0.5f, 120.0f);
        const size_t sizes[] = {1, 2, 3, 4, 5, 10, 11, 20, 99, 100, 120, 121, 500, 501};
        for (size_t n : sizes) {
            for (int trial = 0; trial < 3; ++trial) {
                std::vector<float> a(n);
                for (size_t i = 0; i < n; ++i) {
                    if (trial == 0) a[i] = dist(rng);
                    else if (trial == 1) a[i] = static_cast<float>(n - i); // reverse sorted
                    else a[i] = static_cast<float>((i % 7u) * 3u + 1u);    // duplicates
                }
                std::vector<float> ref = a;
                std::sort(ref.begin(), ref.end());
                const size_t p99Rank = (std::max)(size_t(1u), static_cast<size_t>(std::ceil(static_cast<double>(n) * 0.99)));
                const size_t p95Rank = (std::max)(size_t(1u), static_cast<size_t>(std::ceil(static_cast<double>(n) * 0.95)));
                const float refP99 = ref[(std::min)(n - 1u, p99Rank - 1u)];
                const float refP95 = ref[(std::min)(n - 1u, p95Rank - 1u)];
                const float refMed = (n & 1u) ? ref[n / 2u] : 0.5f * (ref[n / 2u - 1u] + ref[n / 2u]);

                const auto got = edpe::computePercentilesNthElement(a.data(), a.size());
                EXPECT_TRUE(got.valid && got.count == n);
                EXPECT_TRUE(std::fabs(got.median - refMed) <= 1e-5f);
                EXPECT_TRUE(std::fabs(got.p95 - refP95) <= 1e-5f);
                EXPECT_TRUE(std::fabs(got.p99 - refP99) <= 1e-5f);
            }
        }
        const auto empty = edpe::computePercentilesNthElement(nullptr, 0u);
        EXPECT_FALSE(empty.valid);
    }

    // 15. CPU-04: Extended StateFilter (VS/PS/CS CB, Sampler, SRV dedup & null-SRV clear-storm trim).
    {
        edpe::ContextShadowState sf{};
        auto* cb0 = reinterpret_cast<ID3D11Buffer*>(0x60000000ull);
        auto* cb1 = reinterpret_cast<ID3D11Buffer*>(0x60000010ull);
        auto* cb2 = reinterpret_cast<ID3D11Buffer*>(0x60000020ull);
        auto* smpA = reinterpret_cast<ID3D11SamplerState*>(0x70000000ull);
        auto* smpB = reinterpret_cast<ID3D11SamplerState*>(0x70000010ull);
        auto* srvA = reinterpret_cast<ID3D11ShaderResourceView*>(0x80000000ull);
        auto* srvB = reinterpret_cast<ID3D11ShaderResourceView*>(0x80000010ull);
        auto* srvC = reinterpret_cast<ID3D11ShaderResourceView*>(0x80000020ull);

        // 15a. VS CB dedup + cb1Epoch isolation (slot 0/2 MUST NOT bump cb1Epoch).
        const uint64_t cb1Ep0 = sf.cb1Epoch;
        const uint64_t auxEp0 = sf.auxStageEpoch;
        EXPECT_FALSE(sf.onVSSetConstantBuffers(0u, 1u, &cb0, true));
        EXPECT_TRUE(sf.cb1Epoch == cb1Ep0);
        EXPECT_TRUE(sf.auxStageEpoch == auxEp0 + 1u);
        EXPECT_TRUE(sf.onVSSetConstantBuffers(0u, 1u, &cb0, true));
        EXPECT_FALSE(sf.onVSSetConstantBuffers(2u, 1u, &cb2, true));
        EXPECT_TRUE(sf.cb1Epoch == cb1Ep0);
        EXPECT_FALSE(sf.onVSSetConstantBuffers(1u, 1u, &cb1, true));
        EXPECT_TRUE(sf.cb1Epoch == cb1Ep0 + 1u);
        EXPECT_TRUE(sf.onVSSetConstantBuffers(1u, 1u, &cb1, true));
        EXPECT_TRUE(sf.cb1Epoch == cb1Ep0 + 1u);
        // Overlapping range {cb0, cb1, cb2} matches completely.
        ID3D11Buffer* cbTri[3] = {cb0, cb1, cb2};
        EXPECT_TRUE(sf.onVSSetConstantBuffers(0u, 3u, cbTri, true));
        // Overflow / out-of-bounds must never skip.
        EXPECT_FALSE(sf.onVSSetConstantBuffers(13u, 2u, cbTri, true));
        EXPECT_FALSE(sf.onVSSetConstantBuffers(14u, 1u, &cb0, true));
        EXPECT_FALSE(sf.onVSSetConstantBuffers(0xFFFFFFFEu, 10u, &cb0, true));
        EXPECT_FALSE(sf.onVSSetConstantBuffers(0u, 0u, &cb0, true));

        // 15b. PS/CS CB dedup and invalidateCbs().
        EXPECT_FALSE(sf.onStageSetConstantBuffers(edpe::ShaderStage::kPS, 0u, 2u, cbTri, true));
        EXPECT_TRUE(sf.onStageSetConstantBuffers(edpe::ShaderStage::kPS, 0u, 2u, cbTri, true));
        EXPECT_FALSE(sf.onStageSetConstantBuffers(edpe::ShaderStage::kCS, 3u, 1u, &cb2, true));
        EXPECT_TRUE(sf.onStageSetConstantBuffers(edpe::ShaderStage::kCS, 3u, 1u, &cb2, true));
        sf.invalidateStageCbs(edpe::ShaderStage::kPS);
        EXPECT_FALSE(sf.onStageSetConstantBuffers(edpe::ShaderStage::kPS, 0u, 2u, cbTri, true));
        EXPECT_TRUE(sf.onStageSetConstantBuffers(edpe::ShaderStage::kCS, 3u, 1u, &cb2, true));
        const uint64_t cb1EpBeforeInv = sf.cb1Epoch;
        sf.invalidateCbs();
        EXPECT_TRUE(sf.cb1Epoch > cb1EpBeforeInv);
        EXPECT_FALSE(sf.onStageSetConstantBuffers(edpe::ShaderStage::kCS, 3u, 1u, &cb2, true));
        EXPECT_FALSE(sf.onVSSetConstantBuffers(1u, 1u, &cb1, true));

        // 15c. VS/CS Sampler dedup & invalidateSamplers().
        ID3D11SamplerState* smps[2] = {smpA, smpB};
        EXPECT_FALSE(sf.onStageSetSamplers(edpe::ShaderStage::kVS, 0u, 2u, smps, true));
        EXPECT_TRUE(sf.onStageSetSamplers(edpe::ShaderStage::kVS, 0u, 2u, smps, true));
        EXPECT_FALSE(sf.onStageSetSamplers(edpe::ShaderStage::kCS, 4u, 1u, &smpA, true));
        EXPECT_TRUE(sf.onStageSetSamplers(edpe::ShaderStage::kCS, 4u, 1u, &smpA, true));
        EXPECT_FALSE(sf.onStageSetSamplers(edpe::ShaderStage::kCS, 15u, 2u, smps, true)); // OOB
        sf.invalidateStageSamplers(edpe::ShaderStage::kVS);
        EXPECT_FALSE(sf.onStageSetSamplers(edpe::ShaderStage::kVS, 0u, 2u, smps, true));
        EXPECT_TRUE(sf.onStageSetSamplers(edpe::ShaderStage::kCS, 4u, 1u, &smpA, true));
        sf.invalidateSamplers();
        EXPECT_FALSE(sf.onStageSetSamplers(edpe::ShaderStage::kCS, 4u, 1u, &smpA, true));
        EXPECT_FALSE(sf.onStageSetSamplers(edpe::ShaderStage::kPS, 0u, 1u, &smpA, true));

        // 15d. SRV dedup across low (0..63) and high (64..127) words, nullptr-array & OOB safety.
        sf.invalidate();
        ID3D11ShaderResourceView* null128[128]{};
        // nullptr array invalidates [startSlot, startSlot + numViews) and forwards.
        ID3D11ShaderResourceView* srvs6[6] = {srvA, srvB, srvC, srvA, srvB, srvC};
        EXPECT_TRUE(sf.onStageSetShaderResources(edpe::ShaderStage::kPS, 0u, 4u, srvs6, true, true, true).action == edpe::SrvBindAction::kForward);
        auto pNullArr = sf.onStageSetShaderResources(edpe::ShaderStage::kPS, 1u, 2u, nullptr, true, true, true);
        EXPECT_TRUE(pNullArr.action == edpe::SrvBindAction::kForward && pNullArr.numViews == 2u);
        // Rebinding slots 1..2 MUST forward after nullptr-array invalidation, while slot 0 stays shadowed.
        EXPECT_TRUE(sf.onStageSetShaderResources(edpe::ShaderStage::kPS, 0u, 1u, srvs6, true, true, true).action == edpe::SrvBindAction::kSkip);
        EXPECT_TRUE(sf.onStageSetShaderResources(edpe::ShaderStage::kPS, 1u, 2u, &srvs6[1], true, true, true).action == edpe::SrvBindAction::kForward);
        // Partial OOB invalidates [startSlot, kMaxSrvs) and forwards.
        EXPECT_TRUE(sf.onStageSetShaderResources(edpe::ShaderStage::kPS, 127u, 1u, &srvA, true, true, true).action == edpe::SrvBindAction::kForward);
        auto pOob = sf.onStageSetShaderResources(edpe::ShaderStage::kPS, 127u, 2u, null128, true, true, true);
        EXPECT_TRUE(pOob.action == edpe::SrvBindAction::kForward);
        EXPECT_TRUE(sf.onStageSetShaderResources(edpe::ShaderStage::kPS, 127u, 1u, &srvA, true, true, true).action == edpe::SrvBindAction::kForward);
        auto pOverflow = sf.onStageSetShaderResources(edpe::ShaderStage::kPS, 10u, 0xFFFFFFF8u, null128, true, true, true);
        EXPECT_TRUE(pOverflow.action == edpe::SrvBindAction::kForward);
        // Partial OOB on CB and Sampler invalidates [startSlot, max) without recording incoming pointers.
        EXPECT_FALSE(sf.onVSSetConstantBuffers(13u, 1u, &cb0, true));
        EXPECT_FALSE(sf.onVSSetConstantBuffers(13u, 2u, cbTri, true));
        EXPECT_FALSE(sf.onVSSetConstantBuffers(13u, 1u, &cb0, true));
        EXPECT_FALSE(sf.onVSSetConstantBuffers(1u, 1u, &cb1, true));
        EXPECT_FALSE(sf.onVSSetConstantBuffers(1u, 1u, nullptr, false));
        EXPECT_FALSE(sf.onVSSetConstantBuffers(1u, 1u, &cb1, true));
        EXPECT_FALSE(sf.onStageSetSamplers(edpe::ShaderStage::kCS, 15u, 1u, &smpA, true));
        EXPECT_FALSE(sf.onStageSetSamplers(edpe::ShaderStage::kCS, 15u, 2u, smps, true));
        EXPECT_FALSE(sf.onStageSetSamplers(edpe::ShaderStage::kCS, 15u, 1u, &smpA, true));
        EXPECT_FALSE(sf.onStageSetSamplers(edpe::ShaderStage::kCS, 15u, 1u, nullptr, false));
        EXPECT_FALSE(sf.onStageSetSamplers(edpe::ShaderStage::kCS, 15u, 1u, &smpA, true));

        // Reset before clear-storm trimming assertions.
        sf.invalidate();
        (void)sf.takeBindStats();

        // Cold-start 128-slot null clear MUST forward all 128 slots.
        auto pCold = sf.onStageSetShaderResources(edpe::ShaderStage::kPS, 0u, 128u, null128, true, true, true);
        EXPECT_TRUE(pCold.action == edpe::SrvBindAction::kForward && pCold.startSlot == 0u && pCold.numViews == 128u);

        // Immediate second 128-slot null clear MUST be skipped completely (128 saved).
        auto pSkip = sf.onStageSetShaderResources(edpe::ShaderStage::kPS, 0u, 128u, null128, true, true, true);
        EXPECT_TRUE(pSkip.action == edpe::SrvBindAction::kSkip && pSkip.numViews == 0u && pSkip.slotsSaved == 128u);

        // Bind slots 0..5, then 128-slot null clear -> trim to [0, 6) (122 saved).
        auto pBind6 = sf.onStageSetShaderResources(edpe::ShaderStage::kPS, 0u, 6u, srvs6, true, true, true);
        EXPECT_TRUE(pBind6.action == edpe::SrvBindAction::kForward);
        auto pBind6Dup = sf.onStageSetShaderResources(edpe::ShaderStage::kPS, 0u, 6u, srvs6, true, true, true);
        EXPECT_TRUE(pBind6Dup.action == edpe::SrvBindAction::kSkip);
        auto pTrim6 = sf.onStageSetShaderResources(edpe::ShaderStage::kPS, 0u, 128u, null128, true, true, true);
        EXPECT_TRUE(pTrim6.action == edpe::SrvBindAction::kTrimmed &&
                    pTrim6.startSlot == 0u && pTrim6.numViews == 6u && pTrim6.slotsSaved == 122u);

        // Single high slot 33 (low word).
        EXPECT_TRUE(sf.onStageSetShaderResources(edpe::ShaderStage::kPS, 33u, 1u, &srvA, true, true, true).action == edpe::SrvBindAction::kForward);
        auto pTrim33 = sf.onStageSetShaderResources(edpe::ShaderStage::kPS, 0u, 128u, null128, true, true, true);
        EXPECT_TRUE(pTrim33.action == edpe::SrvBindAction::kTrimmed &&
                    pTrim33.startSlot == 33u && pTrim33.numViews == 1u && pTrim33.slotsSaved == 127u);

        // Single high slot 70 (high word).
        EXPECT_TRUE(sf.onStageSetShaderResources(edpe::ShaderStage::kPS, 70u, 1u, &srvB, true, true, true).action == edpe::SrvBindAction::kForward);
        auto pTrim70 = sf.onStageSetShaderResources(edpe::ShaderStage::kPS, 0u, 128u, null128, true, true, true);
        EXPECT_TRUE(pTrim70.action == edpe::SrvBindAction::kTrimmed &&
                    pTrim70.startSlot == 70u && pTrim70.numViews == 1u && pTrim70.slotsSaved == 127u);

        // Span crossing 64-bit boundary: slots 2 and 90 -> trimmed to [2, 89) (39 saved).
        EXPECT_TRUE(sf.onStageSetShaderResources(edpe::ShaderStage::kPS, 2u, 1u, &srvA, true, true, true).action == edpe::SrvBindAction::kForward);
        EXPECT_TRUE(sf.onStageSetShaderResources(edpe::ShaderStage::kPS, 90u, 1u, &srvC, true, true, true).action == edpe::SrvBindAction::kForward);
        auto pTrimSpan = sf.onStageSetShaderResources(edpe::ShaderStage::kPS, 0u, 128u, null128, true, true, true);
        EXPECT_TRUE(pTrimSpan.action == edpe::SrvBindAction::kTrimmed &&
                    pTrimSpan.startSlot == 2u && pTrimSpan.numViews == 89u && pTrimSpan.slotsSaved == 39u);

        // Slot 127 boundary check.
        EXPECT_TRUE(sf.onStageSetShaderResources(edpe::ShaderStage::kCS, 0u, 128u, null128, true, true, true).action == edpe::SrvBindAction::kForward);
        EXPECT_TRUE(sf.onStageSetShaderResources(edpe::ShaderStage::kCS, 127u, 1u, &srvA, true, true, true).action == edpe::SrvBindAction::kForward);
        auto pTrim127 = sf.onStageSetShaderResources(edpe::ShaderStage::kCS, 64u, 64u, null128, true, true, true);
        EXPECT_TRUE(pTrim127.action == edpe::SrvBindAction::kTrimmed &&
                    pTrim127.startSlot == 127u && pTrim127.numViews == 1u && pTrim127.slotsSaved == 63u);

        // 15e. Output hazard: bound 0..5, known-null 6..127 -> after onOutputHazard(),
        //      re-binding old SRV at slot 2 MUST forward, and 0..128 null clear MUST trim to [0, 6).
        const uint64_t omDepthBefore = sf.omDepthEpoch;
        const uint64_t omOutBefore = sf.omOutputEpoch;
        const uint64_t cb1Before = sf.cb1Epoch;
        EXPECT_TRUE(sf.onStageSetShaderResources(edpe::ShaderStage::kPS, 0u, 6u, srvs6, true, true, true).action == edpe::SrvBindAction::kForward);
        sf.onOutputHazard();
        EXPECT_TRUE(sf.omDepthEpoch == omDepthBefore);
        EXPECT_TRUE(sf.omOutputEpoch == omOutBefore);
        EXPECT_TRUE(sf.cb1Epoch == cb1Before);
        auto pTrimAfterHaz = sf.onStageSetShaderResources(edpe::ShaderStage::kPS, 0u, 128u, null128, true, true, true);
        EXPECT_TRUE(pTrimAfterHaz.action == edpe::SrvBindAction::kTrimmed &&
                    pTrimAfterHaz.startSlot == 0u && pTrimAfterHaz.numViews == 6u && pTrimAfterHaz.slotsSaved == 122u);
        EXPECT_TRUE(sf.onStageSetShaderResources(edpe::ShaderStage::kPS, 0u, 6u, srvs6, true, true, true).action == edpe::SrvBindAction::kForward);
        sf.onOutputHazard();
        // Re-binding identical SRV at slot 2 after hazard MUST forward (never stale-skip!).
        EXPECT_TRUE(sf.onStageSetShaderResources(edpe::ShaderStage::kPS, 2u, 1u, &srvC, true, true, true).action == edpe::SrvBindAction::kForward);

        // 15f. Independent sub-flags: allowDedup vs allowNullTrim.
        sf.invalidate();
        EXPECT_TRUE(sf.onStageSetShaderResources(edpe::ShaderStage::kVS, 0u, 128u, null128, false, true, true).action == edpe::SrvBindAction::kForward);
        EXPECT_TRUE(sf.onStageSetShaderResources(edpe::ShaderStage::kVS, 0u, 4u, srvs6, false, true, true).action == edpe::SrvBindAction::kForward);
        // allowDedup=false MUST forward identical non-null bind.
        EXPECT_TRUE(sf.onStageSetShaderResources(edpe::ShaderStage::kVS, 0u, 4u, srvs6, false, true, true).action == edpe::SrvBindAction::kForward);
        // allowNullTrim=false MUST forward full 128-slot dirty null clear.
        EXPECT_TRUE(sf.onStageSetShaderResources(edpe::ShaderStage::kVS, 0u, 128u, null128, true, false, true).action == edpe::SrvBindAction::kForward);
        const auto trimStatsBefore = sf.takeBindStats();
        // allowNullTrim=false with allowDedup=true skips already-null without bumping srvNullTrimCalls.
        EXPECT_TRUE(sf.onStageSetShaderResources(edpe::ShaderStage::kVS, 0u, 128u, null128, true, false, true).action == edpe::SrvBindAction::kSkip);
        const auto trimStatsAfter = sf.takeBindStats();
        EXPECT_TRUE(trimStatsAfter.srvNullTrimCalls == 0u && trimStatsAfter.srvNullTrimSlotsSaved == 0u);
        EXPECT_TRUE(trimStatsAfter.vsSrvs.redundant == 1u);

        EXPECT_TRUE(trimStatsBefore.psSrvs.redundant > 0u);
        EXPECT_TRUE(trimStatsBefore.srvNullTrimCalls >= 6u);
        EXPECT_TRUE(trimStatsBefore.srvNullTrimSlotsSaved >= (128u + 122u + 127u + 127u + 39u + 63u + 122u));
        const auto sfCleared = sf.takeBindStats();
        EXPECT_TRUE(sfCleared.srvNullTrimCalls == 0u && sfCleared.srvNullTrimSlotsSaved == 0u &&
                    sfCleared.psSrvs.total == 0u && sfCleared.vsCbs.total == 0u);
    }

    std::cout << "All context_state_shadow checks passed successfully\n";
    return 0;
}
