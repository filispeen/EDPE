// EDPE developer test module. Drop-in: copy edpe_debug.dll beside dxgi.dll in a developer build with [Overlay] DEV=1.
// Measures every available upscaler option (bypass, FSR 3.1.2, FSR 4.1.2, DLSS, native TAA) from inside the game
// and writes a timestamped edpe-selftest-<date>-<time>-mode<N>.txt and .json next to the DLL (never overwrites an
// earlier run). An optional provider switch stress test runs at the end.
//
// The render scale (mode) is fixed when the game starts, so one run covers one mode; the report records the mode,
// the render size and the output size. Run the sequence once per mode by changing Mode in edpe.ini and restarting.
//
// Optional edpe_debug.ini beside this DLL:
//   [Debug]
//   AutoRun=1        run the sequence once, after the upscaler has been producing frames for StartDelay frames
//   StartDelay=300
//   WarmFrames=120   frames ignored after each switch
//   HoldFrames=600   frames measured per block
//   Rounds=2         the option list is run this many times, alternating forward and reverse order, so slow
//                    scene drift shows up as a difference between rounds
//   IncludeTaa=1     0 = skip the native D3D11 TAA backend
//   RunStress=0      1 = provider switch stress test (plus a settle block) after the measurements
//   StressFrames=600
//   AutoExit=0       1 = close the game after the autorun report is written
//   AutoCapture=0    1 = start one scripted capture (CaptureProvider, see capture_section.inc) after StartDelay
//                    frames instead of the self-test; ignored when AutoRun=1
//   Build=<text>     free-text build identifier copied into the report (the driver script writes branch@commit)
#include "edpe_debug_api.h"

#include "imgui.h"

#include <windows.h>
#include <dwmapi.h>
#include <atomic>
#include <cstddef>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iomanip>
#include <string>
#include <vector>

