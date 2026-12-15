// EDPE developer test module ABI (version 2.3). Shared by the host hook (tools/test_module/
// debug_hook.cpp, compiled into EDPE_DXGI with EDPE_BUILD_TEST_MODULE=ON) and the module
// (edpe_debug.dll). Plain C types only, so the two sides need no common runtime. The host
// passes the table; the module returns its own table. Both carry a version and a size.
// Version is packed: (major << 16) | minor. The v2 layout is shape-compatible with v1 —
// every v1 member keeps its offset, two function pointers are appended at the end of
// EdpeDebugHost — but NOT behavior-identical: v2 adds the dynamic provider list
// (providerCount/providerInfo) and the handshake checks major plus byte-size thresholds
// instead of exact equality. A v1 module is refused, not adapted: no prebuilt v1 exists
// publicly (checked 2026-12-09 against filispeen/EDPE releases and a package-manager
// search: the test module has never shipped outside this branch), so refusing is safe.
// See tools/test_module/README.md.
#pragma once

#include <stddef.h>
#include <stdint.h>

// Packed ABI version: (major << 16) | minor. The v1 constant EDPE_DEBUG_API_VERSION is
// removed, not kept as an alias: both sides must agree on the pair.
#define EDPE_DEBUG_API_MAJOR 2u
#define EDPE_DEBUG_API_MINOR 3u
#define EDPE_DEBUG_API_VERSION ((EDPE_DEBUG_API_MAJOR << 16) | EDPE_DEBUG_API_MINOR)

