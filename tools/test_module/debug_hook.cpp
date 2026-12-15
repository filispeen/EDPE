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
    snprintf(buffer, size, "%s", mgr().describeAmdProvider().c_str());
#else
    snprintf(buffer, size, "%s", "FSR3.1.2");  // only AMD provider in pre-FSR4 trees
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
    const ProviderEntry kHostProviders[] = {
    // The list mirrors UpscalerBackend enum order (temporal_inputs.h); a backend added to the
    // enum must be added here with its enum value and handled in hostProviderInfo below.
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

// edpe.ini beside dxgi.dll (the game folder): the single source of truth for the ini path on
// this side. EdpeDebugDredRefresh (debug_dred.cpp) reads the same path: it resolves its own
// module directory with the identical GetModuleHandleExW recipe, and debug_dred.cpp is linked
// into EDPE_DXGI together with this file (CMakeLists.txt), so both resolve to dxgi.dll's
// directory. Config::getIniPath() (config.h) deliberately uses the GAME .exe directory for its
// own Graphics/Options edits — a different file by design; do not route the [Test] Dred key
// through it (owner #58 round 9 point 2).
std::filesystem::path g_edpeIniPath;

// [Test] Dred lives in debug_dred.cpp: EdpeDebugDredRefresh there re-reads the ini on every
// call and caches it in g_edpeDredEnabled, triggered by the gated DRED wrappers on first device
// creation and by EdpeDebugTick — so a bridge initialized before any EdpeDebugTick, and a
// session without edpe_debug.dll, still arm DRED from the ini. hostSetDredEnabled (the developer
// window's checkbox) writes the key and updates the cache directly, so a toggle applies
// immediately.

int hostDredEnabled() { if (g_edpeDredFns.refresh) g_edpeDredFns.refresh(); return EdpeDebugDredEnabled() ? 1 : 0; }

void hostSetDredEnabled(int enabled) {
    if (g_edpeIniPath.empty()) g_edpeIniPath = hostDirectory() / L"edpe.ini";
    WritePrivateProfileStringW(L"Test", L"Dred", enabled ? L"1" : L"0", g_edpeIniPath.c_str());
    // Store AFTER the write: EdpeDebugDredRefresh re-reads the file on every gated call
    // (debug_dred.cpp), so a refresh that starts before this write must not overwrite the
    // checkbox's new value with the old file contents (owner review round 8 follow-up).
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
    // MODULE_TABLE_SIZE_MIN covers every member the host calls (frame/shutdown/tick/wantsFrame).
    // sizeof is compile-time: a drift between the two sides fails here, at build time.
    constexpr uint32_t MODULE_SIZE_MIN_VERSION = static_cast<uint32_t>(offsetof(EdpeDebugModule, frame));
    constexpr uint32_t MODULE_TABLE_SIZE_MIN = static_cast<uint32_t>(sizeof(EdpeDebugModule));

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
    // HOST table (EdpeDebugHost) grew with these members; the host's own size is what the
    // module gates on (EdpeDebugInit), not MODULE_TABLE_SIZE_MIN below, which sizes the
    // MODULE table (EdpeDebugModule): unchanged in v2.1 (owner #58 round 7 point 13); it grew
    // the wantsFrame fn ptr in v2.3 (owner round 8 point 1), which is what the size-gate and
    // null-checks below cover.
    host.dredArmed = []() -> int { return EdpeDredArmed() ? 1 : 0; };
    host.dredTrackedCount = []() -> int { return static_cast<int>(EdpeDredTrackedCount()); };
    // ABI v2.3: the v2.2 host.wantsFrame lambda is gone with the host-table member it served
    // (removed while unreleased, same PR). wantsFrame flows module→host, so it lives on
    // g.module (EdpeDebugModule::wantsFrame) and EdpeDebugWantsFrame() calls it across the
    // DLL boundary. No cached flag: an inline global here would be one instance per binary.

    // Explicit zero-fill: the api.h contract says "the host zero-fills this table before
    // init()" so a pre-v2.3 module leaves wantsFrame NULL and the null-check is the single
    // compat contract. Until now that relied on g being a static (zero-initialized by the
    // loader) — an implementation detail of this one binary, not a stated guarantee. Spell it
    // out (owner round 9 review): if g ever moves off static storage, the contract holds.
    ZeroMemory(&g.module, sizeof(g.module));
    g.module.size = sizeof(g.module);

    // Call init, then validate the returned table. The module writes version/size only after
    // its own guards pass (owner #58 round 8 minor M13): a module that declines an undersized
    // or wrong-major host table answers 0 and leaves the zero-filled {version,size} alone, so
    // the refusal logs below show "module 0" - accepted (user decision 2026-12-15), the host's
    // own numbers name the mismatch. The guards stay: an ABI-incompatible or half-filled table
    // is still refused.
    const int initOk = init(&host, &g.module);

    // Size before version: an undersized table makes the version read itself unsafe. The host
    // fully allocates g.module before init(), so .size is always readable; later members are
    // not. Two separate refusals so the log names the exact failure.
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
        swprintf_s(msg, L"EDPE debug: module table undersized for ABI v2 (size %u) — refusing", g.module.size);
        EdpeLog(msg);
        FreeLibrary(g.dll);
        g.dll = nullptr;
        return;
    }
    if (!initOk) {
        EdpeLog(L"EDPE debug: module refused to initialize");
        FreeLibrary(g.dll);
        g.dll = nullptr;
        return;
    }
    // Re-check the returned table after init: a module that shrinks its own size or drops an
    // entry point is unusable, and the log must say which. wantsFrame (ABI v2.3) is NOT in
    // this check: it is optional by contract (api.h), the handshake zero-fills g.module
    // explicitly above before init(), and EdpeDebugWantsFrame null-checks it, so a pre-v2.3
    // module stays inert.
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
    const std::string provider = mgr().describeAmdProvider();
#else
    const std::string provider = "FSR3.1.2";  // only AMD provider in pre-FSR4 trees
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
    // Refresh FIRST, before every gate: ini-armed DRED must arm and keep polling breadcrumbs and
    // page faults even with DEV=0 or without edpe_debug.dll (owner #58 round 8/9 point 3).
    // One GetPrivateProfileIntW per call — an uncached file read every Present until DRED arms
    // (accepted: DEV builds only, one small ini; EdpeDredPoll's once-a-second throttle needs
    // DRED on already, so it cannot cover the unarmed wait). The same file hostSetDredEnabled
    // writes (debug_dred.cpp resolves its own module directory with the
    // identical recipe; both files link into EDPE_DXGI). While DRED stays armed the refresh is
    // throttled to once a second inside EdpeDredPoll, so the ini read is not per-frame.
    if (g_edpeDredFns.refresh) g_edpeDredFns.refresh();
    // Poll after the refresh: EdpeDredPoll is self-gated on EdpeDebugDredEnabled() — one
    // relaxed atomic load per frame when [Test] Dred is off, zero DRED calls; it touches no
    // EdpeDebugModule state (its own state lives in debug_dred.cpp), so running before
    // tryLoad() is safe (the same independence EdpeDebugFrame relies on below).
    EdpeDredPoll();
    if (!devMode) return;
    if (!g.tried) tryLoad();
    // No per-frame module work while the module is not loaded: no consumer for tick/timeline.
    if (!g.ok) return;
    g.module.tick();
    // ABI v2.3: the module reports wantsFrame live through EdpeDebugModule::wantsFrame;
    // UiOnPresent reads it through EdpeDebugWantsFrame() below, which calls across the DLL.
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
    // One direct call per frame through the module table, across the DLL boundary: no I/O and
    // no handshake in the presented-frame path (owner profile: no cost when idle). The module
    // answers with its live latch (running self-test / capture banner). UiOnPresent adds this
    // to its early-return condition so the banner keeps drawing with the
    // menu closed. The module-load handshake stays in EdpeDebugTick, which runs before
    // UiOnPresent's early return. NULL pointer = pre-v2.3 module: inert, returns false.
    // CONTRACT (owner round 9 review): wantsFrame() must be a pure flag read — no I/O, no
    // locks, no allocation. A blocking implementation defeats UiOnPresent's early return and
    // runs the full overlay path every frame, worse than before this hook existed. The host
    // cannot enforce that across the boundary; keep it three relaxed loads and a nowMs()/
    // bannerUntilMs compare, plus the expired-banner clear (test_module.cpp's implWantsFrame),
    // and audit any change there.
    return g.module.wantsFrame ? g.module.wantsFrame() != 0 : false;
}