namespace {

EdpeDebugHost g_hostCopy{};
const EdpeDebugHost* g_host = nullptr;
HMODULE g_self = nullptr;

// ---- settings ----------------------------------------------------------------------------------------------------

struct Settings {
    bool autoRun = false;
    bool autoExit = false;
    bool autoCapture = false;
    int captureProvider = EDPE_DEBUG_PROVIDER_FSR4;
    bool includeTaa = true;
    bool runStress = false;
    int startDelay = 300;
    int warmFrames = 120;
    int holdFrames = 600;
    int rounds = 2;
    int stressFrames = 600;
    std::string build = "unknown";
} g_cfg;

std::wstring moduleDir() {
    wchar_t path[MAX_PATH]{};
    GetModuleFileNameW(g_self, path, MAX_PATH);
    std::wstring p(path);
    const size_t slash = p.find_last_of(L"\\/");
    return slash == std::wstring::npos ? L"" : p.substr(0, slash + 1);
}

void loadSettings() {
    const std::wstring ini = moduleDir() + L"edpe_debug.ini";
    auto num = [&](const wchar_t* key, int def) {
        return static_cast<int>(GetPrivateProfileIntW(L"Debug", key, def, ini.c_str()));
    };
    g_cfg.autoRun = num(L"AutoRun", 0) != 0;
    g_cfg.autoExit = num(L"AutoExit", 0) != 0;
    g_cfg.autoCapture = num(L"AutoCapture", 0) != 0;
    g_cfg.captureProvider = num(L"CaptureProvider", EDPE_DEBUG_PROVIDER_FSR4) == EDPE_DEBUG_PROVIDER_FSR31 ? EDPE_DEBUG_PROVIDER_FSR31 : EDPE_DEBUG_PROVIDER_FSR4;
    g_cfg.includeTaa = num(L"IncludeTaa", 1) != 0;
    g_cfg.runStress = num(L"RunStress", 0) != 0;
    g_cfg.startDelay = std::max(0, num(L"StartDelay", 300));
    g_cfg.warmFrames = std::max(1, num(L"WarmFrames", 120));
    g_cfg.holdFrames = std::max(30, num(L"HoldFrames", 600));
    g_cfg.rounds = std::clamp(num(L"Rounds", 2), 1, 10);
    g_cfg.stressFrames = std::max(60, num(L"StressFrames", 600));
    wchar_t b[256]{};
    GetPrivateProfileStringW(L"Debug", L"Build", L"unknown", b, 256, ini.c_str());
    g_cfg.build.clear();
    for (const wchar_t* c = b; *c; ++c) g_cfg.build.push_back(*c < 128 ? static_cast<char>(*c) : '?');
}

// ---- helpers -----------------------------------------------------------------------------------------------------

double nowMs() {
    static LARGE_INTEGER freq = [] { LARGE_INTEGER f; QueryPerformanceFrequency(&f); return f; }();
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return 1000.0 * static_cast<double>(t.QuadPart) / static_cast<double>(freq.QuadPart);
}

double percentile(std::vector<double> v, double p) {
    if (v.empty()) return 0.0;
    std::sort(v.begin(), v.end());
    const size_t i = std::min(v.size() - 1, static_cast<size_t>(p * static_cast<double>(v.size())));
    return v[i];
}

std::string narrow(const wchar_t* w) {
    if (!w) return {};
    std::string s;
    for (; *w; ++w) s.push_back(*w < 128 ? static_cast<char>(*w) : '?');
    return s;
}

// Escapes a string for embedding inside a JSON string literal (the report writes free-text fields such as build,
// provider and phase name with %s; an unescaped " or \ would produce invalid JSON that breaks results_add.py).
std::string jsonEscape(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (char c : s) {
        switch (c) {
        case '"': out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\b': out += "\\b"; break;
        case '\f': out += "\\f"; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        default:
            if (static_cast<unsigned char>(c) < 0x20) {
                char u[8];
                std::snprintf(u, sizeof(u), "\\u%04x", static_cast<unsigned char>(c));
                out += u;
            } else {
                out.push_back(c);
            }
        }
    }
    return out;
}

std::string timestamp() {
    SYSTEMTIME st;
    GetLocalTime(&st);
    char b[64];
    std::snprintf(b, sizeof(b), "%04d-%02d-%02d %02d:%02d:%02d", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute,
                  st.wSecond);
    return b;
}

std::string fileStamp() {
    SYSTEMTIME st;
    GetLocalTime(&st);
    char b[32];
    std::snprintf(b, sizeof(b), "%04d%02d%02d-%02d%02d%02d", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute,
                  st.wSecond);
    return b;
}

const char* modeName(int mode) {
    switch (mode) {
    case 1: return "Native AA";
    case 2: return "Quality";
    case 3: return "Balanced";
    case 4: return "Performance";
    case 5: return "Ultra Performance";
    default: return "unknown";
    }
}

// Test ids: EDPE_DEBUG_PROVIDER_* (0 bypass, 1 DLSS, 3 TAA, 4 Basic TAA; the AMD FSR split
// uses the disjoint high-range ids 0x100 FSR 3.1.2 / 0x101 FSR 4.1.2). Every phase carries its
// own label from providerInfo(); these helpers only route selection and the expected backend.
const char* optionName(int id) {
    switch (id) {
    case EDPE_DEBUG_PROVIDER_BYPASS: return "Bypass (no reconstruction)";
    case EDPE_DEBUG_PROVIDER_DLSS: return "NVIDIA DLSS";
    case EDPE_DEBUG_PROVIDER_TAA: return "Native TAA";
    case EDPE_DEBUG_PROVIDER_BASICTAA: return "Basic TAA";
    case EDPE_DEBUG_PROVIDER_FSR31: return "AMD FSR 3.1.2";
    case EDPE_DEBUG_PROVIDER_FSR4: return "AMD FSR 4.1.2";
    default: return "?";
    }
}

// Backend enum value (EDPE UpscalerBackend) the option should leave active. Ids below 0x100 ARE
// backend enum values; the AMD split (FSR31/FSR4) runs under the AMD FSR backend (2).
// The host's selectProvider routes the same ids to UpscalerBackend::AmdFsr (debug_hook.cpp
// hostSelectProvider) — both sides hardcode 2 because the ABI is plain C and cannot name the
// enum; a mismatch here breaks finishSteady's readback, so change both together.
int expectedBackend(int id) {
    switch (id) {
    case EDPE_DEBUG_PROVIDER_BYPASS: return 0;
    case EDPE_DEBUG_PROVIDER_DLSS: return 1;
    case EDPE_DEBUG_PROVIDER_TAA: return 3;
    case EDPE_DEBUG_PROVIDER_BASICTAA: return 4;
    case EDPE_DEBUG_PROVIDER_FSR31:
    case EDPE_DEBUG_PROVIDER_FSR4: return 2;
    default: return id < 0x100 ? id : 0;  // a backend added upstream: its id is the enum value
    }
}

void selectOption(int id) {
    // Ids below 0x100 ARE UpscalerBackend enum values (edpe_debug_api.h): pass them straight
    // through. The AMD split (FSR31/FSR4, 0x100 range) is the host's selectProvider's job.
    if (id == EDPE_DEBUG_PROVIDER_FSR31 || id == EDPE_DEBUG_PROVIDER_FSR4) g_host->selectProvider(id);
    else g_host->selectBackend(id);
}

std::string providerLabel() {
    char b[128]{};
    g_host->describeProvider(b, sizeof(b));
    return b;
}

// ---- test model --------------------------------------------------------------------------------------------------

enum class Kind { Steady, Stress, Settle };
enum class Outcome { Pending, Pass, Fail, Skip };

const char* outcomeName(Outcome o) {
    switch (o) {
    case Outcome::Pass: return "PASS";
    case Outcome::Fail: return "FAIL";
    case Outcome::Skip: return "SKIP";
    default: return "PENDING";
    }
}

struct Phase {
    std::string name;
    Kind kind = Kind::Steady;
    int id = EDPE_DEBUG_PROVIDER_FSR31;
    int round = -1;
    Outcome outcome = Outcome::Pending;
    std::string detail;
    int samples = 0;
    double medianMs = 0, p99Ms = 0, maxMs = 0, gpuMedianMs = 0;
    int switches = 0;
    int renderW = 0, renderH = 0, outW = 0, outH = 0;
};

enum class RunState { Idle, Running, Done };

struct Run {
    RunState state = RunState::Idle;
    std::vector<Phase> phases;
    size_t current = 0;
    int counter = 0;
    bool measuring = false;
    std::vector<double> dt, gpu;
    double lastFrame = 0;
    int savedBackend = 0, savedMode = 0, savedFsr4 = 0;
    bool autoRunRun = false;
    std::string started, stamp;
    int modeUsed = 4;
    double sharpness = 0;
    bool stress = false;
    std::vector<int> refused;  // option ids the host refused at beginPhase (backend/mode unchanged): hidden in the menu, reported SKIP
} g_run;

// True when the host refused a switch: recorded in g_run.refused. The refusal is decided once,
// at beginPhase, from the host's synchronous readback (optionUnavailable); it never flips back
// within a run, so later rounds skip the option without re-selecting it.
bool optionRefused(int id) {
    return std::find(g_run.refused.begin(), g_run.refused.end(), id) != g_run.refused.end();
}

// Live readback of a switch: backend unchanged after selectOption, or the run's mode not
// supported by the now active backend. The manager refuses setBackend/setMode synchronously
// (upscaler_backend.cpp: BasicTaaUpscalerBackend::isModeSupported accepts Native/NativeAA only,
// and logs "mode ... not supported by backend ..."), so a mismatch here never resolves. Call
// only from beginPhase, once per phase switch — not on the measure path.
bool optionUnavailable(int id) {
    int backend = 0, mode = 0, fsr4 = 0;
    g_host->getState(&backend, &mode, &fsr4);
    if (backend != expectedBackend(id)) return true;
    // Mode support is a property of the backend (upscaler_backend.h): BasicTaa (4) runs at
    // native resolution only, so a reduced-scale run cannot measure it. AMD/NVIDIA accept all
    // modes; the AMD split (backend 2) is decided by the provider version, not the mode.
    if (backend == 4 && g_run.modeUsed != 0 && g_run.modeUsed != 1) return true;
    return false;
}

#include "capture_section.inc"

void beginPhase();

// Switching backends while frame generation is running crashed the game once (an access violation inside AMD's frame
// generation provider, in a self-test that began with Bypass), so the self-test refuses to start in that state.
void startRun(bool autoRun) {
    if (g_cap.active) return;
    if (g_host->isFrameGenActive() != 0) {  // r10: the check is local; a write-only global added no state
        g_host->log(L"EDPE debug: self-test not started, frame generation is on (turn it off first)");
        return;
    }
    g_run = Run{};
    g_run.state = RunState::Running;
    g_run.autoRunRun = autoRun;
    g_run.started = timestamp();
    g_run.stamp = fileStamp();
    g_run.stress = g_cfg.runStress;
    g_host->getState(&g_run.savedBackend, &g_run.savedMode, &g_run.savedFsr4);
    g_run.modeUsed = (g_run.savedMode >= 1 && g_run.savedMode <= 5) ? g_run.savedMode : 4;
    {
        wchar_t s[64]{};
        GetPrivateProfileStringW(L"Upscaler", L"Sharpness", L"0.0", s, 64, (moduleDir() + L"edpe.ini").c_str());
        g_run.sharpness = _wtof(s);
    }

    // Dynamic provider list from the host (ABI v2 providerCount/providerInfo): nothing here is
    // hardcoded, so a backend added to EDPE's enum (e.g. XeSS, owner decision 2026-12-09)
    // appears in the matrix automatically, unavailable-with-reason on hosts that lack it.
    // The AMD FSR backend (id 2) is split into the two providers the host can actually select
    // (FSR 3.1.2 / FSR 4.1.2 via selectProvider); every other backend selects by id.
    struct Option {
        int id;            // EDPE_DEBUG_PROVIDER_* used by selectOption/expectedBackend
        std::string name;  // display label from providerInfo() (or the FSR split label)
        bool available = false;
        std::string reason;  // why unavailable (empty when available)
    };
    std::vector<Option> options;
    const int count = g_host->providerCount ? g_host->providerCount() : 0;
    for (int i = 0; i < count; ++i) {
        int id = 0, avail = 0;
        char name[64]{}, reason[192]{};
        if (!g_host->providerInfo(i, &id, name, sizeof(name), &avail, reason, sizeof(reason))) continue;
        if (id == 2) {  // AMD FSR backend (UpscalerBackend::AmdFsr, expectedBackend): one option per selectable provider version
            Option a;
            a.id = EDPE_DEBUG_PROVIDER_FSR31;
            a.available = avail != 0;
            a.reason = reason;
            a.name = avail ? std::string("AMD FSR 3.1.2") : std::string("AMD FSR (backend unavailable: ") + reason + ")";
            options.push_back(a);
            Option f;
            f.id = EDPE_DEBUG_PROVIDER_FSR4;
            if (!avail) {
                f.available = false;
                f.reason = reason;
                f.name = std::string("AMD FSR 4.1.2 (backend unavailable: ") + reason + ")";
            } else if (!g_host->isFsr4Available()) {
                f.available = false;
                const std::string why = narrow(g_host->fsr4UnavailableReason());
                f.reason = why.empty() ? "unavailable" : why;
                f.name = std::string("AMD FSR 4.1.2 (") + f.reason + ")";
            } else {
                f.available = true;
                f.name = "AMD FSR 4.1.2";
            }
            options.push_back(f);
            continue;
        }
        Option o;
        o.id = id;
        o.available = avail != 0;
        o.reason = reason;
        o.name = avail ? name : (std::string(name) + " (unavailable: " + reason + ")");
        options.push_back(o);
    }

    // Options in host order; unavailable ones become a single SKIP entry with the reason. The
    // native TAA option honors IncludeTaa=0 (edpe_debug.ini): it is dropped, not skipped.
    std::vector<int> available;
    auto consider = [&](int id, bool isAvailable, const std::string& reason, const std::string& label) {
        if (isAvailable && !optionRefused(id)) { available.push_back(id); return; }
        Phase p;
        p.name = label;
        p.id = id;
        p.outcome = Outcome::Skip;
        p.detail = "unavailable: " + (optionRefused(id) ? "host refused the switch: backend or mode unsupported" : reason);
        g_run.phases.push_back(p);
    };
    for (const auto& o : options) {
        if (o.id == EDPE_DEBUG_PROVIDER_TAA && !g_cfg.includeTaa) continue;
        consider(o.id, o.available, o.reason, o.name);
    }

    for (int r = 0; r < g_cfg.rounds; ++r) {
        std::vector<const Option*> order;
        for (const auto& o : options) {
            if (o.id == EDPE_DEBUG_PROVIDER_TAA && !g_cfg.includeTaa) continue;
            if (!o.available) continue;
            if (optionRefused(o.id)) continue;  // refused earlier this session: no phase, hidden below
            order.push_back(&o);
        }
        if (r % 2 == 1) std::reverse(order.begin(), order.end());
        for (const Option* o : order) {
            Phase p;
            char n[96];
            std::snprintf(n, sizeof(n), "R%d %s", r + 1, o->name.c_str());
            p.name = n;
            p.id = o->id;
            p.round = r;
            g_run.phases.push_back(p);
        }
    }
    // Switch stress needs two selectable providers of the same backend: here FSR 3.1 <-> 4.1
    // when both are available; any other single backend cannot be stress-switched.
    const bool fsr4 = std::find(available.begin(), available.end(), EDPE_DEBUG_PROVIDER_FSR4) != available.end();
    const bool fsr31 = std::find(available.begin(), available.end(), EDPE_DEBUG_PROVIDER_FSR31) != available.end();
    if (g_run.stress && fsr4 && fsr31) {
        Phase s;
        s.name = "switch stress (FSR 3.1.2 <-> 4.1.2)";
        s.kind = Kind::Stress;
        s.id = EDPE_DEBUG_PROVIDER_FSR31;  // F5: matches beginPhase's first select for Stress (:443); a refusal is recorded under FSR31 (:457-460), so the menu filter (:866) hides this row like any other refused option
        g_run.phases.push_back(s);
        Phase t;
        t.name = "settle after stress";
        t.kind = Kind::Settle;
        t.id = EDPE_DEBUG_PROVIDER_FSR4;  // F7: label reflects the stress start state; stress alternates (:714) and may end on FSR31 — the id is a display label, not an assertion (P4 exempts Settle)
        g_run.phases.push_back(t);
    } else if (g_run.stress) {
        Phase s;
        s.name = "switch stress";
        s.kind = Kind::Stress;
        s.outcome = Outcome::Skip;
        s.detail = "needs both FSR 3.1.2 and FSR 4.1.2";
        g_run.phases.push_back(s);
    }

    g_run.current = 0;
    g_run.counter = 0;
    g_run.measuring = false;
    g_run.lastFrame = 0;
    beginPhase();
    g_host->log(L"EDPE debug: self-test started");
}

void beginPhase() {
    // Loop, not recursion: a refusal marks the phase Skip and advances, so every skip path
    // re-enters here. Recursion depth grew with the phase count; the loop bounds it (round-9 I).
    while (true) {
        // Skip entries need no measuring; move to the next runnable phase.
        while (g_run.current < g_run.phases.size() && g_run.phases[g_run.current].outcome == Outcome::Skip) ++g_run.current;
        if (g_run.current >= g_run.phases.size()) return;
        Phase& p = g_run.phases[g_run.current];
        g_run.counter = 0;
        g_run.measuring = false;
        g_run.dt.clear();
        g_run.gpu.clear();
        const int selectId = p.kind == Kind::Stress ? EDPE_DEBUG_PROVIDER_FSR31 : p.id;
        selectOption(selectId);
        // The host refuses an option its backend cannot run: Basic TAA is native-resolution only,
        // so a Performance-scale run cannot switch to it (the manager logs "mode ... not supported
        // by backend ..." and the synchronous readback keeps showing the old backend). A refused
        // option is recorded once, SKIPs now and in every later round, and is hidden from the menu
        // — never measured under its own name, never failed. (Owner decision 2026-12-10: hide
        // refused features dynamically, per the test's own logic.)
        if (optionRefused(selectId)) {
            p.outcome = Outcome::Skip;
            p.detail = "host refused the switch: backend or mode unsupported";
            ++g_run.current;
            continue;
        }
        if (optionUnavailable(selectId)) {
            g_run.refused.push_back(selectId);
            g_host->log(L"EDPE debug: self-test option refused by host (backend/mode unsupported), skipping");
            p.outcome = Outcome::Skip;
            p.detail = "host refused the switch: backend or mode unsupported";
            ++g_run.current;
            continue;
        }
        return;  // runnable phase armed: measuring starts on the next ticks
    }
}

// ---- report ------------------------------------------------------------------------------------------------------

struct Summary {
    int id = 0;
    std::string label;  // phase display label (from providerInfo), for report rows
    int blocks = 0;
    double meanMedian = 0, minMedian = 0, maxMedian = 0, meanGpu = 0, meanP99 = 0;
};

std::vector<Summary> summarize() {
    std::vector<Summary> out;
    for (const auto& p : g_run.phases) {
        if (p.kind != Kind::Steady || p.round < 0 || p.outcome == Outcome::Skip || p.outcome == Outcome::Pending) continue;
        auto it = std::find_if(out.begin(), out.end(), [&](const Summary& s) { return s.id == p.id; });
        if (it == out.end()) {
            Summary s;
            s.id = p.id;
            // strip the "R<n> " round prefix: 4 chars ("R1 ") or 5 ("R10 "+); only 'R' + digits + ' '
            const std::string& nm = p.name;
            size_t k = 0;
            if (!nm.empty() && (nm[0] == 'R')) {
                size_t j = 1;
                while (j < nm.size() && nm[j] >= '0' && nm[j] <= '9') ++j;
                if (j > 1 && j < nm.size() && nm[j] == ' ') k = j + 1;
            }
            s.label = nm.substr(k);
            s.minMedian = p.medianMs;
            s.maxMedian = p.medianMs;
            out.push_back(s);
            it = out.end() - 1;
        }
        ++it->blocks;
        it->meanMedian += p.medianMs;
        it->meanGpu += p.gpuMedianMs;
        it->meanP99 += p.p99Ms;
        it->minMedian = std::min(it->minMedian, p.medianMs);
        it->maxMedian = std::max(it->maxMedian, p.medianMs);
    }
    for (auto& s : out) {
        s.meanMedian /= s.blocks;
        s.meanGpu /= s.blocks;
        s.meanP99 /= s.blocks;
    }
    return out;
}

void writeReport() {
    const std::wstring base = moduleDir();
    char nameBuf[96];
    std::snprintf(nameBuf, sizeof(nameBuf), "edpe-selftest-%s-mode%d", g_run.stamp.c_str(), g_run.modeUsed);
    const std::wstring stem(nameBuf, nameBuf + std::strlen(nameBuf));

    int passed = 0, failed = 0, skipped = 0;
    int rw = 0, rh = 0, ow = 0, oh = 0;
    for (const auto& p : g_run.phases) {
        if (p.outcome == Outcome::Pass) ++passed;
        else if (p.outcome == Outcome::Fail) ++failed;
        else if (p.outcome == Outcome::Skip) ++skipped;
        if (p.outW > 0 && p.renderW > 0 && p.renderW < p.outW) { rw = p.renderW; rh = p.renderH; ow = p.outW; oh = p.outH; }
        else if (p.outW > 0 && rw == 0) { rw = p.renderW; rh = p.renderH; ow = p.outW; oh = p.outH; }
    }
    const auto summary = summarize();

    {
        std::ofstream t(base + stem + L".txt");
        t << "EDPE self-test  " << g_run.started << "\n";
        t << "build: " << g_cfg.build << "\n";
        char m[160];
        std::snprintf(m, sizeof(m), "mode: %d (%s)  sharpness: %.2f  render %dx%d -> output %dx%d", g_run.modeUsed,
                      modeName(g_run.modeUsed), g_run.sharpness, rw, rh, ow, oh);
        t << m << "\n";
        t << "settings: warm=" << g_cfg.warmFrames << " hold=" << g_cfg.holdFrames << " rounds=" << g_cfg.rounds
          << " stress=" << (g_run.stress ? "on" : "off") << "\n\n";
        t << "Summary (mean of per-block median frame time; spread = max-min across rounds, a drift indicator)\n";
        for (const auto& s : summary) {
            char line[200];
            std::snprintf(line, sizeof(line), "  %-28s mean %.2f ms  spread %.2f ms  p99 %.2f ms  gpu %.2f ms  (%d blocks)",
                          s.label.c_str(), s.meanMedian, s.maxMedian - s.minMedian, s.meanP99, s.meanGpu, s.blocks);
            t << line << "\n";
        }
        t << "\nBlocks\n";
        for (const auto& p : g_run.phases) {
            // Original order (owner directive #58): "OUTCOME name frames=... switches=N" — the parser
            // splits at " frames=" and reads the name from label+4, so the name must precede the stats.
            // std::string tail, not a fixed char[96]: a long option label must never truncate the
            // key=value fields (the harness parses frames=/median= after " frames=").
            char statsTail[128];
            std::snprintf(statsTail, sizeof(statsTail), "frames=%u median=%.2f ms p99=%.2f ms max=%.2f ms gpu=%.2f ms switches=%d",
                          static_cast<unsigned>(p.samples), p.medianMs, p.p99Ms, p.maxMs, p.gpuMedianMs, p.switches);
            std::string line(outcomeName(p.outcome));
            line += " ";
            line += p.name;  // full label, never truncated by a fixed buffer
            line += " ";
            line += statsTail;
            t << line << "\n";
            if (!p.detail.empty()) t << "      " << p.detail << "\n";
        }
        t << "\nresult: " << passed << " passed, " << failed << " failed, " << skipped << " skipped\n";
        t << "final provider: " << providerLabel() << "\n";
    }
    {
        std::ofstream j(base + stem + L".json");
        j << "{\n  \"started\": \"" << jsonEscape(g_run.started) << "\",\n";
        j << "  \"build\": \"" << jsonEscape(g_cfg.build) << "\",\n";
        char m[200];
        std::snprintf(m, sizeof(m),
                      "  \"mode\": %d, \"modeName\": \"%s\", \"sharpness\": %.2f,\n  \"renderWidth\": %d, \"renderHeight\": %d, "
                      "\"outputWidth\": %d, \"outputHeight\": %d,\n",
                      g_run.modeUsed, modeName(g_run.modeUsed), g_run.sharpness, rw, rh, ow, oh);
        j << m;
        j << "  \"rounds\": " << g_cfg.rounds << ", \"warmFrames\": " << g_cfg.warmFrames << ", \"holdFrames\": "
          << g_cfg.holdFrames << ",\n";
        j << "  \"passed\": " << passed << ", \"failed\": " << failed << ", \"skipped\": " << skipped << ",\n";
        j << "  \"summary\": [\n";
        for (size_t i = 0; i < summary.size(); ++i) {
            const auto& s = summary[i];
            // Stream fields directly: fixed snprintf buffers truncated long labels mid-object into invalid JSON.
            j << "    {\"option\": \"" << jsonEscape(s.label) << "\", \"blocks\": " << s.blocks
              << ", \"meanMedianMs\": " << std::fixed << std::setprecision(3) << s.meanMedian
              << ", \"minMedianMs\": " << s.minMedian
              << ", \"maxMedianMs\": " << s.maxMedian
              << ", \"meanP99Ms\": " << s.meanP99
              << ", \"meanGpuMs\": " << s.meanGpu << "}"
              << (i + 1 < summary.size() ? "," : "") << "\n";
        }
        j << "  ],\n  \"phases\": [\n";
        for (size_t i = 0; i < g_run.phases.size(); ++i) {
            const auto& p = g_run.phases[i];
            j << "    {\"name\": \"" << jsonEscape(p.name) << "\", \"outcome\": \""
              << outcomeName(p.outcome) << "\", \"frames\": " << p.samples
              << ", \"medianMs\": " << std::fixed << std::setprecision(3) << p.medianMs
              << ", \"p99Ms\": " << p.p99Ms
              << ", \"maxMs\": " << p.maxMs
              << ", \"gpuMedianMs\": " << p.gpuMedianMs
              << ", \"switches\": " << p.switches << "}"
              << (i + 1 < g_run.phases.size() ? "," : "") << "\n";
        }
        j << "  ]\n}\n";
    }
    g_host->log(L"EDPE debug: self-test finished, report written (edpe-selftest-<stamp>-mode<N>.txt/.json)");
}

// ---- phase evaluation --------------------------------------------------------------------------------------------

void collectStats(Phase& p) {
    p.samples = static_cast<int>(g_run.dt.size());
    p.medianMs = percentile(g_run.dt, 0.5);
    p.p99Ms = percentile(g_run.dt, 0.99);
    p.maxMs = g_run.dt.empty() ? 0 : *std::max_element(g_run.dt.begin(), g_run.dt.end());
    p.gpuMedianMs = percentile(g_run.gpu, 0.5);
    g_host->getRenderSize(&p.renderW, &p.renderH, &p.outW, &p.outH);
}

void finishSteady(Phase& p) {
    collectStats(p);
    std::string fails;
    int backend = 0, mode = 0, fsr4 = 0;
    g_host->getState(&backend, &mode, &fsr4);
    const std::string label = providerLabel();
    if (backend != expectedBackend(p.id)) fails += "backend " + std::to_string(backend) + " active, expected " + std::to_string(expectedBackend(p.id)) + "; ";
    if (p.id == EDPE_DEBUG_PROVIDER_FSR4) {
        if (!g_host->isFsr4Running() || label.rfind("FSR 4", 0) != 0) fails += "FSR 4 not active at end of block (" + label + "); ";
        if (p.gpuMedianMs <= 0.0f) fails += "no GPU time reported; ";
    } else if (p.id == EDPE_DEBUG_PROVIDER_FSR31) {
        // FSR 4 must not be running. The label check is for FSR4 trees only: a pre-FSR4 host
        // answers describeProvider() with the constant "FSR3.1.2" (debug_hook.cpp hostDescribeProvider
        // #else branch) and reports the fixed reason "FSR4 not built into this EDPE", so there the
        // backend readback above is the whole proof and the label never matches "FSR 3.1".
        const wchar_t* why = g_host->fsr4UnavailableReason ? g_host->fsr4UnavailableReason() : L"";
        const bool preFsr4Host = !g_host->isFsr4Available() && wcscmp(why, L"FSR4 not built into this EDPE") == 0;
        if (g_host->isFsr4Running() || (!preFsr4Host && label.rfind("FSR 3.1", 0) != 0)) fails += "FSR 3.1.2 not active at end of block (" + label + "); ";
    } else if (!g_run.stress && p.kind == Kind::Steady) {
        // Non-FSR backend: the host's provider label describes the AMD backend only, so for
        // every other option the pass detail names the option label from providerInfo().
    }
    const double stallLimit = std::max(100.0, 8.0 * p.medianMs);
    if (p.maxMs > stallLimit) {
        char b[96];
        std::snprintf(b, sizeof(b), "frame stall %.1f ms (limit %.1f ms); ", p.maxMs, stallLimit);
        fails += b;
    }
    p.outcome = fails.empty() ? Outcome::Pass : Outcome::Fail;
    // Pass detail: the host's live provider label for the AMD split (it names the running
    // version); every other option reports its own label from providerInfo(), never a lookup.
    p.detail = fails.empty() ? "active: " + (p.id == EDPE_DEBUG_PROVIDER_FSR31 || p.id == EDPE_DEBUG_PROVIDER_FSR4 ? label : p.name) : fails;
}

void finishStress(Phase& p) {
    collectStats(p);
    const double stallLimit = 2000.0;  // context creation on a first FSR 4 switch can be slow; a hang is far longer
    p.outcome = p.maxMs <= stallLimit ? Outcome::Pass : Outcome::Fail;
    char b[160];
    std::snprintf(b, sizeof(b), "%d provider switches, longest frame %.1f ms (limit %.0f ms)", p.switches, p.maxMs, stallLimit);
    p.detail = b;
}

void finishRun() {
    g_host->setState(g_run.savedBackend, g_run.savedMode, g_run.savedFsr4);
    g_run.state = RunState::Done;
    writeReport();
    if (g_run.autoRunRun && g_cfg.autoExit) {
        g_host->log(L"EDPE debug: AutoExit=1, closing the game");
        if (g_host->flushLog) g_host->flushLog();  // TerminateProcess skips DllMain detach: flush first
        TerminateProcess(GetCurrentProcess(), 0);
    }
}

void tickRun() {
    const double now = nowMs();
    const double dt = g_run.lastFrame > 0 ? now - g_run.lastFrame : 0;
    g_run.lastFrame = now;

    if (g_run.state != RunState::Running) return;
    if (g_run.current >= g_run.phases.size()) { finishRun(); return; }

    Phase& p = g_run.phases[g_run.current];
    ++g_run.counter;
    const int hold = p.kind == Kind::Stress ? g_cfg.stressFrames : g_cfg.holdFrames;

    if (!g_run.measuring) {
        // Backstop for the beginPhase refusal check. Same contract as beginPhase: a host-refused
        // option is recorded in g_run.refused, reported SKIP (never FAIL) and hidden from the
        // menu — if one reaches warm-up anyway, refuse it here so later rounds skip it too
        // (owner decision 2026-12-10: refused features are skipped and hidden, never measured).
        // F6: same selectId convention as beginPhase (:443) — the stress phase arms FSR31, so the
        // check and the refusal record must use FSR31 too; harmless today (expectedBackend maps
        // both to 2, :199-200) but this site must not silently diverge if that ever splits.
        const int selectId = p.kind == Kind::Stress ? EDPE_DEBUG_PROVIDER_FSR31 : p.id;
        if (!optionRefused(selectId) && optionUnavailable(selectId)) {
            g_run.refused.push_back(selectId);
            p.outcome = Outcome::Skip;
            p.detail = "host refused the switch: backend or mode unsupported";
            ++g_run.current;
            beginPhase();
            return;
        }
        if (g_run.counter >= g_cfg.warmFrames) {
            g_run.measuring = true;
            g_run.counter = 0;
        }
        return;
    }

    if (dt > 0) {
        g_run.dt.push_back(dt);
        g_run.gpu.push_back(g_host->gpuTimeMs());
    }

    if (p.kind == Kind::Stress && g_run.counter % 10 == 0) {
        const int id = ((g_run.counter / 10) % 2 == 0) ? EDPE_DEBUG_PROVIDER_FSR31 : EDPE_DEBUG_PROVIDER_FSR4;
        g_host->selectProvider(id);
        ++p.switches;
    }

    if (g_run.counter >= hold) {
        if (p.kind == Kind::Stress) finishStress(p);
        else finishSteady(p);
        ++g_run.current;
        if (g_run.current >= g_run.phases.size()) { finishRun(); return; }
        beginPhase();
        if (g_run.current >= g_run.phases.size()) finishRun();
    }
}

// ---- UI ----------------------------------------------------------------------------------------------------------

void drawStatusOverlay() {
    if (g_cap.active && !g_cap.statusText.empty()) {
        ImGui::GetForegroundDrawList()->AddText(ImVec2(16, 36), IM_COL32(120, 220, 255, 255), g_cap.statusText.c_str());
    }
    if (g_run.state != RunState::Running || g_run.current >= g_run.phases.size()) return;
    const Phase& p = g_run.phases[g_run.current];
    char b[200];
    std::snprintf(b, sizeof(b), "EDPE self-test: %s (%s, %d frames)", p.name.c_str(), g_run.measuring ? "measuring" : "warming up",
                  g_run.counter);
    ImGui::GetForegroundDrawList()->AddText(ImVec2(16, 16), IM_COL32(255, 220, 80, 255), b);
}

void drawMenu() {
    ImGui::SetNextWindowSize(ImVec2(620, 380), ImGuiCond_FirstUseEver);
    if (!ImGui::Begin("EDPE Developer Tests")) { ImGui::End(); return; }

    ImGui::Text("Provider: %s", providerLabel().c_str());
    // FSR availability, dynamically (owner decision 2026-12-10): read live every frame, so the
    // moment the host initializes the AMD backend (first evaluate) the rows and buttons flip to
    // available. Greyed only while the host really reports the backend unavailable, with its reason.
    const int amdAvail = g_host->isBackendAvailable(2);
    const std::string amdReason = amdAvail ? std::string() : narrow(g_host->backendUnavailableReason(2));
    const bool fsr31Avail = amdAvail != 0;
    const bool fsr4Avail = amdAvail != 0 && g_host->isFsr4Available() != 0;
    const std::string fsr4Reason = fsr31Avail ? narrow(g_host->fsr4UnavailableReason()) : amdReason;
    ImGui::Text("FSR 3.1.2 available: %s", fsr31Avail ? "yes" : "no");
    if (!fsr31Avail) ImGui::TextDisabled("    %s", amdReason.c_str());
    ImGui::Text("FSR 4.1.2 available: %s", fsr4Avail ? "yes" : "no");
    if (!fsr4Avail) ImGui::TextDisabled("    %s", fsr4Reason.c_str());
    // DRED toggle: writes [Test] Dred in edpe.ini through the host (it owns the file). The host
    // refreshes its cache from edpe.ini on every dredEnabled() call (debug_hook.cpp), and the
    // checkbox write also stores directly, so the switch applies immediately. DRED settings apply
    // to devices created after arming, and the bridge
    // device usually already exists at this point - so the state line below says whether arming
    // has actually happened and how many devices are tracked (live, via dredArmed/dredTrackedCount).
    if (g_host->dredEnabled && g_host->setDredEnabled) {
        bool dred = g_host->dredEnabled() != 0;
        if (ImGui::Checkbox("DRED (device removal breadcrumbs)", &dred)) {
            g_host->setDredEnabled(dred ? 1 : 0);
        }
        if (dred) {
            const int armed = g_host->dredArmed ? g_host->dredArmed() : -1;
            const int tracked = g_host->dredTrackedCount ? g_host->dredTrackedCount() : -1;
            if (armed == 1 && tracked > 0) {
                ImGui::TextColored(ImVec4(0.3f, 0.9f, 0.3f, 1.0f), "    armed: %d device(s) tracked", tracked);
            } else if (armed == 1) {
                ImGui::TextColored(ImVec4(0.3f, 0.9f, 0.3f, 1.0f), "    armed: settings on, no device yet (arms at bridge start)");
            } else if (armed == 0) {
                ImGui::TextColored(ImVec4(1.0f, 0.6f, 0.2f, 1.0f), "    not armed yet: arms when the D3D12 bridge (re)starts");
            } else {
                ImGui::TextDisabled("    state unknown (older host)");
            }
        }
    }
    ImGui::Separator();

    const bool running = g_run.state == RunState::Running;
    const bool fgOn = g_host->isFrameGenActive() != 0;
    if (running || fgOn) ImGui::BeginDisabled();
    if (ImGui::Button("Run self-test")) startRun(false);
    if (running || fgOn) ImGui::EndDisabled();
    // Run-local copy for the UI (r10 :794): the checkbox edits runStressUi and copies to
    // g_cfg.runStress only on a user click; startRun snapshots g_cfg.runStress into
    // g_run.stress. A live &g_cfg.runStress made a post-Done flip silently drift the saved
    // config away from edpe_debug.ini (nothing ever wrote it back).
    static bool runStressUi = g_cfg.runStress;  // initialized once from the ini at first draw
    if (running) ImGui::BeginDisabled();
    if (ImGui::Checkbox("Include switch stress at the end", &runStressUi)) g_cfg.runStress = runStressUi;  // explicit copy, not a live pointer
    if (running) ImGui::EndDisabled();
    if (fgOn) {
        ImGui::SameLine();
        ImGui::TextColored(ImVec4(1.0f, 0.6f, 0.2f, 1.0f), "Frame generation is on: turn it off to run the self-test.");
    }
    if (running) {
        // Abort on its own line: SameLine here would land it after the orange fgOn warning, and
        // when !running there is no Abort to place (the button is not rendered at all).
        if (ImGui::Button("Abort")) {
            g_host->setState(g_run.savedBackend, g_run.savedMode, g_run.savedFsr4);
            g_run.state = RunState::Idle;
            g_host->log(L"EDPE debug: self-test aborted, settings restored");
        }
    }

    ImGui::Separator();
    ImGui::TextUnformatted("Frame generation cycle capture (scripted, recorded by PresentMon)");
    const bool capBusy = running || g_cap.active;
    if (capBusy) ImGui::BeginDisabled();
    // Grey the capture buttons when their provider is unavailable (lazy backend init, missing
    // SDK on pre-FSR4 trees) — a capture that cannot select its provider must not be offered.
    if (!fsr4Avail) ImGui::BeginDisabled();
    if (ImGui::Button("Capture: FSR 4.1.2")) startCapture(EDPE_DEBUG_PROVIDER_FSR4);
    if (!fsr4Avail) ImGui::EndDisabled();  // symmetric with the Begin above: when FSR 4 is available there is no fsr4 gate to close, so an unconditional EndDisabled() would pop capBusy's scope (underflow at the capBusy End below)
    ImGui::SameLine();
    if (!fsr31Avail) ImGui::BeginDisabled();
    if (ImGui::Button("Capture: FSR 3.1.2")) startCapture(EDPE_DEBUG_PROVIDER_FSR31);
    if (!fsr31Avail) ImGui::EndDisabled();
    if (capBusy) ImGui::EndDisabled();
    ImGui::TextDisabled("%s", g_cap.statusText.empty() ? "Schedule: CaptureSequence in edpe_debug.ini. The menu can be closed during a capture; a banner marks each phase." : g_cap.statusText.c_str());
    ImGui::Separator();
    // Estimated length from the host's dynamic provider list: steady options are the available,
    // non-refused entries actually measured — same filter as buildPhases' steady loop (its
    // appended stress phase is covered by the stress term below). The FSR backend id 2 covers
    // two sub-provider options (FSR 3.1.2 and FSR 4.1.2); refusals are stored under the
    // sub-provider ids, never under base FSRCORE — so FSR31 and FSR4 are checked
    // independently: one refused does not hide the other. Edge: a stress-phase refusal is
    // recorded under FSR31, so the estimate drops FSR 3.1 after such a run, matching
    // buildPhases. FSR 4 counts only when available, so the estimate never over-counts a
    // phase that will not run.
    const bool fsr4Ok = g_host->isFsr4Available && g_host->isFsr4Available();
    int steadyOptions = 0;
    const int pcount = g_host->providerCount ? g_host->providerCount() : 0;
    for (int i = 0; i < pcount; ++i) {
        int id = 0, avail = 0;
        if (!g_host->providerInfo(i, &id, nullptr, 0, &avail, nullptr, 0) || !avail) continue;  // providerInfo failed or backend unavailable -> +0
        if (id == EDPE_DEBUG_PROVIDER_TAA && !g_cfg.includeTaa) continue;
        if (id == EDPE_DEBUG_PROVIDER_FSRCORE) {
            const bool r31 = optionRefused(EDPE_DEBUG_PROVIDER_FSR31);
            const bool r4 = optionRefused(EDPE_DEBUG_PROVIDER_FSR4);
            steadyOptions += (!r31 ? 1 : 0) + ((fsr4Ok && !r4) ? 1 : 0);
            continue;
        }
        if (optionRefused(id)) continue;  // refused non-FSR switches produce no measured phase
        steadyOptions += 1;
    }
    const int frames = g_cfg.rounds * steadyOptions * (g_cfg.warmFrames + g_cfg.holdFrames) +
                       (g_cfg.runStress ? 2 * g_cfg.warmFrames + g_cfg.stressFrames + g_cfg.holdFrames : 0);
    ImGui::TextDisabled("Hold still in a static scene. About %d frames (roughly %d s at 100 fps).", frames, frames / 100);

    if (!g_run.phases.empty()) {
        ImGui::Separator();
        // Refused options are hidden entirely (owner decision 2026-12-10): the host's refusal
        // (mode unsupported by backend, e.g. Basic TAA at a reduced render scale) is shown once
        // as a line instead of a per-option FAIL row that makes the run look broken.
        const bool anyRefused = !g_run.refused.empty();
        for (const auto& p : g_run.phases) {
            if (optionRefused(p.id)) continue;
            ImGui::Text("%-7s %-36s median %.2f  p99 %.2f  max %.2f  gpu %.2f ms", outcomeName(p.outcome), p.name.c_str(),
                        p.medianMs, p.p99Ms, p.maxMs, p.gpuMedianMs);
            if (!p.detail.empty()) ImGui::TextDisabled("    %s", p.detail.c_str());
        }
        if (anyRefused) {
            std::string names;
            for (int id : g_run.refused) { if (!names.empty()) names += ", "; names += optionName(id); }
            ImGui::TextDisabled("Hidden: unsupported by the active backend at this render scale (%s).", names.c_str());
        }
        if (g_run.state == RunState::Done) ImGui::TextDisabled("Report: edpe-selftest-<stamp>-mode<N>.txt / .json beside this DLL");
    }
    ImGui::End();
}

int g_evalFrames = 0;
bool g_autoRunDone = false;

// Runs once per presented frame whether or not any EDPE UI is showing.
void tick() {
    if (!g_host) return;
    if (g_host->hasEvaluated()) ++g_evalFrames; else g_evalFrames = 0;

    if (!g_autoRunDone && g_run.state == RunState::Idle && !g_cap.active && g_evalFrames >= g_cfg.startDelay) {
        if (g_cfg.autoRun) {
            g_autoRunDone = true;
            startRun(true);
        } else if (g_cfg.autoCapture) {
            g_autoRunDone = true;
            startCapture(g_cfg.captureProvider);
        }
    }

    tickRun();
    tickCapture();
}

// ABI v2.3 wantsFrame, called by the host across the DLL once per presented frame
// (EdpeDebugWantsFrame, debug_hook.cpp). Latch: Running or active capture or non-empty banner;
// RunState::Done and statusText must NOT light it (they stick after the first run). Keep it at
// no I/O, no locks, no allocation. Banner expiry is cleared here because frame()
// stops running once wantsFrame goes false with the menu closed; without this clear the verdict
// banner latches non-empty forever. Same condition and clock as capDrawBanner.
int implWantsFrame() {
    if (!g_cap.banner.empty() && !g_cap.active && nowMs() > g_cap.bannerUntilMs) {
        g_cap.banner.clear();  // expired verdict: same rule as capDrawBanner's clear
    }
    return (g_run.state == RunState::Running || g_cap.active || !g_cap.banner.empty()) ? 1 : 0;
}

// Runs only while the EDPE menu or the performance overlay is drawing: UI only.
void frame(int menuVisible) {
    if (!g_host || !g_host->currentImguiContext) return;
    void* live = g_host->currentImguiContext();
    static void* lastCtx = nullptr;
    static bool loggedFirst = false;
    if (!loggedFirst || live != lastCtx) {
        wchar_t msg[160];
        swprintf_s(msg, L"EDPE debug: frame() ImGui context %p (menuVisible=%d)%ls", live, menuVisible,
                   loggedFirst ? L" changed" : L"");
        g_host->log(msg);
        loggedFirst = true;
        lastCtx = live;
    }
    if (!live) return;
    ImGui::SetCurrentContext(static_cast<ImGuiContext*>(live));
    drawStatusOverlay();
    if (g_cap.active || !g_cap.banner.empty()) capDrawBanner();  // capture progress banner, visible without the menu
    if (menuVisible) drawMenu();
}

void shutdown() {}

} // namespace