#ifdef __cplusplus
extern "C" {
#endif

// Option ids. Backends use their EDPE UpscalerBackend enum value (0 None/bypass, 1 NVIDIA
// DLSS, 2 AMD FSR, 3 Taa, 4 BasicTaa) and go through selectBackend. The AMD FSR split
// (FSR 3.1.2 / FSR 4.1.2) goes through selectProvider with ids in a disjoint high range
// (>= 0x100) so they can never collide with a backend enum value, present or future.
#define EDPE_DEBUG_PROVIDER_BYPASS 0
#define EDPE_DEBUG_PROVIDER_DLSS 1
#define EDPE_DEBUG_PROVIDER_FSRCORE 2
#define EDPE_DEBUG_PROVIDER_TAA 3
#define EDPE_DEBUG_PROVIDER_BASICTAA 4
#define EDPE_DEBUG_PROVIDER_FSR31 0x100
#define EDPE_DEBUG_PROVIDER_FSR4 0x101

// EDPE self-test report block label width: the writer pads the label column to 38 chars
// (test_module.cpp, "%-38s"), plus up to 5 for the "R1 "/"R2 " round prefixes. name holds a
// full label; longer labels are truncated by the parser, never overflow (UTF-8, NUL kept).
#define EDPE_DEBUG_BLOCK_NAME_CHARS 64

// Parsed view of one measured block of a self-test report (the "PASS R1 AMD FSR 4.1.2
// frames=600 median=..." lines). Plain C so any offline tool can use it without the module.
struct EdpeDebugBlockStat {
    int status;            // 0 PASS, 1 FAIL, 2 SKIP
    unsigned long long frames;
    double medianMs;
    double p99Ms;
    double maxMs;
    double gpuMs;          // -1 when the line carries no gpu= field
    unsigned switches;
    char name[EDPE_DEBUG_BLOCK_NAME_CHARS];  // block label, UTF-8 ("R1 AMD FSR 4.1.2")
};

struct EdpeDebugHost {
    uint32_t version;
    uint32_t size;

    // The host's Dear ImGui context and allocators. The module compiles its own copy of ImGui from the same tree
    // and must call ImGui::SetAllocatorFunctions and ImGui::SetCurrentContext with these before drawing.
    void* imguiContext;
    void* (*imguiAlloc)(size_t size, void* user);
    void (*imguiFree)(void* ptr, void* user);
    void* imguiAllocUser;
    // The host ImGui context that is current right now. EDPE rebuilds its overlay (and context) on some swapchain events, so
    // the module must ask every frame and not keep the pointer it was given at load.
    void* (*currentImguiContext)(void);

    // Provider control. All run on the present thread, inside the host's frame hook.
    int (*selectProvider)(int provider);  // EDPE_DEBUG_PROVIDER_FSR31/FSR4 only (0x100 range); selects the AMD FSR backend. 1 = applied.
    int (*selectBackend)(int backend);    // 0 bypass, 1 DLSS, 2 AMD FSR (keeps its provider), 3 TAA. 1 = applied.
    int (*selectMode)(int mode);          // 1 Native AA ... 5 Ultra Performance. The scene resolution is fixed at game start.
    void (*getState)(int* backend, int* mode, int* fsr4Wanted);
    void (*setState)(int backend, int mode, int fsr4Wanted);  // restores what getState returned

    // Read-only state.
    int (*isFsr4Available)(void);
    int (*isBackendAvailable)(int backend);
    const wchar_t* (*backendUnavailableReason)(int backend);
    void (*getRenderSize)(int* renderW, int* renderH, int* outputW, int* outputH);  // last evaluated frame, 0 if none
    int (*isFsr4Running)(void);
    int (*setFrameGenBackend)(int backend);          // 0 off, 1 AMD FSR frame generation (what the menu combo does, not saved to the ini)
    void (*getFrameGenState)(int* configured, int* active, int* pausedForMenu, float* renderedFps, float* presentedFps);
    int (*menuVisible)(void);
    int (*isFrameGenActive)(void);                   // frame generation is running (the self-test must not switch backends then)
    int (*hasEvaluated)(void);                       // the upscaler has produced at least one frame
    void (*describeProvider)(char* buffer, uint32_t size);  // e.g. "FSR 4.1.2", "FSR 3.1.2 (FSR 4 unavailable)"
    const wchar_t* (*fsr4UnavailableReason)(void);
    float (*gpuTimeMs)(void);                        // GPU time of the active backend, last measured

    void (*log)(const wchar_t* message);             // writes to edpe.log
    void (*flushLog)(void);                          // flushes edpe.log to disk (before TerminateProcess)

    // ABI v2 (appended at the end: every v1 member keeps its offset). Dynamic provider list —
    // the module must not hardcode which upscalers exist. Indices are stable within a session:
    // 0 = bypass (EDPE_DEBUG_PROVIDER_BYPASS, always "available"), then every upscaler backend
    // the host exposes, in UpscalerBackend enum order. The host's kHostProviders table
    // (debug_hook.cpp) is the single source of truth for that list: a backend added to EDPE's
    // enum appears here with its own id and reason, no module change (owner decision 2026-12-09:
    // XeSS is a separate feature like DLSS/FSR).
    int (*providerCount)(void);                        // number of entries; >= 1
    // Fills one entry. idx in [0, providerCount()). name/reason are UTF-8, NUL kept; a NULL
    // buffer or cap 0 skips that field. available is 0/1; reason holds the unavailable
    // explanation (empty when available). Returns 1 on success, 0 for a bad idx or NULL id.
    int (*providerInfo)(int idx, int* id, char* name, uint32_t nameCap,
                        int* available, char* reason, uint32_t reasonCap);

    // DRED toggle ([Test] Dred in edpe.ini, default 0). The host owns edpe.ini (it lives
    // beside dxgi.dll), so the module's checkbox goes through these instead of writing files.
    int (*dredEnabled)(void);                        // current state, 0/1 (cached flag, read once per process)
    void (*setDredEnabled)(int enabled);            // writes [Test] Dred=0/1 to edpe.ini

    // ABI v2.1 (appended at the end: every existing member keeps its offset; minor bump,
    // major handshake unchanged). Live DRED arming state so the developer window can show
    // "armed (N devices tracked)" instead of a static restart hint that stays on screen
    // after arming already happened. Optional: an older host leaves them NULL, the module
    // then falls back to dredEnabled() only.
    int (*dredArmed)(void);                         // 1 once DRED settings were forced on this session
    int (*dredTrackedCount)(void);                  // bridge devices currently tracked for removal reporting

    // ABI v2.3: the v2.2 wantsFrame member was REMOVED from this host table while still
    // unreleased (same PR, never shipped — no host/module pair in the field depends on it).
    // It asked the host whether the module wants a frame: the answer lives in the module, so
    // asking through a host callback was a detour. It now lives on EdpeDebugModule below.
    // Verified unreleased (owner round 9 review): no v2.2 tag exists, EDPE_DEBUG_API_MINOR
    // went 2→3 in the same PR that removed this member, and edpe-test.ps1 ships no prebuilt
    // module — a stale v2.2 module could only come from that unreleased tree, so the major
    // handshake is the whole compat story. If a v2.2 artifact ever ships, pin this removal
    // behind a minor check instead.
};

struct EdpeDebugModule {
    uint32_t version;
    uint32_t size;
    // Called once per presented frame. menuVisible is nonzero when the EDPE menu is open.
    void (*frame)(int menuVisible);
    void (*shutdown)(void);
    // Called once per presented frame whether or not any EDPE UI is showing. Drives the self-test and captures.
    void (*tick)(void);

    // ABI v2.3 (appended at the end: every existing member keeps its offset; minor bump).
    // 1 while the module wants a per-frame draw even with the EDPE menu closed — a running
    // self-test or an active capture banner (implWantsFrame, test_module.cpp: the status text
    // is never cleared, so it is deliberately NOT a trigger — it would keep the overlay alive
    // forever after the first run; a finished capture's verdict banner is cleared at expiry by
    // implWantsFrame itself, so the latch cannot stick). wantsFrame flows module→host,
    // so it lives on THIS table: an inline global in a shared header would give dxgi.dll and
    // edpe_debug.dll one instance each (the module would write its copy, the host read its
    // own — always 0). The host calls it through the function pointer, across the DLL
    // boundary. Contract: the host zero-fills this table before init() (debug_hook.cpp's
    // tryLoad does ZeroMemory explicitly) and null-checks the pointer at every call site, so
    // a pre-v2.3 module leaves it NULL and never asks for a frame on its own. No size-gate
    // constants: the null-check is the single compat contract. Hot-path rule (owner round 9
    // review): wantsFrame() MUST be a pure flag read — no I/O, no locks, no allocation. The
    // host calls it once per presented frame; a blocking implementation defeats UiOnPresent's
    // early return and runs the full overlay path every frame.
    int (*wantsFrame)(void);                        // 1 while a self-test runs or a capture banner is active
};

// Exported by edpe_debug.dll. Returns nonzero on success.
typedef int (*EdpeDebugInitFn)(const struct EdpeDebugHost* host, struct EdpeDebugModule* out);
#define EDPE_DEBUG_INIT_NAME "EdpeDebugInit"

// Exported by edpe_debug.dll: parses the text body of a self-test report (the
// edpe-selftest-<stamp>-mode<N>.txt the module writes) into block stats. Offline — no host,
// no GPU, no game session — so CI and scripts can consume reports without re-implementing the
// format. out == nullptr counts instead of filling (outCapacity is then ignored). Returns the
// number of blocks parsed, or -1 for null text, a negative capacity, or text that is not a
// self-test report.
typedef int (*EdpeDebugParseReportFn)(const char* reportText, struct EdpeDebugBlockStat* out, int outCapacity);
#define EDPE_DEBUG_PARSE_REPORT_NAME "EdpeDebugParseReport"

#ifdef __cplusplus
}
#endif
