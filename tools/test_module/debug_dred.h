// Developer-only D3D12 DRED (Device Removed Extended Data) logging for the D3D11-D3D12 bridge
// devices. Built into EDPE_DXGI only with -DEDPE_BUILD_TEST_MODULE=ON; d3d12_bridge.cpp calls the
// inline helpers below and they do nothing when the translation unit is absent, so test targets
// that compile d3d12_bridge.cpp without this file still link.
//
// Gated at runtime by [Test] Dred in edpe.ini (default 0 = off). The flag lives in
// g_edpeDredEnabled (atomic): the host hook refreshes it on its first Present — outside any
// loader lock, from ordinary code on the render thread — and again once a second while DRED is
// armed (EdpeDredPoll's throttle), so ini-armed DRED works even with DEV=0 and without
// edpe_debug.dll. The developer window's checkbox (hostSetDredEnabled) writes the key and
// updates the cache directly, so a toggle applies immediately. Nothing resolves paths inside
// DllMain (loader lock: GetModuleFileNameW can load and initialize further loader-lock-sensitive
// DLLs).
//
// See tools/test_module/README.md.
#pragma once

#include <windows.h>
#include <d3d11.h>
#include <d3d12.h>

#include <atomic>

// [Test] Dred, cached. Written by the host hook (debug_hook.cpp) at its first Present and on every
// checkbox toggle; refreshed by the DRED wrappers below through g_edpeDredFns.refresh on EVERY
// call (only the ini path resolution inside refresh is call_once), so a bridge created before the
// first tick still sees the ini value. Default 0: an off run makes no DRED calls at all (the
// refresh reads the ini once per call site; a 0 result keeps every gated wrapper closed).
inline std::atomic<bool> g_edpeDredEnabled{false};

// True when [Test] Dred is on. No file access: one relaxed atomic load per call.

struct EdpeDredFns {
    void (*enableFactory)(ID3D12DeviceFactory*) = nullptr;
    void (*enableSystem)(HMODULE) = nullptr;
    void (*registerDevice)(ID3D12Device*, ID3D11Device*) = nullptr;
    void (*unregisterDevice)(ID3D12Device*) = nullptr;
    // Reads [Test] Dred from edpe.ini (the file beside dxgi.dll — the same path
    // hostSetDredEnabled writes; resolved here with its own GetModuleHandleExW recipe,
    // debug_dred.cpp) and caches it in g_edpeDredEnabled. EdpeDebugTick calls it every Present
    // (unthrottled until DRED arms); EdpeDredPoll re-reads once a second while armed; the gated
    // wrappers call it through this fn-ptr before reading the
    // flag, so first device creation arms DRED even when no EdpeDebugTick ran yet and even when
    // edpe_debug.dll is absent (the host hook only wires the flag path through this TU).
    void (*refresh)() = nullptr;
};
inline EdpeDredFns g_edpeDredFns;

inline bool EdpeDebugDredEnabled() { return g_edpeDredEnabled.load(std::memory_order_relaxed); }

// Re-reads [Test] Dred from edpe.ini on EVERY call and caches it in g_edpeDredEnabled (only the
// ini path resolution inside is std::call_once); defined in debug_dred.cpp so the ini path and
// read live in the same TU as the DRED arming they gate.
// Reached through g_edpeDredFns.refresh (wired by the Registrar there): every in-tree caller is
// an inline wrapper below or debug_hook.cpp, and both reach it through the fn-ptr, so no TU takes
// a direct link dependency on debug_dred.cpp's refresh symbol. Not called during DllMain
// (loader lock): the wrappers run at device creation, ordinary code on the render thread.
void EdpeDebugDredRefresh();

inline void EdpeDredEnableForFactory(ID3D12DeviceFactory* factory) {
    if (g_edpeDredFns.refresh) g_edpeDredFns.refresh();
    if (EdpeDebugDredEnabled() && g_edpeDredFns.enableFactory) g_edpeDredFns.enableFactory(factory);
}
inline void EdpeDredEnableForSystem(HMODULE d3d12) {
    if (g_edpeDredFns.refresh) g_edpeDredFns.refresh();
    if (EdpeDebugDredEnabled() && g_edpeDredFns.enableSystem) g_edpeDredFns.enableSystem(d3d12);
}
inline void EdpeDredRegister(ID3D12Device* device12, ID3D11Device* device11) {
    if (g_edpeDredFns.refresh) g_edpeDredFns.refresh();
    if (EdpeDebugDredEnabled() && g_edpeDredFns.registerDevice) g_edpeDredFns.registerDevice(device12, device11);
}
// NOT gated by the flag: removal must be tracked whenever a device might have been registered.
// If it were gated and the ini key was turned off between register and shutdown, the raw device
// pointer would stay in the tracked list and a later re-enable would poll it after free.
inline void EdpeDredUnregister(ID3D12Device* device12) {
    if (g_edpeDredFns.unregisterDevice) g_edpeDredFns.unregisterDevice(device12);
}

// Once per presented frame (from EdpeDebugTick): logs the removal reason, the DRED breadcrumbs
// and the page-fault allocation the first time a registered device reports it was removed.
void EdpeDredPoll();

// Live arming state for the developer test window: true once DRED settings were forced on
// (system runtime or a device factory), and how many bridge devices are tracked right now.
// Lets the UI show "armed" instead of a static "needs a bridge restart" hint that stays on
// screen after arming already happened.
bool EdpeDredArmed();
size_t EdpeDredTrackedCount();
