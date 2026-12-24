#pragma once

#include "render_scale_sync.h"
#include "rva_resolver.h"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace edpe::cobra_render_scale {

// ============================================================================
// Verified EliteDangerous64.exe (build 337764) Render-Scale Offsets & Profiles
// Pure portable definitions (zero <windows.h> dependency).
// See docs/eng01_runtime_render_scale_design.md for REA evidence.
// ============================================================================

// RenderSystem offsets
inline constexpr size_t kRenderSystemHdrEffectsOff  = 0x118u; // HdrEffect*[4]
inline constexpr size_t kRenderSystemHdrEffectCount = 4u;
inline constexpr size_t kRenderSystemDirtyFlagOff   = 0x10C8u; // uint8_t m_dirtyRenderTargets
inline constexpr size_t kRenderSystemGfxStateOff    = 0x1180u; // void* gfxState
inline constexpr size_t kRenderSystemResMgrOff      = 0x11C8u; // void* resMgr

// HdrEffect / HdrPostProcessResources offsets (eye-adaptation preservation across rebuilds)
inline constexpr size_t kHdrEffectResourcesOff      = 0xD8u;  // HdrPostProcessResources* (0xB40 bytes)
inline constexpr size_t kHdrResMinLumConstOff       = 0x80u;  // float minLum (0.0001f)
inline constexpr size_t kHdrResMaxLumConstOff       = 0x84u;  // float maxLum (10000.0f)
inline constexpr size_t kHdrResKneeLumConstOff      = 0x88u;  // float kneeLum (5000.0f)
inline constexpr size_t kHdrResCurrentLumOff        = 0x8Cu;  // float m_currentLuminance
inline constexpr size_t kHdrResAdaptedLumOff        = 0x90u;  // float m_adaptedLuminance
inline constexpr size_t kHdrResAdaptedTexOff        = 0xA60u; // CobraResource* 6x1 adapted luminance Texture2D
inline constexpr size_t kCobraResourceD3dPtrOff     = 0x140u; // IUnknown* ID3D11Texture2D (SysMemPitch=24B)

// gfxState offsets
inline constexpr size_t kGfxStateRequestedSsaaOff = 0x3564u; // float requestedSSAAMultiplier
inline constexpr size_t kGfxStateSsaaMinOff       = 0x3568u; // float ssaaMin (FLT_EPSILON)
inline constexpr size_t kGfxStateSsaaMaxOff       = 0x356Cu; // float ssaaMax (FLT_MAX)
inline constexpr size_t kGfxStateActiveSsaaOff    = 0x359Cu; // float activeSSAAMultiplier

// resMgr offsets
inline constexpr size_t kResMgrRenderWOff         = 0x30u;   // uint32_t renderW
inline constexpr size_t kResMgrRenderHOff         = 0x34u;   // uint32_t renderH
inline constexpr size_t kResMgrOutputWOff         = 0x40u;   // uint32_t outputW
inline constexpr size_t kResMgrOutputHOff         = 0x44u;   // uint32_t outputH

inline constexpr std::array<rva_resolver::RenderScaleProfile, 1> kBuildProfiles = {{
    {
        337764u,
        {
            0x28D0100u, // RenderFrame(void* renderSystem, float dt)
            0x28D70A0u, // RebuildRenderTargets(void* renderSystem)
        },
    },
}};

// RenderFrame (build 337764 RVA 0x28D0100, span 0x17E2, 58B exact prologue, matches == 1)
inline constexpr std::array<uint8_t, 58> kRenderFrameBytes = {
    0x48, 0x8B, 0xC4, 0x48, 0x89, 0x58, 0x18, 0x55, 0x56, 0x57,
    0x41, 0x54, 0x41, 0x55, 0x41, 0x56, 0x41, 0x57, 0x48, 0x8D,
    0xA8, 0xF8, 0xFD, 0xFF, 0xFF, 0x48, 0x81, 0xEC, 0xD0, 0x02,
    0x00, 0x00, 0x0F, 0x29, 0x70, 0xB8, 0x0F, 0x29, 0x78, 0xA8,
    0x44, 0x0F, 0x29, 0x40, 0x98, 0x44, 0x0F, 0x29, 0x48, 0x88,
    0x44, 0x0F, 0x29, 0x90, 0x78, 0xFF, 0xFF, 0xFF,
};

inline constexpr std::array<uint8_t, 58> kRenderFrameMask = {
    0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
    0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
    0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
    0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
    0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
    0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
};

// RebuildRenderTargets (build 337764 RVA 0x28D70A0, span 0x632, 62B exact prologue, matches == 1)
inline constexpr std::array<uint8_t, 62> kRebuildRenderTargetsBytes = {
    0x48, 0x89, 0x4C, 0x24, 0x08, 0x53, 0x55, 0x56, 0x57, 0x41,
    0x54, 0x41, 0x55, 0x41, 0x56, 0x41, 0x57, 0x48, 0x81, 0xEC,
    0x98, 0x00, 0x00, 0x00, 0x48, 0x8B, 0x81, 0x80, 0x11, 0x00,
    0x00, 0x48, 0x8B, 0xF1, 0xC6, 0x81, 0xC8, 0x10, 0x00, 0x00,
    0x00, 0x48, 0x8B, 0x50, 0x10, 0x4C, 0x8B, 0xAA, 0xD0, 0x1F,
    0x00, 0x00, 0x4C, 0x89, 0x6C, 0x24, 0x60, 0x4D, 0x85, 0xED,
    0x74, 0x05,
};

