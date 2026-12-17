// Host side of the EDPE developer test module. See tools/test_module/README.md and
// edpe_debug_api.h. Compiled into EDPE_DXGI only with -DEDPE_BUILD_TEST_MODULE=ON; release builds
// contain none of this. The module (edpe_debug.dll) is a separate target from the same folder.
#include "debug_hook.h"
#include "debug_dred.h"

#include "context_census.h"
#include "edpe_debug_api.h"
#include "config.h"
#include "fg_integration.h"
#include "log.h"
#include "temporal_inputs.h"
#include "ui.h"
#include "upscaler_backend.h"

#include <windows.h>

#include <atomic>
#include <filesystem>
#include <mutex>
#include <string>
#include <cwchar>

#include "imgui.h"

namespace {

edpe::UpscalerManager& mgr() { return edpe::UpscalerManager::instance(); }

int hostSelectProvider(int provider) {
    auto& m = mgr();
    if (!m.isBackendAvailable(edpe::UpscalerBackend::AmdFsr)) return 0;
    if (m.getBackend() != edpe::UpscalerBackend::AmdFsr) m.setBackend(edpe::UpscalerBackend::AmdFsr);
#ifdef EDPE_DEBUG_HAS_FSR4
    m.setFsr4Selected(provider == EDPE_DEBUG_PROVIDER_FSR4);
#else
    // No FSR4 API in this tree (pre-FSR4 master): FSR3.1.2 is the only AMD provider;
    // an FSR4 request cannot be honored and must report failure, not pretend success.
    if (provider == EDPE_DEBUG_PROVIDER_FSR4) return 0;
#endif
    return 1;
}

void* hostCurrentImguiContext() { return ImGui::GetCurrentContext(); }

int hostSelectBackend(int backend) {
    auto& m = mgr();
    const auto b = static_cast<edpe::UpscalerBackend>(backend);
    if (b != edpe::UpscalerBackend::None && !m.isBackendAvailable(b)) return 0;
    return m.setBackend(b) ? 1 : 0;
}

int hostIsBackendAvailable(int backend) {
    const auto b = static_cast<edpe::UpscalerBackend>(backend);
    return (b == edpe::UpscalerBackend::None || mgr().isBackendAvailable(b)) ? 1 : 0;
}

const wchar_t* hostBackendUnavailableReason(int backend) {
    return mgr().getBackendUnavailableReason(static_cast<edpe::UpscalerBackend>(backend));
}

void hostGetRenderSize(int* rw, int* rh, int* ow, int* oh) {
    const auto& d = mgr().getDiagnostics();
    if (rw) *rw = static_cast<int>(d.renderWidth);
    if (rh) *rh = static_cast<int>(d.renderHeight);
    if (ow) *ow = static_cast<int>(d.outputWidth);
    if (oh) *oh = static_cast<int>(d.outputHeight);
}

int hostSelectMode(int mode) {
    if (mode < 1 || mode > 5) return 0;
    return mgr().setMode(static_cast<edpe::UpscaleMode>(mode)) ? 1 : 0;
}

void hostGetState(int* backend, int* mode, int* fsr4Wanted) {
    auto& m = mgr();
    if (backend) *backend = static_cast<int>(m.getBackend());
    if (mode) *mode = static_cast<int>(m.getMode());
#ifdef EDPE_DEBUG_HAS_FSR4
    if (fsr4Wanted) *fsr4Wanted = m.isFsr4Selected() ? 1 : 0;
#else
    if (fsr4Wanted) *fsr4Wanted = 0;  // no FSR4 selection exists in this tree
#endif
}

void hostSetState(int backend, int mode, int fsr4Wanted) {
    auto& m = mgr();
#ifdef EDPE_DEBUG_HAS_FSR4
    m.setFsr4Selected(fsr4Wanted != 0);
#else
    (void)fsr4Wanted;  // no FSR4 selection exists in this tree
#endif
    m.setBackend(static_cast<edpe::UpscalerBackend>(backend));
    m.setMode(static_cast<edpe::UpscaleMode>(mode));
}

#ifdef EDPE_DEBUG_HAS_FSR4
int hostIsFsr4Available() { return mgr().isFsr4Available() ? 1 : 0; }
int hostIsFsr4Running() { return mgr().isFsr4Running() ? 1 : 0; }
#else
int hostIsFsr4Available() { return 0; }  // no FSR4 API in this tree
int hostIsFsr4Running() { return 0; }
#endif
int hostHasEvaluated() { return mgr().hasEvaluated() ? 1 : 0; }
int hostSetFrameGenBackend(int backend) {
    if (backend < 0 || backend > 2) return 0;
    auto& cfg = edpe::Config::instance();
    cfg.frameGenBackend = backend;
    edpe::FgRuntime::instance().applyConfig(cfg.frameGenBackend, cfg.frameGenMultiplier, cfg.frameGenDynamicMfg,
                                            cfg.frameGenDynamicTargetFps, cfg.frameGenReflexBoost);
    return 1;
}

void hostGetFrameGenState(int* configured, int* active, int* pausedForMenu, float* renderedFps, float* presentedFps) {
    const auto t = edpe::FgRuntime::instance().telemetry();
    if (configured) *configured = static_cast<int>(t.configuredBackend);
    if (active) *active = t.active ? 1 : 0;
    if (pausedForMenu) *pausedForMenu = t.pausedForMenu ? 1 : 0;
    if (renderedFps) *renderedFps = t.renderedFps;
    if (presentedFps) *presentedFps = t.presentedFps;
}

int hostMenuVisible() { return UiMenuVisible() ? 1 : 0; }
int hostIsFrameGenActive() { return edpe::FgRuntime::instance().telemetry().active ? 1 : 0; }
void hostDescribeProvider(char* buffer, uint32_t size) {
    if (!buffer || size == 0) return;
#ifdef EDPE_DEBUG_HAS_FSR4
    snprintf(buffer, size, "%s", mgr().describeAmdProvider().c_str());  // latent: the CMake probe leaves this out until src/amd_fsr4_engine.h returns; verify against that header before re-enabling
#else
    snprintf(buffer, size, "%s", "FSR 3.1.2");  // only AMD provider in pre-FSR4 trees; spaced to match describeAmdProvider's wording
#endif
}
#ifdef EDPE_DEBUG_HAS_FSR4
const wchar_t* hostFsr4UnavailableReason() { return mgr().getFsr4UnavailableReason(); }
#else
const wchar_t* hostFsr4UnavailableReason() { return L"FSR4 not built into this EDPE"; }
#endif
float hostGpuTimeMs() { return mgr().getBackendGpuTimeMs(mgr().getBackend()); }
void hostLog(const wchar_t* message) { EdpeLog(message); }
void hostFlushLog() { EdpeLogFlush(); }

// ABI v2 dynamic provider list (edpe_debug_api.h). Index 0 is bypass — always selectable, so
// always "available" — then every EDPE upscaler backend exposed by this tree, in
// UpscalerBackend enum order (kHostProviders below). A backend added to the enum must be
// added here and handled in hostProviderInfo; reason carries getBackendUnavailableReason
// so the module can report XeSS-unavailable-with-reason on Intel hosts without new code.
// The host table's providerCount/providerInfo contract (api.h) documents the same order;
// kHostProviders is the single source of truth — api.h describes it, never lists ids.
struct ProviderEntry {
    int id;
    const wchar_t* label;
};
// Backend enum values only; the AMD FSR split (FSR 3.1/4) is selected through selectProvider
// with the disjoint 0x100-range ids, never as a backend enum value here.
// EDPE_DEBUG_PROVIDER_BYPASS (0) is NOT an entry: hostProviderInfo synthesizes index 0 as
// bypass, so this table holds exactly the non-bypass backends (single source of truth).
// The list mirrors UpscalerBackend enum order (temporal_inputs.h); a backend added to the
// enum must be added here with its enum value and handled in hostProviderInfo below.
const ProviderEntry kHostProviders[] = {
    { static_cast<int>(edpe::UpscalerBackend::NvidiaDlss), L"NVIDIA DLSS" },
    { static_cast<int>(edpe::UpscalerBackend::AmdFsr), L"AMD FSR" },  // FSR 3.1/4 split is the AMD provider's own choice
    { static_cast<int>(edpe::UpscalerBackend::Taa), L"TAA" },         // EDPE TAAv2
    { static_cast<int>(edpe::UpscalerBackend::BasicTaa), L"Basic TAA" },
};

int hostProviderCount() { return 1 + static_cast<int>(std::size(kHostProviders)); }

int hostProviderInfo(int idx, int* id, char* name, uint32_t nameCap,
                     int* available, char* reason, uint32_t reasonCap) {
    if (!id) return 0;
    if (idx < 0 || idx >= hostProviderCount()) return 0;
    if (idx == 0) {
        *id = EDPE_DEBUG_PROVIDER_BYPASS;
        if (name && nameCap) snprintf(name, nameCap, "Bypass");
        if (available) *available = 1;
        if (reason && reasonCap) reason[0] = '\0';
        return 1;
    }
    const ProviderEntry& e = kHostProviders[idx - 1];
    *id = e.id;
    if (name && nameCap) {
        // Labels are ASCII literals; a narrow copy is exact.
        int n = WideCharToMultiByte(CP_UTF8, 0, e.label, -1, name, static_cast<int>(nameCap), nullptr, nullptr);
        if (n <= 0) name[0] = '\0';
    }
    const bool avail = mgr().isBackendAvailable(static_cast<edpe::UpscalerBackend>(e.id));
    if (available) *available = avail ? 1 : 0;
    if (reason && reasonCap) {
        if (avail) {
            reason[0] = '\0';
        } else {
            const wchar_t* w = mgr().getBackendUnavailableReason(static_cast<edpe::UpscalerBackend>(e.id));
            if (w) {
                int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, reason, static_cast<int>(reasonCap), nullptr, nullptr);
                if (n <= 0) reason[0] = '\0';
            } else {
                reason[0] = '\0';
            }
        }
    }
    return 1;
}

