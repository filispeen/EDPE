#include "cobra_camera_inject.h"
#include "crash_logger.h"
#include "discord_rpc.h"
#include "dxgi_vendor_fix.h"
#include "fg_integration.h"
#include "frame_limiter.h"
#include "latency_manager.h"
#include "log.h"
#include "station_opt.h"
#include "system_info.h"
#include "thread_affinity.h"
#include "update_checker.h"
#include <windows.h>

BOOL WINAPI DllMain(HINSTANCE module, DWORD reason, LPVOID lpvReserved) {
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(module);
        edpe::initSystemInfo(module);
        edpe::installCrashLogger();
        OutputDebugStringW(L"EDPE loaded\n");
#if defined(EDPE_CRASH_TEST)
        volatile int* crashPtr = nullptr;
        *crashPtr = 42;
#endif
    } else if (reason == DLL_PROCESS_DETACH) {
        edpe::DiscordRpc::instance().requestStop();
        edpe::UpdateChecker::instance().requestStop();
        edpe::station_opt::shutdown();
        edpe::cobra_camera::EngineHookManager::instance().shutdown();
        edpe::cobra_camera::MapFocusPoller::shutdown(lpvReserved == nullptr);
        if (lpvReserved != nullptr) {
            edpe::dxgi_vendor_fix::disableOnProcessExit();
            edpe::FgRuntime::instance().onProcessExit();
            edpe::LatencyManager::instance().onProcessExit();
            edpe::ThreadAffinityController::instance().onProcessExit();
        } else {
            edpe::dxgi_vendor_fix::shutdown();
            edpe::FgRuntime::instance().shutdown();
            edpe::LatencyManager::instance().shutdown();
            edpe::ThreadAffinityController::instance().shutdown();
        }
        edpe::FrameLimiter::instance().shutdown();
        EdpeLogShutdown(lpvReserved == nullptr);
        edpe::uninstallCrashLogger();
    }
    return TRUE;
}
