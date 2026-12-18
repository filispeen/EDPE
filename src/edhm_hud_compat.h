#pragma once

#include "mod_compat_logic.h"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <string_view>
#include <vector>

namespace edpe::edhm_hud {

inline constexpr bool isConfirmedShipCockpitVsOnly(uint64_t vsHash) noexcept {
    switch (vsHash) {
    case 0x81216C77F90DEDD6ull: // Cockpit holo panels (stock lit / EDHM / unlit / text / icons / radar sweep)
    case 0x9A80F437CC6C9D3Cull: // 4.5+ cockpit holo panels
    case 0x1989E6D3B405FDE0ull: // Cockpit holo panels (DisableGuiEffects variant)
    case 0x925ACEDA0153AA5Bull: // Planetary / Orbital Cruise shadowless holo panels
    case 0xDF3503CD07F9B10Cull: // Radar disc & stalks hologram family
    case 0x5453D19B6D362364ull: // Radar stalks hologram family
    case 0x44DDCDEBAEA137D8ull: // Radar hologram family
    case 0xA2C2D5510BF1926Dull: // Radar contact hologram family 1
    case 0x9B34C331902DC1EDull: // Radar contact hologram family 2
    case 0x9611A454527F7FEBull: // Radar contact hologram family 3
    case 0xB932058F26B76691ull: // Radar contact hologram family 4
        return true;
    default:
        return false;
    }
}

inline constexpr bool isPrimaryHudVsOnly(uint64_t vsHash) noexcept {
    if (isConfirmedShipCockpitVsOnly(vsHash)) return true;
    switch (vsHash) {
    case 0xE508648660A352B2ull: // HUD sprite & target/distance/planetary label composite
    case 0x1A6EE8FA9FE4F7B6ull: // 4.5+ HUD sprite
    case 0x5DA53D8B0133341Eull: // Target direction indicator quad
    case 0x78851FEC3D9213EDull: // 4.5+ target direction indicator quad
        return true;
    default:
        return false;
    }
}

inline constexpr bool isPureUiVsOnly(uint64_t vsHash) noexcept {
    return isPrimaryHudVsOnly(vsHash) || (vsHash == 0xB7790CBFC6554097ull);
}

inline constexpr bool isConfirmedShipCockpitHudPairExact(uint64_t vsHash, uint64_t psHash) noexcept {
    if (isConfirmedShipCockpitVsOnly(vsHash)) {
        return true;
    }
    return ((vsHash == 0x2CECEC3065EF0D4Aull && psHash == 0xA4D03619D631B186ull) ||
            (vsHash == 0x0465548F9DE478A3ull && psHash == 0x59A23EE4E4F29063ull)) ||
           (vsHash == 0xF8D8A92E96419901ull && psHash == 0x16196F69ADE35E77ull) ||
           (vsHash == 0x1989B75BF034ECC3ull &&
            (psHash == 0xDB79AE788E049DFDull || psHash == 0x0082491602416C98ull)) ||
           ((vsHash == 0xC7FA0C0F5DD49180ull || vsHash == 0x922068CF3AB866A7ull) &&
            psHash == 0x6EEF165A350DA30Full) ||
           (vsHash == 0xA47A3315FFF5E2E4ull && psHash == 0x869FFF43E875906Eull) ||
           (vsHash == 0x27CC03C6B975C020ull && psHash == 0xE477BE9350D37DBBull) ||
           (vsHash == 0x320587120A79EEC0ull && psHash == 0x5BEB7F1695E118C3ull);
}

inline constexpr bool isPrimaryCockpitHudShaderPairExact(uint64_t vsHash, uint64_t psHash) noexcept {
    if (isConfirmedShipCockpitHudPairExact(vsHash, psHash) || isPrimaryHudVsOnly(vsHash)) {
        return true;
    }
    return (vsHash == 0x1012E00B3CB44469ull && psHash == 0x666EF0C4C616F67Eull) ||
           (vsHash == 0xA3E5D3FCBC1165F8ull && psHash == 0x019E81F4EECFB371ull) ||
           (vsHash == 0x1E8D013722FE71B8ull && psHash == 0x3D62E1CE0B0ECDF6ull) ||
           ((vsHash == 0x12382D2EA45E9632ull || vsHash == 0xF576B509683F05FCull) &&
            psHash == 0x855C469156AB997Full) ||
           ((vsHash == 0xC31238331D8AC3D4ull || vsHash == 0x9B1195D037242B7Aull) &&
            (psHash == 0xBD0FEB3276C8B2D7ull || psHash == 0x539A4858CE3A3477ull || psHash == 0x964221955A9E77E7ull));
}

inline constexpr bool isHudShaderPairExact(uint64_t vsHash, uint64_t psHash) noexcept {
    if (isPrimaryCockpitHudShaderPairExact(vsHash, psHash)) {
        return true;
    }
    return vsHash == 0xB7790CBFC6554097ull ||
           ((vsHash == 0x5559BD94B6852E83ull &&
             (psHash == 0xEA02FAC2BD6C643Cull || psHash == 0xE95634B0F61D218Full)) ||
            (vsHash == 0x8F0406C30FE7F2DCull &&
             (psHash == 0xF98A4172A82672DDull || psHash == 0xE6E29EE4A860F7BEull))) ||
           ((vsHash == 0x9BFC7FD232328391ull || vsHash == 0x72A645B0F8726E57ull) &&
            psHash == 0xDBF1725726018F52ull) ||
           (vsHash == 0xE904D334BC8B11EAull && psHash == 0x095030F27D2C362Aull);
}

inline constexpr bool isGlassShaderPairExact(uint64_t vsHash, uint64_t psHash) noexcept {
    return ((vsHash == 0xF512712C40D93C12ull || vsHash == 0x546345D9FD8EFEC5ull) &&
            (psHash == 0x4A71EB0D34E9F2EFull || psHash == 0xAFED1D4B087E18A9ull)) ||
           ((vsHash == 0x8C091FFD08644E02ull || vsHash == 0x9B5E70DC18A70C28ull) &&
            psHash == 0x70F56E2EB7032E1Aull);
}

inline constexpr bool isCandidateHudGlassOrStencilVs(uint64_t vsHash) noexcept {
    if (isPureUiVsOnly(vsHash)) return true;
    switch (vsHash) {
    // Paired primary & ship cockpit HUD VS
    case 0x2CECEC3065EF0D4Aull: case 0x0465548F9DE478A3ull:
    case 0xF8D8A92E96419901ull:
    case 0x1989B75BF034ECC3ull:
    case 0xC7FA0C0F5DD49180ull: case 0x922068CF3AB866A7ull:
    case 0xA47A3315FFF5E2E4ull:
    case 0x27CC03C6B975C020ull:
    case 0x320587120A79EEC0ull:
    case 0x1012E00B3CB44469ull:
    case 0xA3E5D3FCBC1165F8ull:
    case 0x1E8D013722FE71B8ull:
    case 0x12382D2EA45E9632ull: case 0xF576B509683F05FCull:
    case 0xC31238331D8AC3D4ull: case 0x9B1195D037242B7Aull:
    // Paired extra HUD VS (3D ship holos + space dust)
    case 0x5559BD94B6852E83ull: case 0x8F0406C30FE7F2DCull:
    case 0x9BFC7FD232328391ull: case 0x72A645B0F8726E57ull:
    case 0xE904D334BC8B11EAull:
    // Canopy glass VS
    case 0xF512712C40D93C12ull: case 0x546345D9FD8EFEC5ull:
    case 0x8C091FFD08644E02ull: case 0x9B5E70DC18A70C28ull:
        return true;
    default:
        return false;
    }
}

inline constexpr bool isExplicitlyExcludedWorldVs(uint64_t vsHash) noexcept {
    switch (vsHash) {
    case 0xB12F7A618E1BDE98ull: // Planetary rings & on-foot 3D world (Issue #11)
    case 0xD1281DF454A153ADull: case 0x1F148B1E2B0E3584ull: // Sun corona & radar glow
    case 0x71DD8B8B09060A81ull: // World-space brackets
    case 0xB018D143700AB803ull: case 0x96E5335E27592314ull: // Null-output depth/stencil quad
    case 0x4EF6DDB075A927FAull: case 0xE262B84818F23EF6ull: // Main menu hangar / loading screen quad
        return true;
    default:
        return false;
    }
}

inline constexpr bool isPairedHudVsForTier1Fallback(uint64_t vsHash, bool cockpitHoloLatched) noexcept {
    if (isExplicitlyExcludedWorldVs(vsHash)) return false;
    switch (vsHash) {
    case 0x2CECEC3065EF0D4Aull: case 0x0465548F9DE478A3ull:
    case 0xF8D8A92E96419901ull:
    case 0x1989B75BF034ECC3ull:
    case 0xC7FA0C0F5DD49180ull: case 0x922068CF3AB866A7ull:
    case 0xA47A3315FFF5E2E4ull:
    case 0x27CC03C6B975C020ull:
    case 0x320587120A79EEC0ull:
    case 0x1012E00B3CB44469ull:
    case 0xA3E5D3FCBC1165F8ull:
    case 0x1E8D013722FE71B8ull:
    case 0x12382D2EA45E9632ull: case 0xF576B509683F05FCull:
    case 0xC31238331D8AC3D4ull: case 0x9B1195D037242B7Aull:
        return true;
    // World-shared 3D schematic ship/target hologram VS and space-dust VS: only eligible when ship cockpit HUD is latched.
    case 0x5559BD94B6852E83ull: case 0x8F0406C30FE7F2DCull:
    case 0x9BFC7FD232328391ull: case 0x72A645B0F8726E57ull:
    case 0xE904D334BC8B11EAull:
        return cockpitHoloLatched;
    default:
        return false;
    }
}

// VIS-04 resolution-independent frosted-backdrop t0 heuristic:
// Cobra blurs the HDR scene into a 1/8-resolution mip (e.g. 240x135 at 1080p, 320x180 at 1440p,
// 480x270 at 4K, 430x180 at 3440x1440) and binds it to PS t0 for frosted HUD panels.
inline constexpr bool isBlurredHdrBackdropTextureSize(uint32_t texW,
                                                      uint32_t texH,
                                                      uint32_t renderW,
                                                      uint32_t renderH) noexcept {
    if (renderW < 64u || renderH < 64u || texW == 0u || texH == 0u) {
        return false;
    }
    const uint32_t expectedW = renderW / 8u;
    const uint32_t expectedH = renderH / 8u;
    const uint32_t diffW = (texW >= expectedW) ? (texW - expectedW) : (expectedW - texW);
    const uint32_t diffH = (texH >= expectedH) ? (texH - expectedH) : (expectedH - texH);
    return diffW <= 2u && diffH <= 2u;
}

inline std::vector<uint64_t> parseHexShaderHashList(std::string_view raw) {
    std::vector<uint64_t> out;
    size_t i = 0;
    while (i < raw.size()) {
        while (i < raw.size() &&
               (raw[i] == ',' || raw[i] == ';' || std::isspace(static_cast<unsigned char>(raw[i])))) {
            ++i;
        }
        const size_t start = i;
        while (i < raw.size() &&
               raw[i] != ',' && raw[i] != ';' && !std::isspace(static_cast<unsigned char>(raw[i]))) {
            ++i;
        }
        std::string_view tok = raw.substr(start, i - start);
        if (tok.size() >= 2 && tok[0] == '0' && (tok[1] == 'x' || tok[1] == 'X')) {
            tok.remove_prefix(2);
        }
        if (tok.empty() || tok.size() > 16) {
            continue;
        }
        uint64_t val = 0;
        bool ok = true;
        for (char c : tok) {
            uint64_t digit = 0;
            if (c >= '0' && c <= '9') digit = static_cast<uint64_t>(c - '0');
            else if (c >= 'a' && c <= 'f') digit = static_cast<uint64_t>(10 + (c - 'a'));
            else if (c >= 'A' && c <= 'F') digit = static_cast<uint64_t>(10 + (c - 'A'));
            else { ok = false; break; }
            val = (val << 4) | digit;
        }
        if (ok && val != 0) {
            out.push_back(val);
        }
    }
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return out;
}

struct CustomHudShaderAllowlist {
    std::vector<uint64_t> pixelShaders;
    std::vector<uint64_t> vertexShaders;