struct Loaded {
    bool tried = false;
    HMODULE dll = nullptr;
    EdpeDebugModule module{};
    bool ok = false;
} g;

std::filesystem::path hostDirectory() {
    HMODULE self = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       reinterpret_cast<LPCWSTR>(&hostDirectory), &self);
    wchar_t path[MAX_PATH]{};
    GetModuleFileNameW(self, path, MAX_PATH);
    return std::filesystem::path(path).parent_path();
}

// edpe.ini beside dxgi.dll (the game folder): the single source of truth for the ini path here.
// Config::getIniPath() deliberately uses the game .exe directory — a different file by design;
// never route [Test] Dred through it.
std::filesystem::path g_edpeIniPath;

// [Test] Dred lives in debug_dred.cpp: EdpeDebugDredRefresh re-reads the ini on every call and
// caches it in g_edpeDredEnabled, triggered by the gated wrappers and EdpeDebugTick.
// hostSetDredEnabled writes the key and updates the cache directly, so a toggle applies immediately.

int hostDredEnabled() {
    if (g_edpeDredFns.refresh) g_edpeDredFns.refresh();
    else { static bool warned = false; if (!warned) { warned = true; EdpeLog(L"EDPE debug: DRED refresh hook not registered (init order): the flag stays at its cached default"); } }  // r10 :228: a silent null-skip hides an init-order bug
    return EdpeDebugDredEnabled() ? 1 : 0;
}

