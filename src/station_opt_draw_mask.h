#pragma once

#ifdef _WIN32

#include "station_opt.h"

#include <array>
#include <d3d11.h>
#include <wrl/client.h>

namespace edpe::station_opt {

// ============================================================================
// DrawWriteMaskCache & RAII DrawWriteMaskGuard
// Caches one zero-write ID3D11BlendState (all 8 RTV masks = 0) and one
// zero-write ID3D11DepthStencilState (DepthWriteMask = ZERO, StencilWriteMask = 0)
// per ID3D11Device, and restores prior OM states on scope exit with zero COM leaks.
// ============================================================================

class DrawWriteMaskCache {
public:
    void reset() noexcept {
        m_device = nullptr;
        m_zeroBlend.Reset();
        m_zeroDs.Reset();
    }

    bool ensureStates(ID3D11Device* device,
                      ID3D11BlendState** outBlend,
                      ID3D11DepthStencilState** outDs) noexcept {
        if (!device || !outBlend || !outDs) return false;
        if (m_device != device) {
            reset();
            m_device = device;
        }
        if (!m_zeroBlend) {
            D3D11_BLEND_DESC bd{};
            bd.AlphaToCoverageEnable = FALSE;
            bd.IndependentBlendEnable = FALSE;
            for (UINT i = 0; i < 8; ++i) {
                bd.RenderTarget[i].BlendEnable = FALSE;
                bd.RenderTarget[i].RenderTargetWriteMask = 0;
            }
            if (FAILED(device->CreateBlendState(&bd, m_zeroBlend.GetAddressOf()))) {
                return false;
            }
        }
        if (!m_zeroDs) {
            D3D11_DEPTH_STENCIL_DESC dsd{};
            dsd.DepthEnable = FALSE;
            dsd.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
            dsd.DepthFunc = D3D11_COMPARISON_ALWAYS;
            dsd.StencilEnable = FALSE;
            dsd.StencilReadMask = 0;
            dsd.StencilWriteMask = 0;
            if (FAILED(device->CreateDepthStencilState(&dsd, m_zeroDs.GetAddressOf()))) {
                return false;
            }
        }
        *outBlend = m_zeroBlend.Get();
        *outDs = m_zeroDs.Get();
        return true;
    }

private:
    ID3D11Device* m_device = nullptr;
    Microsoft::WRL::ComPtr<ID3D11BlendState> m_zeroBlend;
    Microsoft::WRL::ComPtr<ID3D11DepthStencilState> m_zeroDs;
};

class DrawWriteMaskGuard {
public:
    DrawWriteMaskGuard(ID3D11DeviceContext* ctx, DrawWriteMaskCache& cache, bool enable = true) noexcept
        : m_ctx(ctx) {
        if (!enable || !m_ctx) return;

        Microsoft::WRL::ComPtr<ID3D11Device> dev;
        m_ctx->GetDevice(dev.GetAddressOf());
        if (!dev) return;

        ID3D11BlendState* zeroBlend = nullptr;
        ID3D11DepthStencilState* zeroDs = nullptr;
        if (!cache.ensureStates(dev.Get(), &zeroBlend, &zeroDs)) return;

        m_ctx->OMGetBlendState(m_prevBlend.GetAddressOf(), m_prevBlendFactor, &m_prevSampleMask);
        m_ctx->OMGetDepthStencilState(m_prevDs.GetAddressOf(), &m_prevStencilRef);

        m_ctx->OMSetBlendState(zeroBlend, m_prevBlendFactor, m_prevSampleMask);
        m_ctx->OMSetDepthStencilState(zeroDs, m_prevStencilRef);
        m_active = true;
    }

    ~DrawWriteMaskGuard() noexcept {
        if (m_active && m_ctx) {
            m_ctx->OMSetBlendState(m_prevBlend.Get(), m_prevBlendFactor, m_prevSampleMask);
            m_ctx->OMSetDepthStencilState(m_prevDs.Get(), m_prevStencilRef);
        }
    }

    DrawWriteMaskGuard(const DrawWriteMaskGuard&) = delete;
    DrawWriteMaskGuard& operator=(const DrawWriteMaskGuard&) = delete;

    bool isActive() const noexcept { return m_active; }

private:
    ID3D11DeviceContext* m_ctx = nullptr;
    Microsoft::WRL::ComPtr<ID3D11BlendState> m_prevBlend;
    FLOAT m_prevBlendFactor[4]{1.0f, 1.0f, 1.0f, 1.0f};
    UINT m_prevSampleMask = 0xFFFFFFFFu;
    Microsoft::WRL::ComPtr<ID3D11DepthStencilState> m_prevDs;
    UINT m_prevStencilRef = 0u;
    bool m_active = false;
};

// ============================================================================
// SunShadowCascadeTracker
// Identifies D16 (R16_TYPELESS / D16_UNORM) sun shadow cascade DSVs,
// overrides ClearDepthStencilView to occluded depth when sealed && sunSkipped,
// and gates depth-only draws targeting that DSV for the current frame.
// ============================================================================

inline constexpr uint64_t kSunLightVsHash = 0x7E38A6AA1269C901ull;
inline constexpr uint64_t kSunLightPsHash = 0x7CECABDE34FFBE9Eull;

class SunShadowCascadeTracker {
public:
    static constexpr size_t kCacheSize = 16;

