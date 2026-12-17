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
    state.onOMSetDepthStencilState(nullptr, 0x00u, true);
    EXPECT_FALSE(state.isDepthWriteZero()); // nullptr DS uses D3D11 default DEPTH_WRITE_MASK_ALL
    state.onOMSetDepthStencilState(fakeDs, 0x00u, false);
    EXPECT_FALSE(state.isDepthWriteZero());
    state.onOMSetDepthStencilState(fakeDs, 0x00u, true);
    EXPECT_TRUE(state.isDepthWriteZero());
    state.onClearState();
    EXPECT_FALSE(state.isDepthWriteZero());

    std::cout << "All context_state_shadow checks passed successfully\n";
    return 0;
}
