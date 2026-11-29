#pragma once

#include <windows.h>
#include <d3dcompiler.h>

namespace edpe {

inline bool isWineShaderRuntime() {
    static const bool s_wine = []() {
        const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
        return ntdll && GetProcAddress(ntdll, "wine_get_version") != nullptr;
    }();
    return s_wine;
}

// Issue #33 (Linux/Proton): Wine's builtin d3dcompiler_47 (vkd3d-shader) can
// stall indefinitely or fail under -O3 on complex shaders. Use -O1 under Wine
// (DXVK + RADV/ACO still optimize the resulting DXBC) and -O3 on native Windows.
inline UINT d3dCompileOptFlags() {
    return isWineShaderRuntime() ? D3DCOMPILE_OPTIMIZATION_LEVEL1 : D3DCOMPILE_OPTIMIZATION_LEVEL3;
}

} // namespace edpe