void hostSetDredEnabled(int enabled) {
    if (g_edpeIniPath.empty()) g_edpeIniPath = hostDirectory() / L"edpe.ini";
    WritePrivateProfileStringW(L"Test", L"Dred", enabled ? L"1" : L"0", g_edpeIniPath.c_str());
    // Store after the write: a refresh racing this write must not overwrite the checkbox's new value.
    g_edpeDredEnabled.store(enabled != 0, std::memory_order_relaxed);
}

void tryLoad() {
    g.tried = true;
    const auto file = hostDirectory() / L"edpe_debug.dll";
    std::error_code ec;
    if (!std::filesystem::exists(file, ec)) return;

    // LOAD_WITH_ALTERED_SEARCH_PATH: edpe_debug.dll sits beside dxgi.dll (the game folder), not
    // on the default search path for a DLL loaded by full path. The flag makes Windows resolve its
    // imports (imgui, d3d12) from that folder first. Safe because the only DLLs in the game folder
    // are EDPE's own (dxgi.dll, edpe_debug.dll, the SDK runtimes); nothing else lives there.
    g.dll = LoadLibraryExW(file.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!g.dll) {
        EdpeLog(L"EDPE debug: edpe_debug.dll found but failed to load");
        return;
    }
    auto init = reinterpret_cast<EdpeDebugInitFn>(GetProcAddress(g.dll, EDPE_DEBUG_INIT_NAME));
    if (!init) {
        EdpeLog(L"EDPE debug: edpe_debug.dll has no EdpeDebugInit export");
        FreeLibrary(g.dll);
        g.dll = nullptr;
        return;
    }

    // Byte-size thresholds for the module table, pinned with the ABI (edpe_debug_api.h):
    // MODULE_SIZE_MIN_VERSION covers {version,size} so .version is safe to read;
    // MODULE_TABLE_SIZE_MIN = offsetof(tick) = 24, a strict-prefix gate: size is total bytes
    // (the module writes sizeof), so passing means the table declares tick's slot at offset
    // 24. Reading tick needs size >= offsetof(tick) + sizeof(tick) = 32, which every
    // conforming module reports (v2.2 sizeof = 32, v2.3 sizeof = 40); the post-init
    // null-check at the re-check below catches a size-24 liar. wantsFrame (v2.3) sits at
    // offset 32, covered only by v2.3 tables: zero-filled before init(), read only through
    // the null-check at EdpeDebugWantsFrame — that is its compat gate.
    // size stays 0 until the module writes it: a silent module fails the undersize gate.
    // Dev-only path — a module that loads already runs code via init/frame/tick.
    // offsetof/sizeof are compile-time: in-tree builds (EDPE_BUILD_TEST_MODULE) fail here on
    // ABI drift; a stale prebuilt edpe_debug.dll is caught only by the version/size gates.
    constexpr uint32_t MODULE_SIZE_MIN_VERSION = static_cast<uint32_t>(offsetof(EdpeDebugModule, frame));
    constexpr uint32_t MODULE_TABLE_SIZE_MIN = static_cast<uint32_t>(offsetof(EdpeDebugModule, tick));

    EdpeDebugHost host{};
    host.version = EDPE_DEBUG_API_VERSION;
    host.size = sizeof(host);
    host.imguiContext = ImGui::GetCurrentContext();
    ImGui::GetAllocatorFunctions(&host.imguiAlloc, &host.imguiFree, &host.imguiAllocUser);
    host.currentImguiContext = hostCurrentImguiContext;
    host.selectProvider = hostSelectProvider;
    host.selectBackend = hostSelectBackend;
    host.selectMode = hostSelectMode;
    host.isBackendAvailable = hostIsBackendAvailable;
    host.backendUnavailableReason = hostBackendUnavailableReason;
    host.getRenderSize = hostGetRenderSize;
    host.getState = hostGetState;
    host.setState = hostSetState;
    host.isFsr4Available = hostIsFsr4Available;
    host.isFsr4Running = hostIsFsr4Running;
    host.hasEvaluated = hostHasEvaluated;
    host.isFrameGenActive = hostIsFrameGenActive;
    host.setFrameGenBackend = hostSetFrameGenBackend;
    host.getFrameGenState = hostGetFrameGenState;
    host.menuVisible = hostMenuVisible;
    host.describeProvider = hostDescribeProvider;
    host.fsr4UnavailableReason = hostFsr4UnavailableReason;
    host.gpuTimeMs = hostGpuTimeMs;
    host.log = hostLog;
    host.flushLog = hostFlushLog;
    host.providerCount = hostProviderCount;
    host.providerInfo = hostProviderInfo;
    host.dredEnabled = hostDredEnabled;
    host.setDredEnabled = hostSetDredEnabled;
    // ABI v2.1 members: live arming state from debug_dred.cpp. The host and module are built
    // from this tree together (EDPE_BUILD_TEST_MODULE), so the host always provides them. The
    // module gates on the HOST table's size (EdpeDebugInit); MODULE_TABLE_SIZE_MIN below sizes
    // the MODULE table: EdpeDebugModule grew wantsFrame in v2.3; wantsFrame is optional by
    // contract — the null-check at EdpeDebugWantsFrame() below is its compat gate.
    host.dredArmed = []() -> int { return EdpeDredArmed() ? 1 : 0; };
    host.dredTrackedCount = []() -> int { return static_cast<int>(EdpeDredTrackedCount()); };
    // ABI v2.3: wantsFrame flows module→host, so it lives on g.module
    // (EdpeDebugModule::wantsFrame) and EdpeDebugWantsFrame() calls it across the DLL boundary.
    // No cached flag: a host-side cached copy goes stale — the state lives module-side.

    // Contract (api.h): the host zero-fills this table before init(), so a module that
    // predates wantsFrame leaves it NULL; the size gate requires size >= offsetof(tick) = 24,
    // declaring tick's slot, and the null-check is the whole compat story for wantsFrame.
    // shutdown: set by the module but never called by the host — the game exits via
    // TerminateProcess (test_module.cpp finishRun) or stays up; there is no host-side unload
    // point. The ABI keeps the slot for a future detach path.
    ZeroMemory(&g.module, sizeof(g.module));

    // Call init, then validate the returned table. The module writes version/size only after its
    // own guards pass; a declined init leaves size 0, so the undersize gate and the refusal log
    // name the failure. The guards stay: an ABI-incompatible or half-filled table is still refused.
    const int initOk = init(&host, &g.module);
    if (!initOk) {
        EdpeLog(L"EDPE debug: module refused to initialize");
        FreeLibrary(g.dll);
        g.dll = nullptr;
        return;
    }

    // Size before version: an undersized table makes the version read itself unsafe. A silent
    // module answers size 0 and is refused here; later members are not readable before init.
    // Two separate refusals so the log names the exact failure.
    // Every refusal below unloads the module: a refused handshake must not leave the DLL mapped
    // with its static state (threads, ImGui context) living on for the whole game session.
    if (g.module.size < MODULE_SIZE_MIN_VERSION) {
        wchar_t msg[128];
        swprintf_s(msg, L"EDPE debug: module table undersized (size %u) — refusing", g.module.size);
        EdpeLog(msg);
        FreeLibrary(g.dll);
        g.dll = nullptr;
        return;
    }
    if ((g.module.version >> 16) != EDPE_DEBUG_API_MAJOR) {
        wchar_t msg[160];
        swprintf_s(msg, L"EDPE debug: ABI major mismatch (host %u, module %u) — refusing",
                   EDPE_DEBUG_API_MAJOR, g.module.version >> 16);
        EdpeLog(msg);
        FreeLibrary(g.dll);
        g.dll = nullptr;
        return;
    }
    if (g.module.size < MODULE_TABLE_SIZE_MIN) {
        wchar_t msg[160];
        swprintf_s(msg, L"EDPE debug: module table undersized — needs tick (size %u) — refusing", g.module.size);
        EdpeLog(msg);
        FreeLibrary(g.dll);
        g.dll = nullptr;
        return;
    }
    // Re-check the returned table after init: a module that shrinks its own size or drops an
    // entry point is unusable, and the log must say which. wantsFrame sits above the size
    // gate: zero-filled and null-checked, so a module that does not provide it stays inert.
    if (g.module.size < MODULE_TABLE_SIZE_MIN || !g.module.frame || !g.module.tick) {
        wchar_t msg[160];
        swprintf_s(msg, L"EDPE debug: module table invalid after init (size %u frame=%p tick=%p)",
                   g.module.size, (void*)g.module.frame, (void*)g.module.tick);
        EdpeLog(msg);
        FreeLibrary(g.dll);
        g.dll = nullptr;
        return;
    }
    g.ok = true;
    EdpeLog(L"EDPE debug: edpe_debug.dll loaded (developer test build)");
}