    void reset() noexcept {
        m_cache = {};
        m_cursor = 0;
        m_overriddenDsv = nullptr;
        m_overriddenThisFrame = false;
    }

    void onPresentBoundary() noexcept {
        m_overriddenDsv = nullptr;
        m_overriddenThisFrame = false;
    }

    void onResourceCreated(ID3D11Resource* resource) noexcept {
        if (!resource) return;
        for (auto& e : m_cache) {
            if (e.resource == resource) {
                if (m_overriddenDsv == e.dsv) {
                    m_overriddenDsv = nullptr;
                    m_overriddenThisFrame = false;
                }
                e = {};
            }
        }
    }

    bool isSunShadowDsv(ID3D11DepthStencilView* dsv) noexcept {
        if (!dsv) return false;
        for (const auto& e : m_cache) {
            if (e.dsv == dsv) {
                return e.isSunShadow;
            }
        }

        bool matched = false;
        Microsoft::WRL::ComPtr<ID3D11Resource> res;
        dsv->GetResource(res.GetAddressOf());
        if (res) {
            Microsoft::WRL::ComPtr<ID3D11Texture2D> tex;
            if (SUCCEEDED(res.As(&tex)) && tex) {
                D3D11_TEXTURE2D_DESC desc{};
                tex->GetDesc(&desc);
                if (isSunShadowAtlasSize(desc.Width, desc.Height) &&
                    desc.SampleDesc.Count == 1u &&
                    (desc.Format == DXGI_FORMAT_R16_TYPELESS ||
                     desc.Format == DXGI_FORMAT_D16_UNORM)) {
                    matched = true;
                }
            }
        }

        CacheEntry& slot = m_cache[m_cursor % kCacheSize];
        ++m_cursor;
        slot.dsv = dsv;
        slot.resource = res.Get();
        slot.isSunShadow = matched;
        return matched;
    }

    struct ClearOverrideResult {
        bool overrideDepth = false;
        float occludedDepth = 0.0f;
    };

    // Evaluates ClearDepthStencilView on owner context. Returns overrideDepth=true
    // ONLY when DSV is a sun shadow cascade D16 atlas, D3D11_CLEAR_DEPTH is set, shouldSkipCascade is true,
    // and sunShadowClearDecision() produces an unambiguous occluded depth.
    ClearOverrideResult onClearDepthStencilView(
        ID3D11DepthStencilView* dsv,
        UINT clearFlags,
        float depth,
        bool shouldSkipCascade) noexcept {
        ClearOverrideResult out{};
        if (!dsv || (clearFlags & D3D11_CLEAR_DEPTH) == 0u) {
            return out;
        }
        if (!isSunShadowDsv(dsv)) {
            return out;
        }

        const auto dec = sunShadowClearDecision(
            shouldSkipCascade, shouldSkipCascade, shouldSkipCascade, true, depth);
        if (dec.shouldSkip) {
            m_overriddenDsv = dsv;
            m_overriddenThisFrame = true;
            out.overrideDepth = true;
            out.occludedDepth = dec.occludedDepth;
        } else {
            if (m_overriddenDsv == dsv) {
                m_overriddenDsv = nullptr;
                m_overriddenThisFrame = false;
            }
        }
        return out;
    }

    // Returns true ONLY when this frame's ClearDepthStencilView on the sun shadow cascade D16 DSV
    // was overridden to occluded depth, shouldSkipCascade is still active, all OM RTVs
    // are nullptr (depth-only pass), and the currently bound OM DSV matches m_overriddenDsv.
    bool shouldSkipShadowDraw(ID3D11DeviceContext* ctx, bool shouldSkipCascade) const noexcept {
        if (!m_overriddenThisFrame || !shouldSkipCascade || !m_overriddenDsv || !ctx) {
            return false;
        }
        ID3D11RenderTargetView* rtvs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT]{};
        Microsoft::WRL::ComPtr<ID3D11DepthStencilView> boundDsv;
        ctx->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, rtvs, boundDsv.GetAddressOf());
        bool anyRtv = false;
        for (UINT i = 0; i < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i) {
            if (rtvs[i]) {
                anyRtv = true;
                rtvs[i]->Release();
            }
        }
        if (anyRtv) return false;
        return boundDsv.Get() == m_overriddenDsv;
    }

    bool isOverriddenThisFrame() const noexcept { return m_overriddenThisFrame; }

private:
    struct CacheEntry {
        ID3D11DepthStencilView* dsv = nullptr;
        ID3D11Resource* resource = nullptr;
        bool isSunShadow = false;
    };

    std::array<CacheEntry, kCacheSize> m_cache{};
    size_t m_cursor = 0;
    ID3D11DepthStencilView* m_overriddenDsv = nullptr;
    bool m_overriddenThisFrame = false;
};

} // namespace edpe::station_opt

#endif // _WIN32