BOOL WINAPI DllMain(HINSTANCE inst, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        g_self = inst;
        DisableThreadLibraryCalls(inst);
    }
    return TRUE;
}

extern "C" __declspec(dllexport) int EdpeDebugInit(const EdpeDebugHost* host, EdpeDebugModule* out) {
    if (!host || !out) return 0;
    // version/size and the full table are written only after every guard passes. A refused init
    // leaves the host's zero-fill in place; the host re-checks the pointers after init and
    // refuses a half-filled table.
    // Size before version: an undersized host table makes the version read unsafe. The threshold
    // is the offset of the first optional member (dredArmed, ABI v2.1): every member this module
    // calls *unconditionally* must be covered, but dredArmed/dredTrackedCount are host-table
    // members documented optional (api.h) and every module-side call site null-checks them, so a
    // v2.0 host that stops before dredArmed is accepted, not refused. wantsFrame is the
    // MODULE-table optional member (flows module→host; no module-side call site). Major must
    // match exactly; a newer minor is accepted (appended members only — the module reads what its
    // size threshold covers). v1 hosts (version < 2.0 packed) are refused, not adapted.
    constexpr uint32_t HOST_TABLE_SIZE_MIN = static_cast<uint32_t>(offsetof(EdpeDebugHost, dredArmed));
    static_assert(HOST_TABLE_SIZE_MIN == static_cast<uint32_t>(offsetof(EdpeDebugHost, dredArmed)),
                  "gate pinned to first optional host member");
    if (host->size < HOST_TABLE_SIZE_MIN) return 0;
    if ((host->version >> 16) != EDPE_DEBUG_API_MAJOR) return 0;
    // The host table lives on the host's stack during init: keep a copy, byte count clamped to
    // what the host declared (a newer host may append members; uncovered pointers stay NULL and
    // every call site guards on them).
    memcpy(&g_hostCopy, host, (std::min)(host->size, static_cast<uint32_t>(sizeof(EdpeDebugHost))));
    g_host = &g_hostCopy;
    ImGui::SetAllocatorFunctions(host->imguiAlloc, host->imguiFree, host->imguiAllocUser);
    loadSettings();
    out->version = EDPE_DEBUG_API_VERSION;  // written after validation, matching out->size
    out->size = sizeof(EdpeDebugModule);
    out->frame = frame;
    out->tick = tick;
    out->shutdown = shutdown;
    out->wantsFrame = implWantsFrame;  // ABI v2.3: module→host, read live through the table
    return 1;
}

