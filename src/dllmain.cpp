#include "cobra_camera_inject.h"
#include "crash_logger.h"
#include "frame_limiter.h"
#include "log.h"
#include "system_info.h"
#ifdef EDPE_TEST_EXPORTS
#include "../tools/test_module/debug_dred.h"
#endif
#include <windows.h>

BOOL WINAPI DllMain(HINSTANCE module, DWORD reason, LPVOID lpvReserved) {
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(module);
        edpe::initSystemInfo(module);
        edpe::installCrashLogger();
#ifdef EDPE_TEST_EXPORTS
        // Publish [Test] Dred's ini path before the game creates any D3D12 device: the bridge
        // enables DRED at factory creation, which happens before the first Present (EdpeDebugTick
        // -> tryLoad). Without this the toggle is invisible at device creation and never arms.
        EdpeDredInitPathAtLoad();
#endif
        OutputDebugStringW(L"EDPE loaded\n");
#if defined(EDPE_CRASH_TEST)
        volatile int* crashPtr = nullptr;
        *crashPtr = 42;
#endif
    } else if (reason == DLL_PROCESS_DETACH) {
        edpe::cobra_camera::EngineHookManager::instance().shutdown();
        edpe::cobra_camera::MapFocusPoller::shutdown(lpvReserved == nullptr);
        edpe::FrameLimiter::instance().shutdown();
        EdpeLogShutdown(lpvReserved == nullptr);
        edpe::uninstallCrashLogger();
    }
    return TRUE;
}