    bool empty() const noexcept {
        return pixelShaders.empty() && vertexShaders.empty();
    }

    bool matches(uint64_t vsHash, uint64_t psHash) const noexcept {
        if (vsHash != 0 && !vertexShaders.empty() &&
            std::binary_search(vertexShaders.begin(), vertexShaders.end(), vsHash)) {
            return true;
        }
        if (psHash != 0 && !pixelShaders.empty() &&
            std::binary_search(pixelShaders.begin(), pixelShaders.end(), psHash)) {
            return true;
        }
        return false;
    }
};

enum class HudMatchKind {
    None = 0,
    ExactMatch = 1,
    Tier1VsFallback = 2,
    CustomAllowlist = 3,
    StructuralMatch = 4
};

struct HudCompatEvalContext {
    mod_compat::EdhmCompatMode mode = mod_compat::EdhmCompatMode::Auto;
    bool edhmDetected = false;
    bool isHdrTarget = false;
    bool pass35Latched = false;
    bool cockpitHoloLatched = false;
    bool depthWriteZero = false;
    bool isFrostedBackdrop = false;
    bool isBlurredBackdropT0 = false;
    bool isDarkenBlend = false;
    bool structuralHudMatchEnabled = true;
    const CustomHudShaderAllowlist* customAllowlist = nullptr;
};

inline constexpr bool isEdhmTier1Armed(mod_compat::EdhmCompatMode mode, bool edhmDetected) noexcept {
    switch (mode) {
    case mod_compat::EdhmCompatMode::Force: return true;
    case mod_compat::EdhmCompatMode::Off:   return false;
    default:                                return edhmDetected;
    }
}

// 3D schematic ship & target hologram billboards (Pass 35).
// Diverting them to the native-res UI layer requires DXBC-patching the PS and
// binding HoloRemapParams to PS cb13, which breaks 3Dmigoto/EDHM [ShaderOverride]
// hash matching and cb13 IniParams. When EDHM compatibility is armed, keep them
// in Pass 35 scene rendering with HoloMotionMask so EDHM colors and DLSS/FSR
// de-jittering both work cleanly.
inline constexpr bool isHoloBillboardVs(uint64_t vsHash) noexcept {
    return vsHash == 0x5559BD94B6852E83ull ||
           vsHash == 0x8F0406C30FE7F2DCull;
}

inline constexpr bool shouldPreserveHoloBillboardInScene(
    uint64_t vsHash,
    mod_compat::EdhmCompatMode mode,
    bool edhmDetected) noexcept {
    return isHoloBillboardVs(vsHash) && isEdhmTier1Armed(mode, edhmDetected);
}

inline HudMatchKind evaluateHudDrawCompat(uint64_t vsHash,
                                          uint64_t psHash,
                                          const HudCompatEvalContext& ctx) noexcept {
    if (!ctx.isHdrTarget || vsHash == 0) {
        return HudMatchKind::None;
    }
    if (isHudShaderPairExact(vsHash, psHash)) {
        return HudMatchKind::ExactMatch;
    }
    if (ctx.isFrostedBackdrop || ctx.isDarkenBlend ||
        (ctx.structuralHudMatchEnabled && ctx.isBlurredBackdropT0)) {
        return HudMatchKind::None;
    }
    if (ctx.pass35Latched && ctx.customAllowlist && ctx.customAllowlist->matches(vsHash, psHash)) {
        return HudMatchKind::CustomAllowlist;
    }
    if (!ctx.pass35Latched || !ctx.depthWriteZero) {
        return HudMatchKind::None;
    }
    if (isEdhmTier1Armed(ctx.mode, ctx.edhmDetected) &&
        isPairedHudVsForTier1Fallback(vsHash, ctx.cockpitHoloLatched)) {
        return HudMatchKind::Tier1VsFallback;
    }
    if (ctx.structuralHudMatchEnabled &&
        isPairedHudVsForTier1Fallback(vsHash, ctx.cockpitHoloLatched)) {
        return HudMatchKind::StructuralMatch;
    }
    return HudMatchKind::None;
}

} // namespace edpe::edhm_hud
