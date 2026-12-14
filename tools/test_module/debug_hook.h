// Host side of the EDPE developer test module: loads edpe_debug.dll from beside dxgi.dll when
// [Overlay] DEV=1 and drives it once per frame. Compiled into EDPE_DXGI only with
// -DEDPE_BUILD_TEST_MODULE=ON; release builds contain none of this (see tools/test_module/README.md).
#pragma once

#include <atomic>
#include <cstddef>
#include <windows.h>

// ABI v2.2 shared flag: the module's tick() sets it while a capture banner / self-test /
// status overlay wants a per-frame draw; EdpeDebugTick polls it after tick() and caches it
// here so UiOnPresent can read it through EdpeDebugWantsFrame() without touching the DLL.
inline std::atomic<bool> s_wantsFrame{false};

// Call once per presented frame from the UI frame, between ImGui::NewFrame and ImGui::Render.
void EdpeDebugFrame(bool devMode, bool menuVisible);

// Call once per presented frame before the UI early-return, so the module keeps running with
// the menu closed: loads the DLL on first call, logs timeline markers, polls DRED, ticks the
// module. menuVisible is the caller's UI state (cfg.devMode's companion), read once per frame
// so the marker line and the module agree on one value.
void EdpeDebugTick(bool devMode, bool menuVisible);

// True while the module wants a per-frame draw with the EDPE menu closed: devMode is on, the
// module is loaded, and it reports an active self-test / capture banner / status overlay through
// EdpeDebugHost::wantsFrame. UiOnPresent adds this to its early-return condition so the capture
// banner stays visible without opening the menu. Returns false when the module is absent.
bool EdpeDebugWantsFrame(bool devMode);