inline constexpr std::array<uint8_t, 62> kRebuildRenderTargetsMask = {
    0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
    0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
    0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
    0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
    0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
    0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
    0xFF, 0xFF,
};

namespace detail {

inline bool containsDisp32(const uint8_t* code, size_t len, uint32_t disp) noexcept {
    if (!code || len < 4u) return false;
    const uint8_t pat[4] = {
        static_cast<uint8_t>(disp & 0xFFu),
        static_cast<uint8_t>((disp >> 8) & 0xFFu),
        static_cast<uint8_t>((disp >> 16) & 0xFFu),
        static_cast<uint8_t>((disp >> 24) & 0xFFu),
    };
    for (size_t i = 0; i + 4u <= len; ++i) {
        if (std::memcmp(code + i, pat, 4u) == 0) return true;
    }
    return false;
}

} // namespace detail

inline bool verifyRenderFrameWitnesses(const uint8_t* code, size_t span) noexcept {
    if (!code || span < 0x800u) return false;
    const size_t scanLen = (span < 2048u) ? span : 2048u;
    return detail::containsDisp32(code, scanLen, static_cast<uint32_t>(kGfxStateRequestedSsaaOff)) &&
           detail::containsDisp32(code, scanLen, static_cast<uint32_t>(kRenderSystemDirtyFlagOff));
}

inline bool verifyRebuildRenderTargetsWitnesses(const uint8_t* code, size_t span) noexcept {
    if (!code || span < 0x140u) return false;
    const size_t scanLen = (span < 512u) ? span : 512u;
    return detail::containsDisp32(code, scanLen, static_cast<uint32_t>(kRenderSystemDirtyFlagOff)) &&
           detail::containsDisp32(code, scanLen, static_cast<uint32_t>(kGfxStateRequestedSsaaOff)) &&
           detail::containsDisp32(code, scanLen, static_cast<uint32_t>(kGfxStateActiveSsaaOff));
}

inline rva_resolver::RenderScaleResolveResult resolveRenderScaleHooks(
    const rva_resolver::PeImageView& view,
    const rva_resolver::RenderScaleRvaSet* cachedSetOpt,
    bool allowRuntimeScan) noexcept {
    const std::array<rva_resolver::RenderScaleHookSpec, 2> specs = {{
        {
            "RenderFrame",
            kBuildProfiles[0].rvas.renderFrame,
            { kRenderFrameBytes.data(), kRenderFrameMask.data(),
              static_cast<uint16_t>(kRenderFrameBytes.size()), 0x1000u, 0x2800u },
            &verifyRenderFrameWitnesses,
        },
        {
            "RebuildRenderTargets",
            kBuildProfiles[0].rvas.rebuildRenderTargets,
            { kRebuildRenderTargetsBytes.data(), kRebuildRenderTargetsMask.data(),
              static_cast<uint16_t>(kRebuildRenderTargetsBytes.size()), 0x0400u, 0x1000u },
            &verifyRebuildRenderTargetsWitnesses,
        },
    }};
    return rva_resolver::resolveRenderScaleAtomic(
        view,
        cachedSetOpt,
        kBuildProfiles.data(),
        kBuildProfiles.size(),
        specs,
        allowRuntimeScan,
        /*tier1RequireMaskedPatterns=*/true,
        rva_resolver::kDefaultWindowBytes,
        rva_resolver::kRenderScaleMaxChainedSpan);
}

struct LiveRenderScaleSnapshot {
    bool active = false;
    bool failed = false;
    bool layoutValidated = false;
    uint32_t windowW = 0u;
    uint32_t windowH = 0u;
    uint32_t renderW = 0u;
    uint32_t renderH = 0u;
    float activeScale = 1.0f;
    RenderScalePreset preset = RenderScalePreset::kNativeAA;
    RenderScaleSource lastSource = RenderScaleSource::kNone;
    float lastSwitchMs = 0.0f;
    uint32_t switchCount = 0u;
    uint32_t faultCount = 0u;
    uint32_t renderFrameRva = 0u;
    uint32_t rebuildRtRva = 0u;
};

inline std::atomic<bool> g_eyeAdaptRestorePending{false};

class LiveRenderScaleHook {
public:
    static LiveRenderScaleHook& instance() noexcept;

    bool ensureInstalled(bool allowRuntimeScan);
    void shutdown();

    bool isActive() const noexcept { return active_.load(std::memory_order_acquire); }
    bool requestScale(float targetScale, RenderScaleSource source) noexcept;
    void signalTemporalReset() noexcept {
        temporalResetRequested_.store(true, std::memory_order_release);
    }
    bool consumeTemporalResetRequested() noexcept {
        return temporalResetRequested_.exchange(false, std::memory_order_acq_rel);
    }
    static bool hasPendingEyeAdaptRestore() noexcept {
        return g_eyeAdaptRestorePending.load(std::memory_order_relaxed);
    }
    static void tryRestoreEyeAdaptOnCreateTexture2D(
        void* device, const void* desc, void* texture) noexcept;
    LiveRenderScaleSnapshot snapshot() const noexcept;

private:
    LiveRenderScaleHook() = default;
    ~LiveRenderScaleHook() = default;
    LiveRenderScaleHook(const LiveRenderScaleHook&) = delete;
    LiveRenderScaleHook& operator=(const LiveRenderScaleHook&) = delete;

    std::atomic<bool> active_{false};
    std::atomic<bool> temporalResetRequested_{false};
};

} // namespace edpe::cobra_render_scale