// Timeline markers for edpe.log, whose own lines carry no time: once a second (and at once when
// frame generation turns on or off) log local time, frame count, frame generation state and the
// active AMD provider. The bounce counters come from EdpeDebugBounceSummary (context_census.cpp):
// it reads the process-wide bounce object, so a marker shows whether map-bounce is tripped mid-test.
void logTimeline(bool menuVisible) {
    static LARGE_INTEGER freq = [] { LARGE_INTEGER f; QueryPerformanceFrequency(&f); return f; }();
    static LARGE_INTEGER last{};
    static unsigned long long frames = 0;
    static int lastFg = -1;
    static int lastMenu = -1;
    ++frames;

    const auto tel = edpe::FgRuntime::instance().telemetry();
    const int fg = tel.active ? 1 : 0;
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    const int menu = menuVisible ? 1 : 0;
    const bool changed = (fg != lastFg) || (menu != lastMenu);
    if (!changed && last.QuadPart != 0 && now.QuadPart - last.QuadPart < freq.QuadPart) return;
    last = now;
    lastFg = fg;
    lastMenu = menu;

#ifdef EDPE_DEBUG_HAS_FSR4
    const std::string provider = mgr().describeAmdProvider();  // latent: the CMake probe leaves this out until src/amd_fsr4_engine.h returns; verify against that header before re-enabling
#else
    const std::string provider = "FSR 3.1.2";  // only AMD provider in pre-FSR4 trees; spaced to match describeAmdProvider's wording
#endif
    // Bounce counters come from the census object via EdpeDebugBounceSummary (context_census.h).
    // Tracked builds always link it: debug_hook.cpp is added to EDPE_DXGI in the same
    // if(EDPE_BUILD_TEST_MODULE) block that adds EdpeDebugBounceSummary to context_census.cpp, so no
    // #ifdef here. On pre-test-module bases the census file has no such function, and those bases
    // are built by apply_hook.py, which injects its own definition into context_census.cpp (the
    // census object lives in an anonymous namespace there, so the hook cannot read it directly).
    wchar_t bounce[200]{};
    EdpeDebugBounceSummary(bounce, 200);
    SYSTEMTIME st;
    GetLocalTime(&st);
    wchar_t msg[480];
    swprintf_s(msg, L"EDPE debug: marker %02d:%02d:%02d.%03d frames=%llu fg=%d menu=%d%ls provider=%hs %ls", st.wHour, st.wMinute,
               st.wSecond, st.wMilliseconds, frames, fg, menu, changed ? L" (changed)" : L"", provider.c_str(), bounce);
    EdpeLog(msg);
}

} // namespace