// Offline report parser (see edpe_debug_api.h): turns the text body of a self-test report into
// block stats. No host, no GPU — CI and scripts consume reports through this without
// re-implementing the format. Parses the block lines written by writeReport above, so the
// parser and the writer stay in one file and cannot drift apart.
extern "C" __declspec(dllexport) int EdpeDebugParseReport(const char* reportText, EdpeDebugBlockStat* out, int outCapacity) {
    if (!reportText) return -1;
    if (outCapacity < 0) return -1;            // out == nullptr counts instead of filling
    if (!strstr(reportText, "EDPE self-test")) return -1;  // not one of our reports
    int count = 0;
    const char* p = reportText;
    while ((p = strstr(p, "\n")) != nullptr) {
        ++p;
        int status = -1;
        if (strncmp(p, "PASS", 4) == 0) status = 0;
        else if (strncmp(p, "FAIL", 4) == 0) status = 1;
        else if (strncmp(p, "SKIP", 4) == 0) status = 2;
        if (status < 0) continue;
        unsigned long long frames = 0;
        double median = 0.0, p99 = 0.0, maxv = 0.0;
        unsigned switches = 0;
        // The block name column is padded ("R1 AMD FSR 4.1.2<spaces>frames=..."), so the label
        // contains spaces and sscanf cannot stop before "frames=". Capture the whole line, then
        // cut at " frames=" and require the key=value tail after it.
        char label[512]{};
        if (sscanf_s(p, "%511[^\n]", label, static_cast<unsigned>(sizeof(label))) < 1) continue;
        char* fe = strstr(label, " frames=");
        if (!fe) continue;
        *fe = '\0';
        const char* rest = fe + 1;
        double gpuMs = -1.0;
        unsigned framesVal = 0;  // %u consumer must receive unsigned*: parse here, widen to frames below
        if (sscanf_s(rest, "frames=%u median=%lf ms p99=%lf ms max=%lf ms gpu=%lf ms switches=%u",
                     &framesVal, &median, &p99, &maxv, &gpuMs, &switches) != 6) {
            gpuMs = -1.0;  // reset: the failed attempt above may have written a partial value
            if (sscanf_s(rest, "frames=%u median=%lf ms p99=%lf ms max=%lf ms switches=%u",
                         &framesVal, &median, &p99, &maxv, &switches) != 5) {
                continue;  // neither the 6-field gpu= format nor the 5-field no-gpu fallback
            }
            // 5-field match: legacy/hand-edited reports without a gpu= field (the current
            // writeReport() always emits gpu=, so this is back-compat only); gpuMs stays -1
            // (api.h contract for "no GPU time reported").
        }
        frames = framesVal;  // unsigned long long <- unsigned, value fits (producer emits %u)
        char name[128]{};
        strncpy_s(name, label + 4, _TRUNCATE);  // strip the "PASS"/"FAIL"/"SKIP" prefix
        while (name[0] == ' ') { memmove(name, name + 1, strlen(name)); }  // left-align ("switch stress ...")
        if (out && count >= outCapacity) break;  // fill path only: capacity reached
        if (out) {  // out == nullptr: count only, never fill (contract in edpe_debug_api.h)
            EdpeDebugBlockStat& b = out[count];
            b.status = status;
            b.frames = frames;
            b.medianMs = median;
            b.p99Ms = p99;
            b.maxMs = maxv;
            b.gpuMs = gpuMs;
            b.switches = switches;
            // Trim the column padding from both ends of the label.
            char* ne = name + strlen(name);
            while (ne > name && ne[-1] == ' ') *--ne = '\0';
            char* ns = name;
            while (*ns == ' ') ++ns;
            strncpy_s(b.name, ns, _TRUNCATE);
        }
        ++count;
    }
    return count;
}
