// Developer-only D3D12 DRED (Device Removed Extended Data) logging for the D3D11-D3D12 bridge
// devices. Built into EDPE_DXGI only with -DEDPE_BUILD_TEST_MODULE=ON; d3d12_bridge.cpp calls the
// inline helpers below and they do nothing when the translation unit is absent, so test targets
// that compile d3d12_bridge.cpp without this file still link.
//
// Gated at runtime by [Test] Dred in edpe.ini (default 0 = off). The flag lives in
// g_edpeDredEnabled (atomic): refreshed from EdpeDebugTick at most once a second (own stamp),
// plus EdpeDredPoll's ~1 s re-read while armed, plus the gated wrappers at device creation, so
// ini-armed DRED works even with DEV=0 and without edpe_debug.dll. The checkbox
// (hostSetDredEnabled) writes the key and updates the cache directly. Never resolves paths
// inside DllMain (loader lock).
//
// See tools/test_module/README.md.
#pragma once

#include <windows.h>
#include <d3d11.h>
#include <d3d12.h>

#include <atomic>

// [Test] Dred, cached. Written on every checkbox toggle; refreshed through g_edpeDredFns.refresh
// ~1 s throttled by its callers. Default 0: an off run makes no DRED calls.
inline std::atomic<bool> g_edpeDredEnabled{false};

struct EdpeDredFns {
    void (*enableFactory)(ID3D12DeviceFactory*) = nullptr;
    void (*enableSystem)(HMODULE) = nullptr;
    void (*registerDevice)(ID3D12Device*, ID3D11Device*) = nullptr;
    void (*unregisterDevice)(ID3D12Device*) = nullptr;
    // Re-reads [Test] Dred from edpe.ini (beside dxgi.dll) and caches it in g_edpeDredEnabled.
    // Called by EdpeDebugTick at most once a second, by EdpeDredPoll once a second while armed, and by
    // the gated wrappers before reading the flag.
    void (*refresh)() = nullptr;
};
inline EdpeDredFns g_edpeDredFns;

inline bool EdpeDebugDredEnabled() { return g_edpeDredEnabled.load(std::memory_order_relaxed); }

// Re-reads [Test] Dred from edpe.ini on every call and caches it in g_edpeDredEnabled (the ini
// path resolves once, call_once). Defined in debug_dred.cpp; reached through g_edpeDredFns.refresh
// so no TU takes a direct link dependency on its symbol. Never called during DllMain (loader lock).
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
