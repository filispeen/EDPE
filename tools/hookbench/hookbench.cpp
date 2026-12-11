// hookbench: CPU cost of the D3D11 calls that EDPE hooks, measured from outside.
//
// The program links d3d11.dll and dxgi.dll the normal way, so a dxgi.dll placed next to the
// executable (the EDPE proxy) is loaded exactly as it is in the game. With no dxgi.dll next to
// the executable, the system DLL is used, which gives the driver-only baseline.
//
// Each phase runs a fixed number of frames. A frame submits a fixed set of calls, then Presents.
// The submission time of each frame is measured with QPC (two calls per frame, no per-call
// timers), so the result includes everything EDPE does inside its hooks.
//
// Phases:
//   mixed    the in-game call mix: draws with Map/Unmap, PSSetSamplers and OMSetRenderTargets
//            spread between them (counts from the in-game DEV=1 timing log)
//   draw     draws only
//   map      Map(WRITE_DISCARD) + Unmap pairs only
//   sampler  PSSetSamplers only
//   rt       OMSetRenderTargets only
//
// Output: one JSON object per phase, one per line, appended to --out (and printed).

#define NOMINMAX
#include <d3d11.h>
#include <d3dcompiler.h>
#include <dxgi1_2.h>
#include <windows.h>
#include <winver.h>
#include <immintrin.h>

#include <algorithm>
#include <cwctype>
#include <filesystem>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <string>
#include <string_view>
#include <vector>

#include "replay_parse.h"

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "d3dcompiler.lib")
#pragma comment(lib, "winmm.lib")
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "version.lib")

namespace {

// File-based diagnostic channel. OutputDebugStringW is discarded when no debugger is attached,
// so it silently produced nothing for the whole P0 latch hunt. These append to a fixed file next
// to the executable (resolved from GetModuleFileNameW, no CWD dependence) so every diagnostic run
// leaves evidence. A read-only exe dir disables diag with a one-time stderr note, then stays silent.
void diag(const wchar_t* fmt, ...) {
    static wchar_t s_path[MAX_PATH]{};
    static bool s_disabled = false;
    if (s_disabled) return;
    if (!s_path[0]) {
        wchar_t exe[MAX_PATH]{};
        if (GetModuleFileNameW(nullptr, exe, MAX_PATH) == 0 || !wcsrchr(exe, L'\\')) {
            s_disabled = true;
            std::fwprintf(stderr, L"diag disabled: exe path unresolved (GetModuleFileNameW err %lu)\n", GetLastError());
            return;
        }
        wchar_t* slash = wcsrchr(exe, L'\\');
        *slash = 0;
        wcscpy_s(s_path, MAX_PATH, exe);
        wcscat_s(s_path, MAX_PATH, L"\\hookbench_diag.txt");
    }
    std::FILE* f = nullptr;
    if (_wfopen_s(&f, s_path, L"a") != 0 || !f) {
        if (!s_disabled) {
            s_disabled = true;  // one-time note: diagnostics are off, the run must not fail over them
            std::fwprintf(stderr, L"diag disabled: cannot open %ls\n", s_path);
        }
        return;
    }
    va_list ap;
    va_start(ap, fmt);
    vfwprintf(f, fmt, ap);
    va_end(ap);
    std::fclose(f);
}

struct Options {
    int frames = 600;
    int warmup = 120;
    int draws = 30000;
    int maps = 1900;
    int samplers = 1650;
    int rts = 120;
    bool jitter = false;
    bool drawHooks = false;  // tier 2: ask EDPE to install its draw hooks (EDPE_BeginDrawHooksForTest)
    std::wstring phases = L"mixed,draw,map,sampler,rt";
    std::wstring out;
    std::wstring label = L"unlabelled";
    std::wstring mix = L"default";
    std::wstring preset = L"none";
    double instancedDraws = 0.0;  // share of draws issued instanced (they leave EDPE's capture check at the size gate)
    double viewmodelDraws = 0.0;  // share of render-target blocks drawn with a viewmodel stencil reference (0x10)
    double sceneDraws = 1.0;  // share of render-target blocks drawn with the scene depth buffer bound
    bool sceneMrt = false;    // --scene-mrt 1: emulate Cobra's main-scene pass so EDPE observes scene
    bool requireEdpe = false; // --require-edpe 1: exit 6 when the loaded dxgi.dll is not the EDPE proxy
    bool bridge = false;      // --bridge 1: run EDPE's DRED proof against a hookbench-DRED-injected
                              // build (tools/hookbench/apply_dred_hook.py + [Test] Dred=1 ini). The
                              // injected dxgi.dll enables DRED at its own device creation and polls per
                              // Present; hookbench only verifies the injection and runs. Default 0: no check.
                              // color/depth and reconstruction runs game-free (needs --draw-hooks 1):
                              // a 4-MRT bind with the Elite G-buffer formats (slot0 R10G10B10A2,
                              // slot1/2 R8G8B8A8, slot3 R11G11B10_FLOAT = motion color) over a
                              // R32G8X24_TYPELESS depth, then the deferred-lighting bind back to the
                              // backbuffer RTV0 with no DSV (the HDR-slot0 transition).
    std::wstring replay;  // EDPE scene capture file (edpe-scenecb-*.bin)
    bool showVersion = false;  // --version: print the build version and exit (resource string, exeVersion() fallback)
    bool selfTest = false;     // --self-test: run a short replay+MRT pass and assert MAIN latched (exit 9 on fail)
    int fgCycleFrames = 0;  // --fg-cycle N: every N frames, create then destroy an overlay child window like
                            // FG teardown does (WS_CHILD|WS_VISIBLE|WS_DISABLED, then DestroyWindow). Approximates
                            // the DWM present-path change at FG teardown without a real upscaler; trust a game
                            // capture over this for the definitive present mode.
    int fgPresentFrames = 0;  // --fg-present N: every N frames, arm EDPE's real FG runtime on this swapchain
                              // (EDPE_TestFgPresent) for N-5 frames, then tear it down. This drives the actual
                              // D3D12 proxy presenter (overlay child + second swapchain on the same HWND) and its
                              // teardown, reproducing the present-mode contention game-free. Needs a build whose
                              // dxgi.dll exports EDPE_TestFgPresent; no-op otherwise.
    int sleepMs = 0;  // --sleep-ms N: sleep N milliseconds after each Present to throttle framerate. For capture
                      // runs so hookbench stays on screen long enough for PresentMon to record frames. 0 = no sleep.
    int heartbeatFrames = 0;  // --heartbeat N: every N frames, print "frame <n> fg=<0|1> present_ms=<x>" to stdout
                              // and flush. For capture runs so the agent can see progress and detect hangs. 0 = off.
};

bool parseMix(const std::wstring& text);

// Scene presets from the DEV=1 timing and census logs at the CPU-bound station spot (FSR 4 Performance):
// call counts per frame, the Map/Unmap buffer mix (census 'kind'), the share of indexed draws that leave the
// capture check at the size gate (census 'shape'), and the share of the rest with a viewmodel stencil reference
// (census fullCheck / (fastSkip + fullCheck)). Day: drawcensus_fpon.edpe.log; night: drawopt_bba514d_night.edpe.log.
bool applyPreset(const std::wstring& name, Options& o) {
    if (name == L"day") {
        o.draws = 36040; o.maps = 1879; o.samplers = 1536; o.rts = 111;
        o.mix = L"cbSmall=166,cb192_208=385,cbMid=407,vertex=234,index=1,otherBuffer=222,cb5376=467";
        o.instancedDraws = 0.682; o.viewmodelDraws = 0.029;
    } else if (name == L"night") {
        o.draws = 12636; o.maps = 1606; o.samplers = 1479; o.rts = 99;
        o.mix = L"cbSmall=139,cb192_208=364,cbMid=226,vertex=237,index=1,otherBuffer=188,cb5376=453";
        o.instancedDraws = 0.623; o.viewmodelDraws = 0.074;
    } else {
        return false;
    }
    o.preset = name;
    return parseMix(o.mix);
}

// Validated numeric argument parse: rejects non-numeric and out-of-range tokens instead of
// silently becoming 0 (_wtoi's failure mode: "--warmup abc" -> 0 skews every stat).
bool nextNum(const wchar_t* tok, const wchar_t* name, long long& outVal) {
    if (!tok || !*tok) return false;
    errno = 0;
    wchar_t* end = nullptr;
    const long long v = wcstoll(tok, &end, 10);
    if (errno == ERANGE || !end || *end != L'\0') {
        std::fwprintf(stderr, L"bad value for %ls: %ls\n", name, tok);
        return false;
    }
    outVal = v;
    return true;
}

bool parseArgs(int argc, wchar_t** argv, Options& o) {
    bool mixGiven = false;
    std::wstring mixText;
    for (int i = 1; i < argc; ++i) {
        const std::wstring a = argv[i];
        auto next = [&](const wchar_t* name) -> const wchar_t* {
            if (i + 1 >= argc) {
                std::fwprintf(stderr, L"missing value for %ls\n", name);
                return nullptr;
            }
            return argv[++i];
        };
        auto nextInt = [&](const wchar_t* name, int& dst) -> bool {
            long long v = 0;
            if (!nextNum(next(name), name, v)) return false;
            dst = static_cast<int>(v);
            return true;
        };
        if (a == L"--frames") { if (!nextInt(L"--frames", o.frames)) return false; }
        else if (a == L"--warmup") { if (!nextInt(L"--warmup", o.warmup)) return false; }
        else if (a == L"--draws") { if (!nextInt(L"--draws", o.draws)) return false; }
        else if (a == L"--maps") { if (!nextInt(L"--maps", o.maps)) return false; }
        else if (a == L"--samplers") { if (!nextInt(L"--samplers", o.samplers)) return false; }
        else if (a == L"--rts") { if (!nextInt(L"--rts", o.rts)) return false; }
        else if (a == L"--jitter") { int v = 0; if (!nextInt(L"--jitter", v)) return false; o.jitter = v != 0; }
        else if (a == L"--preset") {
            const wchar_t* p = next(L"--preset");
            if (!p || !applyPreset(p, o)) {
                std::fwprintf(stderr, L"unknown --preset (day, night)\n");
                return false;
            }
        }
        else if (a == L"--instanced-draws") { const wchar_t* v = next(L"--instanced-draws"); if (!v) return false; o.instancedDraws = _wtof(v); }
        else if (a == L"--viewmodel-draws") { const wchar_t* v = next(L"--viewmodel-draws"); if (!v) return false; o.viewmodelDraws = _wtof(v); }
        else if (a == L"--scene-draws") { const wchar_t* v = next(L"--scene-draws"); if (!v) return false; o.sceneDraws = _wtof(v); }
        else if (a == L"--scene-mrt") { int v = 0; if (!nextInt(L"--scene-mrt", v)) return false; o.sceneMrt = v != 0; }
        else if (a == L"--require-edpe") { int v = 0; if (!nextInt(L"--require-edpe", v)) return false; o.requireEdpe = v != 0; }
        else if (a == L"--bridge") { int v = 0; if (!nextInt(L"--bridge", v)) return false; o.bridge = v != 0; }
        else if (a == L"--draw-hooks") { int v = 0; if (!nextInt(L"--draw-hooks", v)) return false; o.drawHooks = v != 0; }
        else if (a == L"--phases") { const wchar_t* v = next(L"--phases"); if (!v) return false; o.phases = v; }
        else if (a == L"--out") { const wchar_t* v = next(L"--out"); if (!v) return false; o.out = v; }
        else if (a == L"--label") { const wchar_t* v = next(L"--label"); if (!v) return false; o.label = v; }
        else if (a == L"--replay") { const wchar_t* v = next(L"--replay"); if (!v) return false; o.replay = v; }
        else if (a == L"--fg-cycle") { if (!nextInt(L"--fg-cycle", o.fgCycleFrames)) return false; }
        else if (a == L"--fg-present") { if (!nextInt(L"--fg-present", o.fgPresentFrames)) return false; }
        else if (a == L"--sleep-ms") { if (!nextInt(L"--sleep-ms", o.sleepMs)) return false; }
        else if (a == L"--heartbeat") { if (!nextInt(L"--heartbeat", o.heartbeatFrames)) return false; }
        else if (a == L"--version") o.showVersion = true;
        else if (a == L"--self-test") o.selfTest = true;
        else if (a == L"--mix") {
            const wchar_t* v = next(L"--mix");
            if (!v) return false;
            mixGiven = true;
            mixText = v;
        }
        else {
            std::fwprintf(stderr, L"unknown argument %ls\n", a.c_str());
            return false;
        }
    }
    // Deterministic preset/mix order: the loop above records --mix without applying it, so an
    // explicit --mix always wins over --preset regardless of argument order (applyPreset overwrote
    // o.mix inline before, making "--preset day --mix ..." and the reverse differ).
    if (mixGiven) {
        o.mix = mixText;
        if (!parseMix(o.mix)) {
            std::fwprintf(stderr, L"bad --mix: use cbSmall=N,cb192_208=N,cbMid=N,cbLarge=N,vertex=N,index=N,otherBuffer=N,cb5376=N\n");
            return false;
        }
    }
    // fg-present window: the arm lasts fgPresentFrames-5 frames; below 10 the disarm condition
    // is true on the arming frame itself, so arm and teardown collapse to zero visible frames.
    if (o.fgPresentFrames > 0 && o.fgPresentFrames < 10) {
        std::fwprintf(stderr, L"--fg-present must be >= 10 (arm window is N-5 frames)\n");
        return false;
    }
    return o.frames > 0 && o.warmup >= 0 && o.draws >= 0 && o.maps >= 0 && o.samplers >= 0 && o.rts >= 0;
}

double qpcFreq() {
    static double f = [] {
        LARGE_INTEGER v{};
        QueryPerformanceFrequency(&v);
        return static_cast<double>(v.QuadPart);
    }();
    return f;
}

inline long long qpcNow() {
    LARGE_INTEGER v{};
    QueryPerformanceCounter(&v);
    return v.QuadPart;
}

std::wstring moduleNameOf(const void* address) {
    HMODULE module = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            static_cast<LPCWSTR>(address), &module) || !module) {
        return L"?";
    }
    wchar_t path[MAX_PATH]{};
    GetModuleFileNameW(module, path, MAX_PATH);
    const wchar_t* name = wcsrchr(path, L'\\');
    return name ? name + 1 : path;
}

