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

    std::cout << "All context_state_shadow checks passed successfully\n";
    return 0;
}
