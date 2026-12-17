#pragma once

#include "weapon_motion.h"

#include <cstdint>

struct ID3D11DepthStencilState;
struct ID3D11VertexShader;

namespace edpe {

// POD + non-owning VS shadow state tracked on the primary immediate D3D11 context.
// Never store or dereference raw ID3D11DepthStencilState* pointers (avoids ABA/dangling pointers).
struct ContextShadowState {
    bool vsValid = false;
    ID3D11VertexShader* vs = nullptr;
    bool dsValid = false;
    bool dsNonNull = false;
    bool depthWriteZero = false;
    uint32_t stencilRef = 0u;

    void onVSSetShader(ID3D11VertexShader* shader) noexcept {
        vs = shader;
        vsValid = true;
    }

    void onOMSetDepthStencilState(const ID3D11DepthStencilState* state, uint32_t ref,
                                  bool isDepthWriteZero = false) noexcept {
        dsNonNull = (state != nullptr);
        depthWriteZero = (state != nullptr) && isDepthWriteZero;
        stencilRef = ref;
        dsValid = true;
    }

    bool isDepthWriteZero() const noexcept {
        return dsValid && depthWriteZero;
    }

    void onClearState() noexcept {
        invalidate();
    }

    void onExecuteCommandList(bool restoreContextState) noexcept {
        if (!restoreContextState) {
            invalidate();
        }
    }

    void invalidate() noexcept {
        vsValid = false;
        vs = nullptr;
        dsValid = false;
        dsNonNull = false;
        depthWriteZero = false;
        stencilRef = 0u;
    }

    WeaponCaptureShadowHint snapshot() const noexcept {
        return {vsValid, vs, dsValid, dsNonNull, stencilRef};
    }

    // Pure predicate matching WeaponMotionTracker::isOpaqueVisibleViewmodelDrawCached stencil gate.
    static bool canRejectNonSkinnedByShadow(const WeaponCaptureShadowHint& h, bool onFoot) noexcept {
        if (!h.hasDs) return false;
        if (!h.dsNonNull) return true;
        const uint32_t masked = h.stencilRef & kDynamicViewmodelStencilMask;
        return onFoot ? (masked != kWeaponStencilBit) : (masked == 0u);
    }
};

} // namespace edpe