std::string narrow(const std::wstring& w) {
    std::string s;
    // JSON strings must escape backslash and double-quote. A label or path with a quote would
    // otherwise emit invalid JSON. Backslashes become '/' directly: jsonl paths are forward-slash
    // on all platforms, so no '\\' is ever emitted and no post-hoc byte rewrite is needed (a
    // later '\\'->'/' pass would corrupt the '\"' escape into /").
    for (wchar_t c : w) {
        if (c == L'"') s += "\\\"";
        else if (c == L'\\') s += '/';
        else s.push_back(c < 128 ? static_cast<char>(c) : '?');
    }
    return s;
}

// Build version, stamped into the PE version resource by stamp_version.ps1 at build time.
std::wstring exeVersion() {
    wchar_t path[MAX_PATH]{};
    GetModuleFileNameW(nullptr, path, MAX_PATH);
    const DWORD sz = GetFileVersionInfoSizeW(path, nullptr);
    if (sz == 0) return L"0.0.0.0";
    std::vector<unsigned char> buf(sz);
    if (!GetFileVersionInfoW(path, 0, sz, buf.data())) return L"0.0.0.0";
    VS_FIXEDFILEINFO* ffi = nullptr;
    UINT len = 0;
    if (!VerQueryValueW(buf.data(), L"\\", reinterpret_cast<LPVOID*>(&ffi), &len) || !ffi || len < sizeof(*ffi))
        return L"0.0.0.0";
    wchar_t out[64]{};
    std::swprintf(out, 64, L"%u.%u.%u.%u", HIWORD(ffi->dwFileVersionMS), LOWORD(ffi->dwFileVersionMS),
                 HIWORD(ffi->dwFileVersionLS), LOWORD(ffi->dwFileVersionLS));
    return out;
}

// Emits the version resource's FileVersion string (blank if none stamped).
std::wstring exeFileVersionString() {
    wchar_t path[MAX_PATH]{};
    GetModuleFileNameW(nullptr, path, MAX_PATH);
    const DWORD sz = GetFileVersionInfoSizeW(path, nullptr);
    if (sz == 0) return L"";
    std::vector<unsigned char> buf(sz);
    if (!GetFileVersionInfoW(path, 0, sz, buf.data())) return L"";
    wchar_t* val = nullptr;
    UINT len = 0;
    if (!VerQueryValueW(buf.data(), L"\\StringFileInfo\\040904b0\\FileVersion", reinterpret_cast<LPVOID*>(&val), &len) || !val)
        return L"";
    return val;
}

struct Stats {
    double median = 0, mean = 0, p10 = 0, p90 = 0, min = 0;
};

Stats summarize(std::vector<double> v) {
    Stats s;
    if (v.empty()) return s;
    std::sort(v.begin(), v.end());
    auto pct = [&](double p) { return v[static_cast<size_t>(p * (v.size() - 1) + 0.5)]; };
    s.median = pct(0.5);
    s.p10 = pct(0.1);
    s.p90 = pct(0.9);
    s.min = v.front();
    double sum = 0;
    for (double x : v) sum += x;
    s.mean = sum / v.size();
    return s;
}

LRESULT CALLBACK wndProc(HWND w, UINT m, WPARAM wp, LPARAM lp) {
    return DefWindowProcW(w, m, wp, lp);
}

template <typename T>
void safeRelease(T*& p) {
    if (p) {
        p->Release();
        p = nullptr;
    }
}

// Map/Unmap work is drawn from pools of buffers by kind, matching the classes EDPE's DEV=1
// 'EDPE map census' line reports. --mix sets the relative weight of each kind; the default is the
// first tier 1 pool (5 small, 1 208-byte, 6 mid-size constant buffers in 12). The 5376-byte scene
// constant buffer is separate: the game has one and maps it about once per frame, so it is mapped
// once at the start of a frame.
enum Kind { kCbSmall, kCb208, kCbMid, kCbLarge, kVertex, kIndex, kOther, kScene, kKindCount };
const wchar_t* const kKindNames[kKindCount] = {L"cbSmall", L"cb192_208", L"cbMid", L"cbLarge", L"vertex", L"index",
                                               L"otherBuffer", L"cb5376"};
const std::vector<UINT> kKindSizes[kKindCount] = {
    {64, 96, 128, 160, 256}, {208}, {320, 512, 768, 1024, 2048, 4096}, {8192, 16384}, {65536}, {32768},
    {4096}, {5376}};
constexpr size_t kPerKind = 8;      // buffers per kind
constexpr UINT kStreamWrite = 256;  // bytes written per vertex/index/other buffer map
constexpr UINT kSceneCbBytes = 5376;
double g_mix[kKindCount] = {5, 1, 6, 0, 0, 0, 0, 0};

bool parseMix(const std::wstring& text) {
    for (double& w : g_mix) w = 0;
    size_t pos = 0;
    while (pos < text.size()) {
        size_t comma = text.find(L',', pos);
        if (comma == std::wstring::npos) comma = text.size();
        const std::wstring item = text.substr(pos, comma - pos);
        const size_t eq = item.find(L'=');
        if (eq == std::wstring::npos) return false;
        const std::wstring name = item.substr(0, eq);
        int k = -1;
        for (int i = 0; i < kKindCount; ++i) if (name == kKindNames[i]) { k = i; break; }
        if (k < 0) return false;
        g_mix[k] = _wtof(item.substr(eq + 1).c_str());
        pos = comma + 1;
    }
    double sum = 0;
    for (double w : g_mix) sum += w;
    return sum > 0;
}

struct Scene {
    ID3D11Device* device = nullptr;
    ID3D11DeviceContext* ctx = nullptr;
    IDXGISwapChain* swap = nullptr;
    // EDPE_TestFgPresent(swap, enable) when the loaded dxgi.dll exports it; drives EDPE's real FG runtime
    // against this swapchain for the game-free present-mode test. Null on builds without the export.
    BOOL(WINAPI* testFgPresent)(IDXGISwapChain*, int) = nullptr;
    // --bridge: verified in main that the loaded dxgi.dll is a hookbench-DRED-injected build
    // (apply_dred_hook.py); it enables DRED at its own device creation and polls per Present.
    // hookbench never calls into it - no bridge pointers here.
    ID3D11RenderTargetView* rtv = nullptr;
    ID3D11DepthStencilView* dsv = nullptr;
    ID3D11Texture2D* otherDepth = nullptr;  // a second depth buffer (stands in for shadow maps and other passes)
    ID3D11DepthStencilView* otherDsv = nullptr;
    // --scene-mrt: the Cobra main-scene pass. Four G-buffer RTVs over one R32G8X24_TYPELESS depth;
    // slot3 (R11G11B10_FLOAT) is the HDR motion color EDPE captures as scene color.
    ID3D11Texture2D* gbuffer[4] = {nullptr, nullptr, nullptr, nullptr};
    ID3D11RenderTargetView* grtv[4] = {nullptr, nullptr, nullptr, nullptr};
    ID3D11Texture2D* sceneDepth = nullptr;
    ID3D11DepthStencilView* sceneDsv = nullptr;
    // sub-native LDR tonemap target: the offscreen R8G8B8A8 RT EDPE recognizes as scene_ldr_source
    // (the game's Pass 52 tonemap output) when the main scene renders sub-native. Without it, reconstruction
    // at a sub-native ratio has no color source and skips ("low-res LDR scene target not observed").
    ID3D11Texture2D* ldrTarget = nullptr;
    ID3D11RenderTargetView* ldrRtv = nullptr;
    ID3D11ShaderResourceView* ldrSrv = nullptr;  // EDPE's Pass 52 reads the tonemapped scene at PS t0
    ID3D11ShaderResourceView* hdrSrv = nullptr;  // scene HDR color (gbuffer slot3), bound at PS t0 by the Pass 52 emulation
    bool sceneMrt = false;  // the main-scene pass is active this frame (bind MRT, then backbuffer)
    double sceneDraws = 1.0;
    double viewmodelDraws = 0.0;
    double instancedDraws = 0.0;
    ID3D11Texture2D* depth = nullptr;
    ID3D11VertexShader* vs = nullptr;
    ID3D11PixelShader* ps = nullptr;
    ID3D11Buffer* ib = nullptr;
    ID3D11DepthStencilState* dss = nullptr;
    ID3D11RasterizerState* rs = nullptr;
    ID3D11SamplerState* samplers[2]{};
    std::vector<ID3D11Buffer*> pool[kKindCount];
    std::vector<UINT> poolSizes[kKindCount];
    std::vector<unsigned char> schedule;  // kind of each Map in the per-frame sequence
    ID3D11Buffer* sceneCb = nullptr;
    std::vector<unsigned char> cbSource;  // generic map fill pattern (non-scene buffers)
    std::vector<float> sceneSource;
    std::vector<float> transposeSource;
    // Replay: captured parsed buffers (scene, 208-byte, 272-4096-byte) in the game's unmap order, and a
    // buffer per captured width to map them into.
    struct Record { UINT width; size_t offset; };
    std::vector<unsigned char> replayData;
    std::vector<Record> replay;
    std::vector<std::pair<UINT, ID3D11Buffer*>> replayBuffers;  // width -> buffer (two per width, alternating)
    std::vector<unsigned char> replayFlip;  // per-pair flip index (0/1), stored at the pair's first entry
    ID3D11Buffer* sceneCbB = nullptr;  // second scene-width buffer, alternating with sceneCb during replay
    std::vector<size_t> replayMain;  // replay: offsets of main-camera records (pass EDPE camera filters)
    size_t nextMain = 0;             // replay: index into replayMain, stepped once per frame
    size_t mainFrames = 0;           // replay: cb1 writes actually fed by a MAIN record (never synthetic)
    unsigned cb1Flip = 0;            // replay: alternates sceneCb/sceneCbB for the per-frame cb1 write
    bool selfTest = false;           // --self-test: bypasses the no-MAIN fail-closed gate so T5 can exercise the self-test's own assertions
};

