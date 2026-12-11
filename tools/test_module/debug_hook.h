// Host side of the EDPE developer test module: loads edpe_debug.dll from beside dxgi.dll when
// [Overlay] DEV=1 and drives it once per frame. Compiled into EDPE_DXGI only with
// -DEDPE_BUILD_TEST_MODULE=ON; release builds contain none of this (see tools/test_module/README.md).
#pragma once

#include <cstddef>
#include <windows.h>

// Call once per presented frame from the UI frame, between ImGui::NewFrame and ImGui::Render.
void EdpeDebugFrame(bool devMode, bool menuVisible);

// Call once per presented frame before the UI early-return, so the module keeps running with
// the menu closed: loads the DLL on first call, logs timeline markers, polls DRED, ticks the
// module. menuVisible is the caller's UI state (cfg.devMode's companion), read once per frame
// so the marker line and the module agree on one value.
void EdpeDebugTick(bool devMode, bool menuVisible);
