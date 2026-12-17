#pragma once

#include "mod_compat_logic.h"

#include <string>
#include <windows.h>

namespace edpe::mod_compat {

// Safe to call outside DllMain (never under Loader Lock).
void recordDxgiChain(bool chained, const std::wstring& targetPath, bool reShadeEnvSet, bool autoDiscovered);
void recordD3D11Chain(bool chained, const std::wstring& targetPath, bool fallbackTriggered);
void recordHudCompatState(EdhmCompatMode mode, bool tier1Active, bool structuralHudMatch);

// Scans currently loaded process modules and (under Wine/Proton) Linux layer env vars.
// Safe to call once after device/swapchain init (never from DllMain or per-frame hot path).
void scanRuntimeEcosystem(bool isWineOrProton);

// Emits the structured `--- Mod Ecosystem ---` block to edpe.log once per session.
void logModEcosystemOnce();

// Thread-safe snapshot copy for UI/diagnostics/conflict checks.
ModEcosystemSnapshot getSnapshot();

// Loads genuine System32\nvapi64.dll (never a local 3Dmigoto/EDHM nvapi64.dll wrapper).
// Ready for Phase 17.3 NVIDIA Reflex D3D11 integration.
HMODULE loadSystemNvapi64();

// Convenience policy helpers (fail-open, lock-free cached or lightweight).
bool shouldStandDownFlipModel(bool flipModelRequested);
bool isLocalNvapiDetected();
bool isEdhmDetectedFast() noexcept;

// Auto-discovery helper for [Proxy] AutoDiscoverProxy=1 (outside DllMain).
std::wstring discoverProxyDllInGameDir();

} // namespace edpe::mod_compat
