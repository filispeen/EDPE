// Host side of the EDPE developer test module: loads edpe_debug.dll from beside dxgi.dll when
// [Overlay] DEV=1 and drives it once per frame. Compiled into EDPE_DXGI only with
// -DEDPE_BUILD_TEST_MODULE=ON; release builds contain none of this (see tools/test_module/README.md).
#pragma once

#include <cstddef>
#include <windows.h>

// Called from the UI frame while menu/overlay/wants_frame is active (caller ui.cpp:3821,
// inside the early-return block at :1713), between ImGui::NewFrame and ImGui::Render.
void EdpeDebugFrame(bool devMode, bool menuVisible);

// Call once per presented frame before the UI early-return, so the module keeps running with
// the menu closed: refreshes [Test] Dred from edpe.ini every call (EdpeDredPoll adds a
// once-a-second re-read while armed), polls DRED (self-gated on [Test] Dred, runs before every other
// gate, even with DEV=0 or without edpe_debug.dll), loads the DLL on first call, ticks the
// module, logs timeline markers. menuVisible is the caller's UI state (cfg.devMode's companion),
// read once per frame so the marker line and the module agree on one value.
void EdpeDebugTick(bool devMode, bool menuVisible);

// True while the module wants a per-frame draw with the EDPE menu closed: devMode is on, the
// module is loaded, and it calls EdpeDebugModule::wantsFrame to report an active self-test or
// capture banner (ABI v2.3: the module table, read live across the DLL
// boundary — no shared variable). UiOnPresent adds this to its early-return condition so the
// capture banner stays visible without opening the menu. Returns false when the module is
// absent or predates v2.3 (the pointer is NULL there, checked before every call).
bool EdpeDebugWantsFrame(bool devMode);