bool loadReplay(Scene& s, const std::wstring& path) {
    std::FILE* f = nullptr;
    if (_wfopen_s(&f, path.c_str(), L"rb") || !f) return false;
    // _ftelli64: ftell returns 32-bit long, so a >2 GB capture reports a truncated size and the
    // load silently proceeds on a prefix. Cap at 256 MB before resize (also blocks bad_alloc).
    std::fseek(f, 0, SEEK_END);
    const __int64 size = _ftelli64(f);
    std::fseek(f, 0, SEEK_SET);
    constexpr __int64 kMaxReplayBytes = 256ll * 1024 * 1024;
    if (size <= 0 || size > kMaxReplayBytes) {
        std::fwprintf(stderr, L"replay size %lld bytes out of range (1..%lld)\n", size, kMaxReplayBytes);
        std::fclose(f);
        return false;
    }
    s.replayData.resize(static_cast<size_t>(size));
    const size_t got = std::fread(s.replayData.data(), 1, s.replayData.size(), f);
    std::fclose(f);
    if (got != s.replayData.size()) return false;
    // Header check, version gate and the width-bounded record walk live in replay_parse.h (unit-tested).
    std::vector<replay::Record> recs;
    if (!replay::parseRecords(s.replayData.data(), s.replayData.size(), recs)) return false;
    s.replay.reserve(recs.size());
    size_t n5376 = 0;
    for (const replay::Record& r : recs) { s.replay.push_back({static_cast<UINT>(r.width), r.offset}); if (r.width == 5376) ++n5376; }
    // Main-camera records: classification lives in replay::mainPayloadOffsets (unit-tested offline).
    // The +16 offset there is the payload start; reading proj from the record header instead yields
    // sx~0 and rejects every MAIN record, leaving replayMain empty (the original D1 bug).
    s.replayMain = replay::mainPayloadOffsets(s.replayData.data(), recs);
    if (s.replayMain.empty() && !s.selfTest) {
        // Fail closed: a replay with no MAIN camera record cannot latch EDPE's camera. Without
        // this gate doSceneMap silently maps synthetic sceneSource bytes and the run reports a
        // healthy "replay" count while measuring the wrong thing (PARSEFAIL reason=6 every frame).
        // --self-test bypasses this gate so the self-test's own assertions (PARSEFAIL / recon)
        // can be exercised against a synthetic-only replay file (T5: the gate must FAIL, exit 9).
        std::fwprintf(stderr, L"replay has no MAIN camera records (checked %zu 5376-byte records)\n", n5376);
        return false;
    }
    return !s.replay.empty();
}

// Pairs are adjacent by construction (createScene pushes {width, buffer} twice per width).
// The flip side effect is deliberate: each call hands out the other buffer of the pair, so
// consecutive maps of the same width are fresh resources (EDPE's map-target latch semantics).
ID3D11Buffer* nextReplayBufferFor(Scene& s, UINT width) {
    for (size_t i = 0; i < s.replayBuffers.size(); i += 2) {
        if (s.replayBuffers[i].first == width) {
            s.replayFlip[i] ^= 1u;
            return s.replayBuffers[i + s.replayFlip[i]].second;
        }
    }
    return nullptr;
}

// Every createScene failure gets its HRESULT on stderr (createScene's other failure paths do).
bool failHr(const wchar_t* what, HRESULT hr) {
    std::fwprintf(stderr, L"%ls failed 0x%08lx\n", what, static_cast<unsigned long>(hr));
    return false;
}