void EdpeDebugTick(bool devMode, bool menuVisible) {
    // Refresh throttled to ~1 s (its own stamp, independent of EdpeDredPoll's): ini-armed DRED still
    // works with DEV=0 or without edpe_debug.dll, and a checkbox toggle lands within a second of the
    // write (hostSetDredEnabled updates the cache directly, so the checkbox path is instant). The old
    // every-Present read was a disk hit per frame for the whole session (r10 ui.cpp:1706).
    // Relaxed atomics: EdpeDebugDredRefresh also runs from bridge init on another thread.
    // GetTickCount64: monotonic, no init.
    static std::atomic<ULONGLONG> s_lastTickRefresh{0};
    const ULONGLONG now = GetTickCount64();
    if (g_edpeDredFns.refresh && now - s_lastTickRefresh.load(std::memory_order_relaxed) >= 1000) {
        g_edpeDredFns.refresh();
        s_lastTickRefresh.store(now, std::memory_order_relaxed);
    }
    // EdpeDredPoll is self-gated: one relaxed load per frame when off, zero DRED calls;
    // touches no module state, safe before tryLoad().
    EdpeDredPoll();
    if (!devMode) return;
    if (!g.tried) tryLoad();
    // No per-frame module work while the module is not loaded: no consumer for tick/timeline.
    if (!g.ok) return;
    g.module.tick();
    logTimeline(menuVisible);
}

void EdpeDebugFrame(bool devMode, bool menuVisible) {
    if (!devMode) return;
    if (!g.tried) tryLoad();
    if (!g.ok) return;  // unloaded module: no per-frame work at all (see EdpeDebugTick)
    g.module.frame(menuVisible ? 1 : 0);
}

bool EdpeDebugWantsFrame(bool devMode) {
    if (!devMode || !g.ok) return false;
    // Hot path: one call across the DLL, no I/O. CONTRACT: wantsFrame() is a flag read plus
    // non-blocking banner-expiry clear, QPC clock only; blocking defeats UiOnPresent's early
    // return. NULL = module without wantsFrame: inert, false.
    return g.module.wantsFrame ? g.module.wantsFrame() != 0 : false;
}