bool createScene(Scene& s, HWND window, bool sceneMrt) {
    // Highest available feature level (the game's request). Pinning FL11_0 caps the device at
    // SM5.1: EDPE's FSR 3.1.2 backend then fails CreateComputeShader (0x8000000d) and
    // reconstruction never evaluates. Probing the real level makes the backend available, or
    // fails with a clear log line at startup instead of per-frame.
    D3D_FEATURE_LEVEL fl{};
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0,
                                  D3D11_SDK_VERSION, &s.device, &fl, &s.ctx))) {
        std::fwprintf(stderr, L"D3D11CreateDevice failed\n");
        return false;
    }
    std::fwprintf(stderr, L"feature level 0x%04x\n", static_cast<unsigned>(fl));
    IDXGIFactory1* factory = nullptr;
    if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(&factory)))) {
        std::fwprintf(stderr, L"CreateDXGIFactory1 failed\n");
        return false;
    }
    DXGI_SWAP_CHAIN_DESC desc{};
    desc.BufferDesc.Width = 256;
    desc.BufferDesc.Height = 144;  // 16:9 landscape: EDPE's isMainSceneMrtDepth rejects a square G-buffer on a landscape swapchain (see window creation note)
    desc.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    desc.BufferCount = 2;
    desc.OutputWindow = window;
    desc.Windowed = TRUE;
    desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    const HRESULT hr = factory->CreateSwapChain(s.device, &desc, &s.swap);
    factory->Release();
    if (FAILED(hr)) return failHr(L"CreateSwapChain", hr);
    ID3D11Texture2D* back = nullptr;
    const HRESULT gbHr = s.swap->GetBuffer(0, __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&back));
    if (FAILED(gbHr)) return failHr(L"GetBuffer", gbHr);
    const HRESULT rtvHr = s.device->CreateRenderTargetView(back, nullptr, &s.rtv);
    back->Release();
    if (FAILED(rtvHr)) return failHr(L"CreateRenderTargetView(backbuffer)", rtvHr);

    D3D11_TEXTURE2D_DESC dd{};
    dd.Width = 256;
    dd.Height = 144;  // match the 16:9 swapchain
    dd.MipLevels = 1;
    dd.ArraySize = 1;
    dd.Format = DXGI_FORMAT_D24_UNORM_S8_UINT;
    dd.SampleDesc.Count = 1;
    dd.BindFlags = D3D11_BIND_DEPTH_STENCIL;
    const HRESULT depthHr = s.device->CreateTexture2D(&dd, nullptr, &s.depth);
    if (FAILED(depthHr)) return failHr(L"CreateTexture2D(depth)", depthHr);
    const HRESULT dsvHr = s.device->CreateDepthStencilView(s.depth, nullptr, &s.dsv);
    if (FAILED(dsvHr)) return failHr(L"CreateDSV(depth)", dsvHr);
    const HRESULT otherDepthHr = s.device->CreateTexture2D(&dd, nullptr, &s.otherDepth);
    if (FAILED(otherDepthHr)) return failHr(L"CreateTexture2D(otherDepth)", otherDepthHr);
    const HRESULT otherDsvHr = s.device->CreateDepthStencilView(s.otherDepth, nullptr, &s.otherDsv);
    if (FAILED(otherDsvHr)) return failHr(L"CreateDSV(otherDepth)", otherDsvHr);

    // --scene-mrt: the Cobra main-scene G-buffer. EDPE recognizes the main scene by the 4-MRT format
    // sequence (R10G10B10A2 / R8G8B8A8 / R8G8B8A8 / R11G11B10_FLOAT) over an aspect-matched
    // R32G8X24_TYPELESS depth (context_census.cpp isMainSceneMrtDepth). slot3 is the HDR motion color
    // EDPE captures as scene color; the deferred bind back to the backbuffer RTV0 with no DSV is the
    // HDR-slot0 transition that closes the pass. Depth-only views: no shader-visible alias needed.
    // Sub-native (192x108 = 75% of the 256x144 backbuffer): FSR 3.1's motion-vector pass only runs at a
    // sub-native render->output ratio (selectModeByRatio -> Quality). At native size EDPE picks NativeAA
    // and the FSR motion pass silently produces no output, so reconstruction never reaches evaluate.
    if (sceneMrt) {
        D3D11_TEXTURE2D_DESC gd{};
        gd.Width = 192; gd.Height = 108; gd.MipLevels = 1; gd.ArraySize = 1;
        gd.SampleDesc.Count = 1;
        gd.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        const DXGI_FORMAT gFormats[4] = {DXGI_FORMAT_R10G10B10A2_UNORM, DXGI_FORMAT_R8G8B8A8_UNORM,
                                          DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R11G11B10_FLOAT};
        for (int i = 0; i < 4; ++i) {
            gd.Format = gFormats[i];
            const HRESULT gTexHr = s.device->CreateTexture2D(&gd, nullptr, &s.gbuffer[i]);
            if (FAILED(gTexHr)) return failHr(L"CreateTexture2D(gbuffer)", gTexHr);
            const HRESULT gRtvHr = s.device->CreateRenderTargetView(s.gbuffer[i], nullptr, &s.grtv[i]);
            if (FAILED(gRtvHr)) return failHr(L"CreateRTV(gbuffer)", gRtvHr);
        }
        D3D11_TEXTURE2D_DESC sd{};
        sd.Width = 192; sd.Height = 108; sd.MipLevels = 1; sd.ArraySize = 1;
        sd.Format = DXGI_FORMAT_R32G8X24_TYPELESS;
        sd.SampleDesc.Count = 1;
        sd.BindFlags = D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE;
        const HRESULT sceneDepthHr = s.device->CreateTexture2D(&sd, nullptr, &s.sceneDepth);
        if (FAILED(sceneDepthHr)) return failHr(L"CreateTexture2D(sceneDepth)", sceneDepthHr);
        D3D11_DEPTH_STENCIL_VIEW_DESC sdsv{};
        sdsv.Format = DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
        sdsv.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D;
        const HRESULT sceneDsvHr = s.device->CreateDepthStencilView(s.sceneDepth, &sdsv, &s.sceneDsv);
        if (FAILED(sceneDsvHr)) return failHr(L"CreateDSV(sceneDepth)", sceneDsvHr);
        // sub-native LDR tonemap target (R8G8B8A8, same size as the G-buffer): EDPE's isLdrTonemapDraw
        // recognizes it as scene_ldr_source when the main scene renders sub-native (isSubNative).
        D3D11_TEXTURE2D_DESC ld{};
        ld.Width = 192; ld.Height = 108; ld.MipLevels = 1; ld.ArraySize = 1;
        ld.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        ld.SampleDesc.Count = 1;
        ld.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        const HRESULT ldrTexHr = s.device->CreateTexture2D(&ld, nullptr, &s.ldrTarget);
        if (FAILED(ldrTexHr)) return failHr(L"CreateTexture2D(ldrTarget)", ldrTexHr);
        const HRESULT ldrRtvHr = s.device->CreateRenderTargetView(s.ldrTarget, nullptr, &s.ldrRtv);
        if (FAILED(ldrRtvHr)) return failHr(L"CreateRTV(ldrTarget)", ldrRtvHr);
        const HRESULT ldrSrvHr = s.device->CreateShaderResourceView(s.ldrTarget, nullptr, &s.ldrSrv);
        if (FAILED(ldrSrvHr)) return failHr(L"CreateSRV(ldrTarget)", ldrSrvHr);
        // SRV over the G-buffer HDR color (slot3) so the tonemap draw can bind it at PS t1,
        // exactly like Cobra's Pass 52 Tonemapping (t0 = previous LDR, t1 = HDR scene).
        D3D11_SHADER_RESOURCE_VIEW_DESC hsdesc{};
        hsdesc.Format = DXGI_FORMAT_R11G11B10_FLOAT;
        hsdesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        hsdesc.Texture2D.MipLevels = 1;
        const HRESULT hdrSrvHr = s.device->CreateShaderResourceView(s.gbuffer[3], &hsdesc, &s.hdrSrv);
        if (FAILED(hdrSrvHr)) return failHr(L"CreateSRV(hdrColor)", hdrSrvHr);
    }

    // Degenerate triangles: every draw is real to the driver but rasterizes nothing. This keeps
    // submit_ms a CPU metric: EDPE's GPU-side work (motion capture clears, readbacks) costs less
    // here than in the game, so GPU-inclusive numbers at --scene-mrt UNDERESTIMATE the game.
    // submit_ms is a hook-CPU cost measure, not a pacing proxy.
    constexpr char vsSrc[] =
        "cbuffer C : register(b0) { float4 v; };"
        "float4 main(uint id : SV_VertexID) : SV_Position { return float4(v.x * 0, 0, 0.5, 1); }";
    constexpr char psSrc[] = "float4 main() : SV_Target { return float4(1, 0, 1, 1); }";
    ID3DBlob* blob = nullptr;
    if (FAILED(D3DCompile(vsSrc, sizeof(vsSrc) - 1, nullptr, nullptr, nullptr, "main", "vs_5_0", 0, 0,
                          &blob, nullptr))) {
        std::fwprintf(stderr, L"vs compile failed\n");
        return false;
    }
    HRESULT shHr = s.device->CreateVertexShader(blob->GetBufferPointer(), blob->GetBufferSize(), nullptr, &s.vs);
    blob->Release();
    if (FAILED(shHr)) return failHr(L"CreateVertexShader", shHr);
    if (FAILED(D3DCompile(psSrc, sizeof(psSrc) - 1, nullptr, nullptr, nullptr, "main", "ps_5_0", 0, 0,
                          &blob, nullptr))) return failHr(L"ps compile", E_FAIL);
    shHr = s.device->CreatePixelShader(blob->GetBufferPointer(), blob->GetBufferSize(), nullptr, &s.ps);
    blob->Release();
    if (FAILED(shHr)) return failHr(L"CreatePixelShader", shHr);

    const unsigned short indices[6]{0, 1, 2, 0, 1, 2};
    D3D11_BUFFER_DESC ibd{};
    ibd.ByteWidth = sizeof(indices);
    ibd.Usage = D3D11_USAGE_IMMUTABLE;
    ibd.BindFlags = D3D11_BIND_INDEX_BUFFER;
    D3D11_SUBRESOURCE_DATA init{indices, 0, 0};
    if (FAILED(s.device->CreateBuffer(&ibd, &init, &s.ib))) return failHr(L"CreateBuffer(ib)", E_FAIL);

    D3D11_DEPTH_STENCIL_DESC dsd{};
    dsd.DepthEnable = TRUE;
    dsd.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL;
    dsd.DepthFunc = D3D11_COMPARISON_LESS_EQUAL;
    dsd.StencilEnable = TRUE;
    dsd.StencilReadMask = 0xFF;
    dsd.StencilWriteMask = 0xFF;
    dsd.FrontFace = {D3D11_STENCIL_OP_KEEP, D3D11_STENCIL_OP_KEEP, D3D11_STENCIL_OP_REPLACE,
                     D3D11_COMPARISON_ALWAYS};
    dsd.BackFace = dsd.FrontFace;
    if (FAILED(s.device->CreateDepthStencilState(&dsd, &s.dss))) return failHr(L"CreateDepthStencilState", E_FAIL);

    D3D11_RASTERIZER_DESC rd{};
    rd.FillMode = D3D11_FILL_SOLID;
    rd.CullMode = D3D11_CULL_NONE;
    rd.DepthClipEnable = TRUE;
    if (FAILED(s.device->CreateRasterizerState(&rd, &s.rs))) return failHr(L"CreateRasterizerState", E_FAIL);

    for (int i = 0; i < 2; ++i) {
        D3D11_SAMPLER_DESC sd{};
        sd.Filter = i ? D3D11_FILTER_ANISOTROPIC : D3D11_FILTER_MIN_MAG_MIP_LINEAR;
        sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_WRAP;
        sd.MaxAnisotropy = 16;
        sd.MaxLOD = D3D11_FLOAT32_MAX;
        if (FAILED(s.device->CreateSamplerState(&sd, &s.samplers[i]))) return failHr(L"CreateSamplerState", E_FAIL);
    }

    for (int k = 0; k < kKindCount; ++k) {
        if (g_mix[k] <= 0) continue;
        for (size_t i = 0; i < kPerKind; ++i) {
            D3D11_BUFFER_DESC bd{};
            bd.ByteWidth = kKindSizes[k][i % kKindSizes[k].size()];
            bd.Usage = D3D11_USAGE_DYNAMIC;
            bd.BindFlags = k == kVertex ? D3D11_BIND_VERTEX_BUFFER
                         : k == kIndex  ? D3D11_BIND_INDEX_BUFFER
                         : k == kOther  ? D3D11_BIND_SHADER_RESOURCE
                                        : D3D11_BIND_CONSTANT_BUFFER;
            if (k == kOther) {
                bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
                bd.StructureByteStride = 16;
            }
            // The game has one scene constant buffer, mapped many times per frame.
            if (k == kScene && i > 0) break;
            bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
            ID3D11Buffer* b = nullptr;
            if (FAILED(s.device->CreateBuffer(&bd, nullptr, &b))) return failHr(L"CreateBuffer(pool)", E_FAIL);
            s.pool[k].push_back(b);
            s.poolSizes[k].push_back(bd.ByteWidth);
        }
    }
    // A repeating sequence of kinds in proportion to the weights (largest-remainder interleave).
    {
        double sum = 0;
        for (double w : g_mix) sum += w;
        double acc[kKindCount]{};
        for (int n = 0; n < 4096; ++n) {
            int best = -1;
            for (int k = 0; k < kKindCount; ++k) {
                if (g_mix[k] <= 0) continue;
                acc[k] += g_mix[k] / sum;
                if (best < 0 || acc[k] > acc[best]) best = k;
            }
            acc[best] -= 1.0;
            s.schedule.push_back(static_cast<unsigned char>(best));
        }
    }
    {
        D3D11_BUFFER_DESC cbd{};
        cbd.ByteWidth = kSceneCbBytes;
        cbd.Usage = D3D11_USAGE_DYNAMIC;
        cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        cbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        if (FAILED(s.device->CreateBuffer(&cbd, nullptr, &s.sceneCb))) return failHr(L"CreateBuffer(sceneCb)", E_FAIL);
        if (FAILED(s.device->CreateBuffer(&cbd, nullptr, &s.sceneCbB))) return failHr(L"CreateBuffer(sceneCbB)", E_FAIL);
    }
    if (!s.pool[kScene].empty()) {
        // The pool's kScene buffer is replaced by the dedicated sceneCb: the game has one scene
        // constant buffer, so every kScene map (and doSceneMap) must hit the same resource.
        s.pool[kScene][0]->Release();
        s.pool[kScene][0] = s.sceneCb;
    }
    s.cbSource.assign(8192, 0);
    for (size_t i = 0; i < s.cbSource.size(); ++i) s.cbSource[i] = static_cast<unsigned char>(i * 31u);
    // Scene constant buffer content with the camera fields EDPE's scene tests look at (same values as
    // the repo's proxy_smoke test), so maps of it take the full scene path as in the game.
    s.sceneSource.assign(kSceneCbBytes / sizeof(float), 0.0f);
    s.sceneSource[795] = 0.025f;
    s.sceneSource[1094] = 0.025f;
    s.sceneSource[1080] = 1.25f;
    s.sceneSource[932] = s.sceneSource[937] = s.sceneSource[942] = 1.0f;
    // 208-byte content that passes EDPE's transposed-projection precheck (words 24-26 zero, word 27 a
    // depth term in 0.01-0.25). In the game about 87% of 208-byte maps pass, so buffer 7 of 8 keeps
    // the plain pattern and is rejected.
    s.transposeSource.assign(208 / sizeof(float), 0.0f);
    for (size_t w = 0; w < s.transposeSource.size(); ++w) s.transposeSource[w] = 0.5f;
    s.transposeSource[24] = s.transposeSource[25] = s.transposeSource[26] = 0.0f;
    s.transposeSource[27] = 0.1f;
    // Replay buffers: two dynamic constant buffers per captured width (the scene width uses the scene buffer).
    for (const auto& r : s.replay) {
        bool have = r.width == kSceneCbBytes;
        for (size_t i = 0; i < s.replayBuffers.size() && !have; i += 2) have = s.replayBuffers[i].first == r.width;
        if (have) continue;
        for (int n = 0; n < 2; ++n) {
            D3D11_BUFFER_DESC bd{};
            bd.ByteWidth = r.width;
            bd.Usage = D3D11_USAGE_DYNAMIC;
            bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
            bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
            ID3D11Buffer* b = nullptr;
            if (FAILED(s.device->CreateBuffer(&bd, nullptr, &b))) return failHr(L"CreateBuffer(replay)", E_FAIL);
            s.replayBuffers.push_back({r.width, b});
            s.replayFlip.push_back(0);
        }
    }
    return true;
}

void bindPipeline(Scene& s) {
    // Viewport stays 256x144 (backbuffer size) even during the emulated 192x108 G-buffer pass.
    // Drivers clip fine; EDPE's scene-size detection keys off RT sizes, not the viewport.
    // Matching Cobra's 192x108 here was considered and rejected: every anchor measured so far
    // (Backend=0/3/4 baselines) was taken at this viewport, changing it invalidates them all.
    D3D11_VIEWPORT vp{0, 0, 256, 144, 0, 1};
    s.ctx->RSSetViewports(1, &vp);
    s.ctx->RSSetState(s.rs);
    s.ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    s.ctx->IASetIndexBuffer(s.ib, DXGI_FORMAT_R16_UINT, 0);
    s.ctx->IASetInputLayout(nullptr);
    s.ctx->VSSetShader(s.vs, nullptr, 0);
    s.ctx->PSSetShader(s.ps, nullptr, 0);
    s.ctx->OMSetDepthStencilState(s.dss, 0);
    s.ctx->OMSetRenderTargets(1, &s.rtv, s.dsv);
}

enum class Phase { Mixed, Draw, Map, Sampler, Rt };

const char* phaseName(Phase p) {
    switch (p) {
    case Phase::Mixed: return "mixed";
    case Phase::Draw: return "draw";
    case Phase::Map: return "map";
    case Phase::Sampler: return "sampler";
    case Phase::Rt: return "rt";
    }
    return "?";
}

struct Counts {
    int draws = 0, maps = 0, samplers = 0, rts = 0;
};

Counts countsFor(Phase p, const Options& o) {
    switch (p) {
    case Phase::Mixed: return {o.draws, o.maps, o.samplers, o.rts};
    case Phase::Draw: return {o.draws, 0, 0, 0};
    case Phase::Map: return {0, o.maps, 0, 0};
    case Phase::Sampler: return {0, 0, o.samplers, 0};
    case Phase::Rt: return {0, 0, 0, o.rts};
    }
    return {};
}

struct Cursor {
    double instancedAcc = 0.0;
    double sceneAcc = 0.0;
    double viewmodelAcc = 0.0;
    size_t replay = 0;
    size_t step = 0;
    size_t next[kKindCount]{};
    unsigned sampler = 0;
};

inline void doMap(Scene& s, Cursor& c) {
    const int k = s.schedule[c.step];
    c.step = (c.step + 1) % s.schedule.size();
    // Replay: every map in replay mode writes a captured record. Records whose width matches the
    // scene CB (kSceneCbBytes, 5376) are auxiliary camera writes (station/hud/minimap sub-views):
    // skip them entirely. doSceneMap (runPhase) already wrote this frame's MAIN camera into the
    // latched scene buffer inside the G-buffer pass. Re-mapping that target with an auxiliary
    // record's bytes overwrites the staged main camera before evaluation (PARSEFAIL reason=6), and
    // EDPE's map-target latch would move to the auxiliary buffer anyway. The game never writes aux
    // cameras into the main cb1, so skipping them is faithful and keeps the latched camera intact.
    // A 5360-byte scene record (Elite 4.5 layout) is NOT skipped here: it streams through into its
    // own width-matched buffer. MAIN scene records are classified by projection, not width, so a
    // 5360 MAIN never reaches this skip path as an aux.
    if (!s.replay.empty()) {
        const Scene::Record& r = s.replay[c.replay];
        c.replay = (c.replay + 1) % s.replay.size();
        if (r.width == kSceneCbBytes) return;  // auxiliary camera: skip
        ID3D11Buffer* rb = nextReplayBufferFor(s, r.width);
        if (!rb) return;
        D3D11_MAPPED_SUBRESOURCE rm{};
        if (FAILED(s.ctx->Map(rb, 0, D3D11_MAP_WRITE_DISCARD, 0, &rm))) return;
        // Defence against future parser drift: the buffer was created with ByteWidth == record
        // width, so the copy is exact. Re-check here so a changed parser fails loudly, not wetly.
        D3D11_BUFFER_DESC rbDesc{};
        rb->GetDesc(&rbDesc);
        if (r.width > rbDesc.ByteWidth) {
            std::fwprintf(stderr, L"replay record width %u exceeds buffer %u\n", r.width, rbDesc.ByteWidth);
            s.ctx->Unmap(rb, 0);
            return;
        }
        std::memcpy(rm.pData, s.replayData.data() + r.offset + replay::kRecordHeaderSize, r.width);
        _mm_mfence();
        s.ctx->Unmap(rb, 0);
        return;
    }
    const size_t i = c.next[k];
    c.next[k] = (i + 1) % s.pool[k].size();
    ID3D11Buffer* b = s.pool[k][i];
    D3D11_MAPPED_SUBRESOURCE m{};
    // The game maps every buffer kind with WRITE_DISCARD (the census shows no NO_OVERWRITE maps).
    if (FAILED(s.ctx->Map(b, 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) return;
    const void* src = s.cbSource.data();
    UINT bytes = s.poolSizes[k][i];
    if (k == kScene) {
        src = s.sceneSource.data();
    } else if (k == kCb208 && bytes == 208 && i != 7) {
        src = s.transposeSource.data();
    } else if (k == kVertex || k == kIndex || k == kOther) {
        bytes = kStreamWrite;
    }
    std::memcpy(m.pData, src, bytes);
    // Drain the write-combined stores before Unmap. Without this, the first locked instruction inside Unmap
    // (EDPE's or the driver's) stalls for the drain and the stall is billed to whoever runs it first. In the
    // game the drain has finished by the time Unmap is called (the driver's Unmap share does not change when
    // EDPE's own locked operations are removed), so the benchmark drains here, on the application side.
    _mm_mfence();
    s.ctx->Unmap(b, 0);
    if (k == kScene) s.ctx->VSSetConstantBuffers(1, 1, &b);
}

inline void doSampler(Scene& s, Cursor& c) {
    c.sampler ^= 1u;
    s.ctx->PSSetSamplers(c.sampler, 1, &s.samplers[c.sampler]);
}

// Render-target switches alternate between the scene depth buffer and the other one, so that --scene-draws of
// the draw blocks between switches are drawn against the scene depth (largest-remainder interleave).
inline void doRt(Scene& s, Cursor& c) {
    c.sceneAcc += s.sceneDraws;
    const bool scene = c.sceneAcc >= 1.0;
    if (scene) c.sceneAcc -= 1.0;
    s.ctx->OMSetRenderTargets(1, &s.rtv, scene ? s.dsv : s.otherDsv);
    if (s.viewmodelDraws > 0.0) {
        c.viewmodelAcc += s.viewmodelDraws;
        const bool viewmodel = c.viewmodelAcc >= 1.0;
        if (viewmodel) c.viewmodelAcc -= 1.0;
        s.ctx->OMSetDepthStencilState(s.dss, viewmodel ? 0x10u : 0u);
    }
}

inline void doDraw(Scene& s, Cursor& c, int i) {
    // --instanced-draws of the draws use two instances (EDPE's capture check leaves them at the size gate, as it
    // does the game's instanced draws). Of the rest, about one in eight is DrawIndexedInstanced with one instance.
    if (s.instancedDraws > 0.0) {
        c.instancedAcc += s.instancedDraws;
        if (c.instancedAcc >= 1.0) {
            c.instancedAcc -= 1.0;
            s.ctx->DrawIndexedInstanced(3, 2, 0, 0, 0);
            return;
        }
    }
    if ((i & 7) == 7) s.ctx->DrawIndexedInstanced(3, 1, 0, 0, 0);
    else s.ctx->DrawIndexed(3, (i & 1) * 3, 0);
}

inline void doSceneMap(Scene& s) {
    // Replay: map the next captured MAIN scene record, in capture order, one per frame. EDPE's
    // camera staging only accepts records that pass its main-camera filters; the capture is a game
    // station frame, so its record latches and reconstruction runs. The MAIN records come from
    // replay::mainPayloadOffsets (projection-classified, not width-fixed).
    ID3D11Buffer* buf = s.sceneCb;
    const float* src = s.sceneSource.data();
    UINT bytes = kSceneCbBytes;
    if (!s.replayMain.empty()) {
        // Replay scene record: the game writes this buffer once per frame, with the main render
        // camera. Step through the capture's MAIN records (near-plane anchor, not a fixed width):
        // each frame shows a new pose so EDPE's delta filter accepts it. Auxiliary sub-view records
        // (station/hud/minimap projections) never enter replayMain; EDPE rejects them by aspect.
        // Alternate the two scene buffers so each frame's cb1 is a fresh resource: EDPE latches
        // scene_map_target on the first Map and ignores later Maps of other scene-CB buffers, so
        // the buffer EDPE parses must be the one that holds this frame's main camera.
        // The record width is authoritative: on Elite 4.5.0.0 the scene CB is 5360 or 5376 bytes,
        // so copying a fixed kSceneCbBytes would overrun a 5360-byte record's buffer.
        size_t off = s.replayMain[s.nextMain];
        s.nextMain = (s.nextMain + 1) % s.replayMain.size();
        src = reinterpret_cast<const float*>(s.replayData.data() + off);
        // off points at the payload (record header start + 16). Recover the record width from its
        // header: header is at off - kRecordHeaderSize, width u32 at header + 8.
        uint32_t rw;
        std::memcpy(&rw, s.replayData.data() + (off - replay::kRecordHeaderSize) + 8, sizeof rw);
        bytes = std::min<UINT>(rw, kSceneCbBytes);
        ++s.mainFrames;  // this frame's cb1 was fed by a captured MAIN record (not synthetic)
        buf = s.cb1Flip ? s.sceneCbB : s.sceneCb;
        s.cb1Flip ^= 1u;
    } else {
        // Non-replay: map the pool's kScene buffer so EDPE latches scene_map_target on it and
        // parses its synthetic content (sceneSource), matching the game's cb1 pattern. With
        // --mix cb5376=0 the pool is empty (creation skipped at g_mix<=0): fall back to sceneCb.
        buf = s.pool[kScene].empty() ? s.sceneCb : s.pool[kScene][0];
    }
    D3D11_MAPPED_SUBRESOURCE m{};
    // Map failure: early-return, same shape as doMap.
    if (FAILED(s.ctx->Map(buf, 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) return;
    std::memcpy(m.pData, src, bytes);
    _mm_mfence();
    s.ctx->Unmap(buf, 0);
    s.ctx->VSSetConstantBuffers(1, 1, &buf);
}

// Submits one frame's calls. The work items are spread evenly through the draws, as in the game.
// When the frame has Map/Unmap work and --scene-mrt is off, the first pair is the scene constant
// buffer. With --scene-mrt in replay, runPhase already wrote cb1 inside the G-buffer pass; that
// map counts against this frame's budget via mapsSpent and submitFrame does not repeat it.
// mapsSpent: maps already issued this frame outside the timed body (runPhase's replay cb1).
// Single owner: runPhase counts and passes it in; submitFrame never resets frame state behind
// runPhase's back.
void submitFrame(Scene& s, Counts n, Cursor& c, int mapsSpent) {
    if (n.maps > 0 && !(s.sceneMrt && !s.replayMain.empty())) {
        doSceneMap(s);
        --n.maps;
    }
    // Maps already issued this frame outside the timed body (runPhase's replay cb1) are
    // consumed budget in BOTH branches. In the scene-mrt+replay mix the guard above skips
    // doSceneMap, so subtract them before the draw loop too: accMap must spread only the
    // remaining budget, or the frame issues mapsSpent maps over budget. Clamped at 0.
    n.maps = (std::max)(0, n.maps - (std::max)(0, mapsSpent));
    if (n.draws == 0) {
        // The n.maps > 0 && !(sceneMrt&&replayMain) branch above already ran doSceneMap and did
        // --n.maps, and mapsSpent was subtracted from n.maps before this loop, so n.maps here is
        // the remaining budget for regular doMap calls. The loop starts at 0: subtracting mapsSpent
        // again (issued = mapsSpent) would skip mapsSpent maps of the remaining budget.
        for (int i = 0; i < n.maps; ++i) doMap(s, c);
        for (int i = 0; i < n.samplers; ++i) doSampler(s, c);
        for (int i = 0; i < n.rts; ++i) doRt(s, c);
        return;
    }
    // Integer accumulators place maps/samplers/rts between draws without division in the loop. n.draws > 0 here
    // (guarded above), so none of the while loops below can run forever.
    int accMap = 0, accSampler = 0, accRt = 0;
    for (int i = 0; i < n.draws; ++i) {
        accRt += n.rts;
        while (accRt >= n.draws) {
            accRt -= n.draws;
            doRt(s, c);
        }
        accMap += n.maps;
        while (accMap >= n.draws) {
            accMap -= n.draws;
            doMap(s, c);
        }
        accSampler += n.samplers;
        while (accSampler >= n.draws) {
            accSampler -= n.draws;
            doSampler(s, c);
        }
        doDraw(s, c, i);
    }
}

struct PhaseResult {
    Stats submitMs;
    Stats presentMs;
    Counts counts;
};

// Approximate the FG overlay teardown: create a transparent, disabled child window over the main
// window exactly as FgRuntime::handleWindowMessage does (WS_EX_TRANSPARENT|WS_EX_NOPARENTNOTIFY|
// WS_EX_NOACTIVATE, WS_CHILD|WS_VISIBLE|WS_DISABLED), then DestroyWindow it after a few frames.
// This is the window change that makes DWM re-evaluate the present path at FG teardown. It does not
// run a real upscaler, so it reproduces the window/DWM half of the judder but not the FG GPU work;
// a game capture stays the definitive present-mode measurement.
HWND fgOverlayCreate(HWND parent) {
    // Register the class once. On ERROR_CLASS_ALREADY_EXISTS (a prior call in this process),
    // RegisterClassExW returns 0 but the class is registered - just pass the class name string
    // to CreateWindowExW and it resolves. Never use a fake atom: reinterpret_cast<LPCWSTR>(1)
    // is not a valid atom (atom 0 is invalid, and a low non-zero value points at unmapped memory
    // when the shell treats it as a string pointer).
    static bool classRegistered = false;
    if (!classRegistered) {
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.style = CS_OWNDC;
        wc.lpfnWndProc = DefWindowProcW;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = L"EDPE_FgChildOverlayClass";
        if (RegisterClassExW(&wc)) {
            classRegistered = true;
        } else if (GetLastError() == ERROR_CLASS_ALREADY_EXISTS) {
            classRegistered = true;  // already registered by a prior call in this process
        } else {
            std::fwprintf(stderr, L"RegisterClassExW(fgOverlay) failed 0x%08lx\n",
                         static_cast<unsigned long>(GetLastError()));
            return nullptr;
        }
    }
    RECT rc{};
    GetClientRect(parent, &rc);
    const int w = (std::max)(1L, rc.right - rc.left);
    const int h = (std::max)(1L, rc.bottom - rc.top);
    HWND child = CreateWindowExW(
        WS_EX_TRANSPARENT | WS_EX_NOPARENTNOTIFY | WS_EX_NOACTIVATE,
        L"EDPE_FgChildOverlayClass", L"EDPE_FgOverlay",
        WS_CHILD | WS_VISIBLE | WS_DISABLED,
        0, 0, w, h, parent, nullptr, GetModuleHandleW(nullptr), nullptr);
    if (child) SetWindowPos(child, HWND_TOP, 0, 0, w, h, SWP_NOACTIVATE | SWP_SHOWWINDOW);
    return child;
}

PhaseResult runPhase(Scene& s, Phase p, const Options& o, Cursor& c) {
    const Counts n = countsFor(p, o);
    std::vector<double> submit, present;
    submit.reserve(o.frames);
    present.reserve(o.frames);
    const double toMs = 1000.0 / qpcFreq();
    const float clear[4]{0, 0, 0, 1};
    HWND overlay = nullptr;
    int overlayAge = 0;
    HWND parent = nullptr;
    if (s.swap) {
        DXGI_SWAP_CHAIN_DESC d{};
        s.swap->GetDesc(&d);
        parent = d.OutputWindow;
    }
    // Real FG teardown cycle: arm the EDPE FG runtime on this swapchain, let it run fgPresentFrames
    // (proxy presenter init + generated presents), then tear it down. Reproduces the second-swapchain-on-
    // same-HWND contention that drops Independent Flip. No-op when the export is absent (older builds).
    const bool fgOn = s.testFgPresent != nullptr && o.fgPresentFrames > 0;
    int fgAge = -1;
    int mapsSpent = 0;  // maps issued this frame outside the timed body (replay cb1)
    for (int f = 0; f < o.warmup + o.frames; ++f) {
        // FG teardown stub: every fgCycleFrames frames, live for a few frames then destroy.
        if (o.fgCycleFrames > 0 && parent) {
            if (!overlay && f % o.fgCycleFrames == 0) {
                overlay = fgOverlayCreate(parent);
                overlayAge = 0;
            } else if (overlay && ++overlayAge >= 5) {
                DestroyWindow(overlay);
                overlay = nullptr;
            }
        }
        if (fgOn) {
            // Arm at the start of each cycle; Present below runs the real proxy init on this HWND.
            // Caveat: the proxy presenter's pacing under --fg-present can differ from the game's
            // DXGI loop (no game frame-time pressure here); fg-cycle numbers are indicative only.
            if (f % o.fgPresentFrames == 0) { s.testFgPresent(s.swap, 1); fgAge = 0; }
            else if (fgAge >= 0 && ++fgAge >= o.fgPresentFrames - 5) { s.testFgPresent(s.swap, 0); fgAge = -1; }
        }
        // --scene-mrt: emulate Cobra's main-scene pass at the top of every frame so EDPE observes
        // scene color/depth and reconstruction runs game-free: bind the 4-MRT G-buffer over the
        // scene depth, write cb1 (the game's per-frame camera update happens inside this pass),
        // draw, then bind back to the backbuffer RTV0 (the HDR-slot0 transition that closes the
        // pass; keep the DSV bound so the next frame's 4-MRT bind is legal). One bind pair per
        // frame keeps the measured submit body's call counts intact. In replay, cb1's map+bind
        // must sit between the 4-MRT bind and the backbuffer rebind: EDPE closes main-camera
        // intake at the HDR-slot0 transition (main_gbuffer_already_finished), so a cb1 written
        // after it never latches (context_census.cpp:8768).
        if (s.sceneMrt) {
            // Bind the shader pipeline BEFORE the emulated passes. bindPipeline() below resets RTs to
            // the backbuffer+native dsv; if it ran after the G-buffer bind it would clobber sceneDsv,
            // EDPE's only depth observation (onSceneDepth), so the motion pass bails "no scene depth"
            // forever. The frame's mixed/draw/map phases still get their pipeline from bindPipeline at
            // the bottom of the loop.
            bindPipeline(s);
            s.ctx->OMSetRenderTargets(4, s.grtv, s.sceneDsv);
            if (!s.replayMain.empty()) { doSceneMap(s); mapsSpent++; }  // replay: cb1 inside the G-buffer pass
            s.ctx->ClearRenderTargetView(s.grtv[3], clear);
            s.ctx->DrawIndexed(3, 0, 0);
            // Pass 52 Tonemapping: bind the offscreen R8G8B8A8 target with NO DSV (EDPE's
            // isLdrTonemapDraw requires curRtv at scene size, LDR format, curDsv == nullptr) and
            // the HDR scene at PS t0. EDPE records it as scene_ldr_source; this is the color
            // source reconstruction needs at a sub-native ratio. Without it the path skips every frame.
            if (!s.replayMain.empty()) {
                s.ctx->OMSetRenderTargets(1, &s.ldrRtv, nullptr);
                ID3D11ShaderResourceView* tonemapSrvs[2] = { s.hdrSrv, nullptr };
                s.ctx->PSSetShaderResources(0, 2, tonemapSrvs);
                s.ctx->DrawIndexed(3, 0, 0);
                // Pass 53 blit: scene_ldr_source (PS t0) -> backbuffer, no DSV. EDPE intercepts
                // exactly this draw to evaluate reconstruction before Pass 54 UI
                // (context_census.cpp:5342); the interception needs the HDR color unbound
                // (!motion_color_bound) and scene_ldr_source current for this frame. Bind the LDR
                // tonemap output SRV at PS t0 so EDPE's slot scan matches scene_ldr_source; leaving
                // the HDR SRV at t0 makes matchedLdrSlot stay -1 and the interception never fires.
                s.ctx->OMSetRenderTargets(1, &s.rtv, nullptr);
                ID3D11ShaderResourceView* blitSrvs[2] = { s.ldrSrv, nullptr };
                s.ctx->PSSetShaderResources(0, 2, blitSrvs);
                s.ctx->DrawIndexed(3, 0, 0);
            }
            // The HDR-slot0 rebind is the transition that closes EDPE's main-camera intake
            // (main_gbuffer_already_finished, context_census.cpp:8768). Bind it before submitFrame
            // so the frame's auxiliary cb1 maps (doMap) arrive after intake closes, exactly as in
            // the game, and cannot overwrite EDPE's staged main camera. In replay the backbuffer
            // stays bound for the rest of the frame; EDPE's HUD/LDR classification does not gate
            // reconstruction there.
            if (!s.replayMain.empty()) s.ctx->OMSetRenderTargets(1, &s.rtv, s.dsv);
        } else {
            // No G-buffer pass: keep the backbuffer bound so EDPE's HDR-slot0 is current.
            s.ctx->OMSetRenderTargets(1, &s.rtv, s.dsv);
        }
        s.ctx->ClearRenderTargetView(s.rtv, clear);
        s.ctx->ClearDepthStencilView(s.dsv, D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, 1.0f, 0);
        bindPipeline(s);
        const int spent = mapsSpent;  // cb1 maps already issued above, outside the timed body
        mapsSpent = 0;
        const long long t0 = qpcNow();
        submitFrame(s, n, c, spent);
        const long long t1 = qpcNow();
        // Device-lost must fail the run: numbers from a dead device are garbage, not data.
        const HRESULT presentHr = s.swap->Present(0, 0);
        if (FAILED(presentHr) &&
            (presentHr == DXGI_ERROR_DEVICE_REMOVED || presentHr == DXGI_ERROR_DEVICE_RESET ||
             presentHr == DXGI_ERROR_INVALID_CALL)) {
            std::fwprintf(stderr, L"Present failed 0x%08lx (device lost) at frame %d\n",
                         static_cast<unsigned long>(presentHr), f);
            std::fflush(stderr);
            TerminateProcess(GetCurrentProcess(), 10);
        }
        const long long t2 = qpcNow();
        if (f >= o.warmup) {
            submit.push_back((t1 - t0) * toMs);
            present.push_back((t2 - t1) * toMs);
        }
        if (o.sleepMs > 0) Sleep(o.sleepMs);
        if (o.heartbeatFrames > 0 && f % o.heartbeatFrames == 0) {
            const double pms = (t2 - t1) * toMs;
            const int fg = (fgAge >= 0) ? 1 : 0;
            std::printf("frame %d fg=%d present_ms=%.4f\n", f, fg, pms);
            std::fflush(stdout);
        }
        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }
    if (overlay) DestroyWindow(overlay);
    if (fgOn && fgAge >= 0) s.testFgPresent(s.swap, 0);
    return {summarize(submit), summarize(present), n};
}

std::vector<Phase> parsePhases(const std::wstring& list) {
    std::vector<Phase> out;
    size_t pos = 0;
    while (pos <= list.size()) {
        const size_t comma = list.find(L',', pos);
        const std::wstring item = list.substr(pos, comma == std::wstring::npos ? std::wstring::npos : comma - pos);
        if (item == L"mixed") out.push_back(Phase::Mixed);
        else if (item == L"draw") out.push_back(Phase::Draw);
        else if (item == L"map") out.push_back(Phase::Map);
        else if (item == L"sampler") out.push_back(Phase::Sampler);
        else if (item == L"rt") out.push_back(Phase::Rt);
        if (comma == std::wstring::npos) break;
        pos = comma + 1;
    }
    return out;
}

// Per-call time in ns for the call type that dominates the phase. For a single-type phase this
// is the whole submission divided by the call count (a Map/Unmap pair counts as one call).
double perCallNs(Phase p, const PhaseResult& r) {
    const double ms = r.submitMs.median;
    switch (p) {
    case Phase::Draw: return r.counts.draws ? ms * 1e6 / r.counts.draws : 0;
    case Phase::Map: return r.counts.maps ? ms * 1e6 / r.counts.maps : 0;
    case Phase::Sampler: return r.counts.samplers ? ms * 1e6 / r.counts.samplers : 0;
    case Phase::Rt: return r.counts.rts ? ms * 1e6 / r.counts.rts : 0;
    default: return 0;
    }
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
    // Error strategy: leak-and-exit. createScene and friends return false on the first failure
    // and the process exits; partial D3D resources are never unwound (the exit is the cleanup).
    Options o;
    if (!parseArgs(argc, argv, o)) {
        std::fwprintf(stderr,
            L"usage: hookbench [--frames N] [--warmup N] [--draws N] [--maps N] [--samplers N] [--rts N]\n"
            L"                 [--jitter 0|1] [--phases mixed,draw,map,sampler,rt] [--label S] [--out file]\n"
            L"                 [--mix cbSmall=N,cb192_208=N,cbMid=N,cbLarge=N,vertex=N,index=N,otherBuffer=N,cb5376=N]\n"
            L"                 [--replay edpe-scenecb-*.bin] [--draw-hooks 0|1] [--scene-draws F] [--viewmodel-draws F]\n"
            L"                 [--scene-mrt 0|1] [--require-edpe 0|1] [--bridge 0|1] [--instanced-draws F] [--preset day|night] [--fg-cycle N] [--fg-present N] [--version]\n"
            L"exit codes: 2 usage, 5 --jitter export missing, 6 --require-edpe gate, 7 --draw-hooks export missing,\n"
            L"            8 --bridge on a non-DRED-injected dxgi.dll (run the local apply_dred_hook.py first), 9 self-test fail,\n"
            L"            10 device lost, 11 JSON truncated, 12 --out unopenable. First failure wins, load-site order.\n");
        return 2;
    }
    if (o.showVersion) {
        std::wprintf(L"hookbench %ls\n", exeFileVersionString().empty() ? exeVersion().c_str() : exeFileVersionString().c_str());
        return 0;
    }
    SetPriorityClass(GetCurrentProcess(), HIGH_PRIORITY_CLASS);
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
    timeBeginPeriod(1);

    WNDCLASSW wc{};
    wc.lpfnWndProc = wndProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"EDPE_HOOKBENCH";
    RegisterClassW(&wc);
    // 16:9 client area (256x144): EDPE's isMainSceneMrtDepth rejects a square G-buffer when the
    // swapchain is landscape (outW>outH && depth square -> false), so the captured 16:9 main
    // camera could never latch in replay. A landscape swapchain makes the square-vs-aspect gate pass.
    const HWND window = CreateWindowExW(0, wc.lpszClassName, L"EDPE hookbench", WS_OVERLAPPEDWINDOW,
                                        40, 40, 272, 185, nullptr, nullptr, wc.hInstance, nullptr);
    if (!window) return 3;
    ShowWindow(window, SW_SHOWNOACTIVATE);

    Scene s;
    if (o.selfTest) {
        // P0 self-test: force the replay+MRT+draw-hooks config and a frame count past EDPE's
        // multi-frame scene-observation warmup. Must run BEFORE createScene so the G-buffer and
        // scene depth are actually created (createScene reads o.sceneMrt to build them).
        o.frames = 30; o.warmup = 5; o.phases = L"mixed";
        o.sceneMrt = true; o.drawHooks = true; o.jitter = false;
        if (o.preset == L"none") applyPreset(L"day", o);  // realistic call mix for the gate
    }
    if (!o.replay.empty()) {
        s.selfTest = o.selfTest;  // must be set before loadReplay so the no-MAIN gate can be bypassed for T5
        if (!loadReplay(s, o.replay)) {
            std::fwprintf(stderr, L"cannot read replay file %ls\n", o.replay.c_str());
            return 6;
        }
    }
    s.sceneDraws = o.sceneDraws;
    s.viewmodelDraws = o.viewmodelDraws;
    s.instancedDraws = o.instancedDraws;
    s.sceneMrt = o.sceneMrt;
    if (!createScene(s, window, o.sceneMrt)) return 4;

    // Which dxgi.dll is loaded, and whether EDPE replaced the context's vtable entries.
    const HMODULE dxgi = GetModuleHandleW(L"dxgi.dll");
    wchar_t dxgiPath[MAX_PATH]{};
    if (dxgi) GetModuleFileNameW(dxgi, dxgiPath, MAX_PATH);
    const bool proxy = dxgi && GetProcAddress(dxgi, "EDPE_ObservedPresentCount") != nullptr;
    // Fail loud, never measure silently unhooked: a missing run-dir dxgi.dll falls back to
    // SYSTEM32 cleanly (0.86 ms native) and that number has already polluted one A/B block
    // (predictions.md discriminator 3 process notes). --require-edpe makes it fatal.
    if (o.requireEdpe && !proxy) {
        // %ls for the wide dxgiPath: %s with a wchar_t* prints the pointer as a narrow string
        // (or aborts under some CRT configs). Print the actual path so the failure names what
        // was loaded, not just 'unexpected'.
        std::fwprintf(stderr, L"EDPE not loaded: dxgi=%ls (run-dir dxgi.dll missing or not the EDPE proxy)\n",
                     dxgiPath[0] ? dxgiPath : L"no dxgi.dll resolved");
        return 6;
    }
    // Second gate condition: the loaded proxy must sit next to this exe (GetModuleFileNameW, not
    // argv[0] - launch-style independent). A foreign EDPE proxy exporting the same name from another
    // dir passes the export check alone and produces unattributable numbers. Mismatch reuses exit 6
    // (same gate class). Manual-only by construction: run.ps1 stages exe and build DLLs in one dir.
    if (o.requireEdpe && proxy && dxgiPath[0]) {
        wchar_t exeDir[MAX_PATH]{};
        if (GetModuleFileNameW(nullptr, exeDir, MAX_PATH) != 0) {
            wchar_t dxgiDir[MAX_PATH]{};
            wcscpy_s(dxgiDir, MAX_PATH, dxgiPath);  // keep dxgiPath intact for the jsonl "dxgi" field
            wchar_t* s1 = wcsrchr(exeDir, L'\\'); if (s1) *s1 = 0;
            wchar_t* s2 = wcsrchr(dxgiDir, L'\\'); if (s2) *s2 = 0;
            if (_wcsicmp(exeDir, dxgiDir) != 0) {
                std::fwprintf(stderr, L"--require-edpe: loaded dxgi %ls is not next to exe %ls\n", dxgiPath, exeDir);
                return 6;
            }
        }
    }
    if (o.fgPresentFrames > 0) {
        s.testFgPresent = reinterpret_cast<BOOL(WINAPI*)(IDXGISwapChain*, int)>(
            GetProcAddress(dxgi, "EDPE_TestFgPresent"));
        if (!s.testFgPresent) {
            std::fwprintf(stderr, L"--fg-present ignored: EDPE_TestFgPresent not exported by this dxgi.dll\n");
        }
    }
    if (proxy && o.jitter) {
        using SetOverride = void(WINAPI*)(BOOL);
        if (auto set = reinterpret_cast<SetOverride>(GetProcAddress(dxgi, "EDPE_SetJitterTestOverride"))) {
            set(TRUE);
        } else {
            std::fwprintf(stderr, L"EDPE_SetJitterTestOverride missing\n");
            return 5;
        }
    }

    // A few frames first so hooks that install on Present are in place before the check.
    Cursor cursor;
    {
        Options pre = o;
        pre.frames = 1;
        pre.warmup = 30;
        runPhase(s, Phase::Mixed, pre, cursor);
    }
    // Tier 2: EDPE installs its draw hooks only after recognising Elite's scene passes. The test export installs
    // them directly; they stay while reconstruction is active (run with an upscaler backend in edpe.ini).
    bool drawHooksOn = false;
    bool sceneDepthSet = false;
    if (proxy && o.drawHooks) {
        using BeginDrawHooks = BOOL(WINAPI*)();
        if (auto begin = reinterpret_cast<BeginDrawHooks>(GetProcAddress(dxgi, "EDPE_BeginDrawHooksForTest"))) {
            drawHooksOn = begin() != FALSE;
            // Point EDPE at the benchmark's depth buffer as the scene depth, so each draw runs the weapon-motion
            // capture checks (the part the draw fast path skips). Optional: older builds do not have it.
            using SetSceneDepth = void(WINAPI*)(ID3D11Texture2D*);
            if (auto setDepth = reinterpret_cast<SetSceneDepth>(GetProcAddress(dxgi, "EDPE_SetSceneDepthForTest"))) {
                setDepth(s.depth);
                sceneDepthSet = true;
            }
            Options pre = o;
            pre.frames = 1;
            pre.warmup = 30;
            runPhase(s, Phase::Mixed, pre, cursor);
        } else {
            std::fwprintf(stderr, L"EDPE_BeginDrawHooksForTest missing (build too old for --draw-hooks)\n");
            return 7;
        }
    }
    // --bridge: verify the loaded dxgi.dll is a hookbench-DRED-injected build. The DRED code
    // enables at the bridge's own device creation and polls per Present (injected by
    // tools/hookbench/apply_dred_hook.py - a local script on the hookbench-dred-inject branch,
    // not in this repo); hookbench never calls into it. Probe the binary for
    // the DRED log marker (Latin1, byte-exact: the needle is UTF-16 re-encoded identically) -
    // the same check edpe-test.ps1 uses post-build. A non-injected dxgi.dll exits 8 named.
    bool dredInjected = false;
    if (proxy && o.bridge) {
        wchar_t dxgiDllPath[MAX_PATH]{};
        if (GetModuleFileNameW(dxgi, dxgiDllPath, MAX_PATH) == 0) {
            std::fwprintf(stderr, L"--bridge: cannot resolve dxgi.dll path for the DRED probe\n");
            return 8;
        }
        HANDLE hf = CreateFileW(dxgiDllPath, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (hf == INVALID_HANDLE_VALUE) {
            std::fwprintf(stderr, L"--bridge: cannot open dxgi.dll for the DRED probe (%ls)\n", dxgiDllPath);
            return 8;
        }
        const DWORD sz = GetFileSize(hf, nullptr);
        // INVALID_FILE_SIZE (0xFFFFFFFF) is also a legitimate size: check GetLastError, same as
        // the GetModuleFileNameW failure above. Unchecked, it sizes a 4 GB vector before ReadFile
        // names the real error.
        if (sz == INVALID_FILE_SIZE && GetLastError() != NO_ERROR) {
            std::fwprintf(stderr, L"--bridge: cannot size dxgi.dll for the DRED probe (%ls)\n", dxgiDllPath);
            CloseHandle(hf);
            return 8;
        }
        std::vector<char> buf((size_t)sz);
        DWORD got = 0;
        const BOOL ok = ReadFile(hf, buf.data(), sz, &got, nullptr);
        CloseHandle(hf);
        if (!ok || got != sz) {
            std::fwprintf(stderr, L"--bridge: cannot read dxgi.dll for the DRED probe (%ls)\n", dxgiDllPath);
            return 8;
        }
        // 'EDPE DRED:' appears only in the injected hook's log strings, stored as UTF-16
        // (wchar_t literals); its absence means the tree was not run through apply_dred_hook.py
        // (or LTCG pruned it - the apply script guards that with PUBLIC EDPE_TEST_EXPORTS).
        // Match the UTF-16LE bytes, not narrow ASCII: a narrow needle never matches wide text.
        static constexpr wchar_t kMarker[] = L"EDPE DRED:";
        const char* needle = reinterpret_cast<const char*>(kMarker);
        const size_t needleLen = (sizeof(kMarker) - sizeof(wchar_t));  // bytes, no terminator
        dredInjected = std::string_view(buf.data(), got).find(needle, 0, needleLen) != std::string_view::npos;
        if (!dredInjected) {
            std::fwprintf(stderr, L"--bridge: dxgi.dll carries no DRED code - run the local apply_dred_hook.py (tools/hookbench, hookbench-dred-inject branch) on the tree first (exit 8)\n");
            return 8;
        }
    }
    // Vtable indices are the documented ID3D11DeviceContext layout (Draw=12, Map=14, Unmap=15,
    // PSSetSamplers=10, OMSetRenderTargets=33); stable across Windows versions.
    void** vt = *reinterpret_cast<void***>(s.ctx);
    const std::wstring drawOwner = moduleNameOf(vt[12]);
    const std::wstring mapOwner = moduleNameOf(vt[14]);
    const std::wstring unmapOwner = moduleNameOf(vt[15]);
    const std::wstring samplerOwner = moduleNameOf(vt[10]);
    const std::wstring rtOwner = moduleNameOf(vt[33]);

    std::FILE* out = nullptr;
    if (!o.out.empty() && (_wfopen_s(&out, o.out.c_str(), L"a") != 0 || !out)) {
        // Fail loud: results would print to stdout only and the evidence file would silently not exist.
        // Exit 12: first code of the free band (used set {0,2-7,9,10,11}; 8 reserved by banked docs).
        std::fwprintf(stderr, L"cannot open --out %ls\n", o.out.c_str());
        return 12;
    }

    const std::string hbVersion = narrow(exeVersion());  // hookbench build that produced this line
    for (Phase p : parsePhases(o.phases)) {
        const PhaseResult r = runPhase(s, p, o, cursor);
        char line[2048];
        const int len = std::snprintf(line, sizeof(line),
            "{\"label\":\"%s\",\"hookbench_version\":\"%s\",\"preset\":\"%s\",\"mix\":\"%s\",\"replay\":%zu,\"mainFrames\":%zu,\"proxy\":%s,\"jitter\":%d,\"drawHooks\":%s,\"sceneDepth\":%s,\"sceneMrt\":%s,\"phase\":\"%s\",\"frames\":%d,"
            "\"draws\":%d,\"maps\":%d,\"samplers\":%d,\"rts\":%d,"
            "\"submit_ms\":{\"median\":%.4f,\"mean\":%.4f,\"p10\":%.4f,\"p90\":%.4f,\"min\":%.4f},"
            "\"present_ms_median\":%.4f,\"per_call_ns\":%.2f,\"fgPresent\":%s,\"dredInjected\":%d,"
            "\"owners\":{\"draw\":\"%s\",\"map\":\"%s\",\"unmap\":\"%s\",\"sampler\":\"%s\",\"rt\":\"%s\"},"
            "\"dxgi\":\"%s\"}",
            narrow(o.label).c_str(), hbVersion.c_str(), narrow(o.preset).c_str(), narrow(o.mix).c_str(), s.replay.size(), s.mainFrames, proxy ? "true" : "false", o.jitter ? 1 : 0, drawHooksOn ? "true" : "false", sceneDepthSet ? "true" : "false", o.sceneMrt ? "true" : "false", phaseName(p), o.frames,
            r.counts.draws, r.counts.maps, r.counts.samplers, r.counts.rts,
            r.submitMs.median, r.submitMs.mean, r.submitMs.p10, r.submitMs.p90, r.submitMs.min,
            r.presentMs.median, perCallNs(p, r), s.testFgPresent ? "true" : "false", dredInjected ? 1 : 0,
            // NOTE: "fgPresent" reports whether EDPE_TestFgPresent is EXPORTED by the loaded dxgi.dll
            // (s.testFgPresent != nullptr), not that FG actually armed and presented a frame. On a build
            // without the export it is false; with the export but a failed FG init it would still read
            // true. Use the heartbeat fg= field or an in-game capture to confirm FG really ran.
            narrow(drawOwner).c_str(), narrow(mapOwner).c_str(), narrow(unmapOwner).c_str(),
            narrow(samplerOwner).c_str(), narrow(rtOwner).c_str(),
            // Privacy: never emit the absolute dxgi path (it carries the user profile dir). The
            // run-dir-relative form identifies the build: "<run-dir-name>/dxgi.dll" for staged
            // run dirs, "system" when dxgi resolved outside --out's directory (system DLLs).
            // Forensic full paths live in the tee'd run log, not in results.jsonl.
            narrow([&]() -> std::wstring {
                if (!dxgiPath[0]) return L"unresolved";
                // Absolute on both sides: --out may be relative while GetModuleFileNameW is always
                // absolute; comparing mixed forms never matches. canonical_file_name: case-folded,
                // no trailing separator on directories.
                std::error_code ec;
                const std::wstring dxgiAbs = std::filesystem::canonical(dxgiPath, ec).wstring();
                if (ec || dxgiAbs.size() < 2 || dxgiAbs[1] != L':') return L"unresolved";  // empty + drive-letter sanity: canonical never returns empty for an existing file
                std::wstring outDirAbs;
                if (!o.out.empty()) {
                    std::filesystem::path od = std::filesystem::absolute(std::filesystem::path(o.out).parent_path(), ec);
                    if (!ec) outDirAbs = od.wstring();
                }
                auto lower = [](std::wstring s) { std::transform(s.begin(), s.end(), s.begin(), [](wchar_t c) { return (wchar_t)std::towlower(c); }); return s; };
                const std::wstring a = lower(outDirAbs), b = lower(dxgiAbs);
                if (!a.empty() && b.size() > a.size() && b.compare(0, a.size(), a) == 0 && (b[a.size()] == '/' || b[a.size()] == '\\')) {
                    std::wstring rel = dxgiAbs.substr(a.size() + 1);
                    std::replace(rel.begin(), rel.end(), L'\\', L'/');
                    return rel;
                }
                // Not under the run dir: name just the directory it came from - never the full path.
                const size_t slash = dxgiAbs.find_last_of(L"\\/");
                if (slash == std::wstring::npos || slash == 0) return L"system";
                const std::wstring dir = dxgiAbs.substr(0, slash);
                const size_t p2 = dir.find_last_of(L"\\/");
                std::wstring tag = (p2 == std::wstring::npos) ? dir : dir.substr(p2 + 1);
                return tag.empty() ? std::wstring(L"system") : (tag + L"/dxgi.dll");
            }()).c_str());
        // Truncation would emit invalid JSON into the results file: fail loudly instead.
        if (len < 0 || static_cast<size_t>(len) >= sizeof(line)) {
            std::fwprintf(stderr, L"JSON line truncated (%d bytes needed, buffer %zu): --label/--out too long\n",
                         len, sizeof(line));
            if (out) std::fclose(out);
            return 11;
        }
        // narrow() already escaped quotes (\") and converted every backslash to '/', so the
        // jsonl paths are forward-slash and no byte rewrite is needed here. A post-hoc
        // '\\'->'/' pass would corrupt narrow()'s '\"' escape into /".
        std::printf("%s\n", line);
        if (out) std::fprintf(out, "%s\n", line);
    }
    if (out) std::fclose(out);
    if (o.selfTest) {
        // P0 gate: replay must feed MAIN camera records into cb1 every frame, and EDPE must parse
        // them without PARSEFAIL. This replaces manual edpe.log reading with one exit code.
        // The log is ASCII/UTF-8 (EdpeLog writes narrow text), so a plain byte search is correct.
        // EDPE's logger holds edpe.log open: a line can be read half-written, so the scan runs
        // twice 200 ms apart and the second (settled) counts win. logScans is reported for audit.
        size_t parseFail = 0, recon = 0;
        const wchar_t* logPath = nullptr;  // resolved by the scan helper below
        {
            // EDPE writes edpe.log next to the loaded dxgi.dll (exe dir, per log.cpp ProcessInfo).
            // In a run directory (--out is in that dir), the log lives beside --out, not beside the
            // exe. Try the run dir first; fall back to the exe dir for in-place runs.
            // EDPE keeps it open with FILE_APPEND_DATA; the CRT _wfopen_s share mode conflicts
            // (ERROR_SHARING_VIOLATION), so open with CreateFileW and explicit share flags.
            wchar_t outDir[MAX_PATH]{};
            if (!o.out.empty()) {
                // --out may be relative; resolve to its directory.
                wchar_t full[MAX_PATH];
                if (GetFullPathNameW(o.out.c_str(), MAX_PATH, full, nullptr)) {
                    wchar_t* slash = wcsrchr(full, L'\\'); if (slash) *slash = 0;
                    wcscpy_s(outDir, MAX_PATH, full);
                } else {
                    std::wstring outFull = o.out;
                    size_t pos = outFull.rfind(L'\\'); if (pos != std::wstring::npos) outFull.resize(pos);
                    wcscpy_s(outDir, MAX_PATH, outFull.c_str());
                }
            }
            wchar_t exeDir[MAX_PATH]{};
            GetModuleFileNameW(nullptr, exeDir, MAX_PATH);
            wchar_t* slash = wcsrchr(exeDir, L'\\'); if (slash) *slash = 0;

            auto scanLog = [&](const wchar_t* path, size_t& pf, size_t& rc) -> bool {
                HANDLE hf = CreateFileW(path, GENERIC_READ,
                    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                    OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
                if (hf == INVALID_HANDLE_VALUE) return false;
                DWORD sz = GetFileSize(hf, nullptr);
                if (sz != INVALID_FILE_SIZE && sz > 0) {
                    std::vector<char> buf(sz);
                    DWORD got = 0;
                    if (ReadFile(hf, buf.data(), sz, &got, nullptr)) {
                        for (size_t i = 0; i + 9 <= got; ++i)
                            if (std::memcmp(buf.data() + i, "PARSEFAIL", 9) == 0) ++pf;
                        // std::string_view::find: the hardcoded 27 was one past the string's
                        // actual length ("tryTemporalUpscale executing" is 26 bytes), so the last
                        // byte was never compared and a truncated tail could match. Let find own it.
                        std::string_view sv(buf.data(), got);
                        for (size_t pos = sv.find("tryTemporalUpscale executing"); pos != std::string_view::npos;
                             pos = sv.find("tryTemporalUpscale executing", pos + 1)) ++rc;
                    }
                }
                CloseHandle(hf);
                return true;
            };

            wchar_t cand[2][MAX_PATH]{};
            int nCand = 0;
            if (outDir[0]) {
                wcscpy_s(cand[nCand++], MAX_PATH, outDir);
                wcscat_s(cand[nCand - 1], MAX_PATH, L"\\edpe.log");
            }
            wcscpy_s(cand[nCand++], MAX_PATH, exeDir);
            wcscat_s(cand[nCand - 1], MAX_PATH, L"\\edpe.log");
            for (int i = 0; i < nCand; ++i) {
                if (scanLog(cand[i], parseFail, recon)) { logPath = cand[i]; break; }
            }
            if (!logPath) diag(L"SELFTEST scan open failed win32=%lu\n", GetLastError());
            else {
                // Second scan after a short settle: EDPE may have been mid-write during the first.
                Sleep(200);
                parseFail = 0; recon = 0;
                scanLog(logPath, parseFail, recon);
            }
        }
        diag(L"SELFTEST mainFrames=%zu frames=%d parseFail=%zu recon=%zu logScans=2\n", s.mainFrames, o.frames, parseFail, recon);
        const bool pass = (s.mainFrames >= (size_t)o.frames) && (parseFail == 0) && (recon > 0);
        std::printf("SELFTEST %s: mainFrames=%zu/%d parseFail=%zu recon=%zu logScans=2\n",
            pass ? "PASS" : "FAIL", s.mainFrames, o.frames, parseFail, recon);
        std::fflush(stdout);
        // --bridge: nothing to tear down here - an injected dxgi.dll unregisters DRED in its own
        // bridge shutdown; the self-test exit path is otherwise process-kill.
        TerminateProcess(GetCurrentProcess(), pass ? 0 : 9);
    }
    timeEndPeriod(1);
    // Exit without tearing down D3D: some EDPE builds do work at device release that is not part
    // of what is measured here.
    std::fflush(stdout);
    TerminateProcess(GetCurrentProcess(), 0);
    return 0;
}
