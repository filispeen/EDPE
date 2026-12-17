// ---- scripted capture: frame generation cycle recorded by PresentMon ---------------------------------------------------
// Included into edpe_debug.cpp inside its anonymous namespace. A capture picks the AMD provider, then walks a schedule
// of frame generation off/on phases (the same call the menu combo makes), logging every transition with the QPC time in
// milliseconds. AMD's PresentMon runs as a child process attached to this process and writes its CSV with --qpc_time_ms,
// so each PresentMon row joins exactly to the events (tools/analyze_capture.py). No hand timing is needed.
// Note: self-test measures upscalers only; frame generation is measured by this capture section (Fix F).
//
// edpe_debug.ini keys ([Debug]):
//   CaptureProvider=0x101     0x101 = AMD FSR 4.1.2, 0x100 = AMD FSR 3.1.2 (EDPE_DEBUG_PROVIDER_FSR4/FSR31; any other value falls back to FSR 4.1.2)
//   CaptureSequence=off:15:m1,off:20:m0,off:20:m1,on:15:m0,off:20:m0,off:20:m1
//                               phases as state:seconds[:menu]; m1 = F5 menu open, m0 = closed (the module posts F5 to the
//                               game window to change it), no suffix = leave the menu alone
//   CaptureSettle=3             seconds with frame generation off before the schedule
//   PresentMonPath=C:\Program Files\AMD\CNext\CNext\PresentMon-x64.exe

struct CapPhase {
    bool fg = false;
    double seconds = 0;
    int menu = -1;  // -1 leave, 0 closed, 1 open
    std::string name;
};

struct Capture {
    bool active = false;
    bool finishing = false;
    bool pendingConfirm = false;  // waiting for FG to engage before measuring this phase
    bool pendingOff = false;      // Fix P-B: waiting for FG to disengage before measuring an off phase
    bool failed = false;          // a fault was raised; tickCapture tears the capture down
    const char* failReason = nullptr;  // why the capture faulted; set at the fault site with tickCapture's teardown
    double pendingSinceMs = 0;    // when the current phase started waiting for FG confirm
    bool pausedLogged = false;    // Fix D edge-trigger: pause logged once per episode
    int menuWanted = -1;          // r10: the menu state capSetMenu last asked for (-1 none); tickCapture verifies it landed
    double menuWantedSinceMs = 0; // when that request was posted, for the bounded re-post window
    bool menuDeadlineFrame = false;  // re-posted every tick while pending; at the deadline one grace re-post if a window is known, next past-window mismatch faults
    HWND menuHwnd = nullptr;      // r10: the game window capSetMenu posted to, reused by tickCapture's bounded re-post
    double cadenceOkSinceMs = 0;  // r12: first frame of the current >=1 s cadence-good streak in pendingOff (0 = no streak)
    bool menuOpenedByCapture = false;  // r10: teardown reopens the menu only if a capture phase hid it
    bool phaseMeasured = false;   // dt holds a complete window for the current phase: set when measuring starts (confirm,
                                    // immediate stamp); a Fix D pause restart clears dt mid-window without closing it; cleared
                                    // when a new phase is armed; at an off-branch refusal set only where the previous phase
                                    // was off, so dt holds its complete window.
    bool prevPhaseComplete = false;  // dt still holds the previous phase's complete window: set after a rollover arm
                                    // succeeds (the completed phase's row was written, its data stays in dt until a
                                    // confirm/stamp clears it); at an off-branch refusal with an fg-on predecessor the
                                    // recovery re-emits that window under phases[current-1]'s name, then clears the flag.
                                    // Cleared in lockstep with every dt.clear() (immediate stamp, on/off confirm,
                                    // Fix D restart) and at startCapture.
    // These flags are single-threaded by construction: capSetMenu runs from capApplyPhase and the
    // teardown block of tickCapture, and tickCapture's verification runs in the same tick() pass
    // (test_module.cpp:900) — no second thread reads or writes them, so they need no atomics.
    // Back-to-back capSetMenu calls overwrite menuWanted/menuWantedSinceMs: a new request
    // supersedes the pending one and its verify window restarts. Both callers exercise this:
    // phase rollover via capApplyPhase, and the finishing-block reopen — whose request never
    // verifies by design (tickCapture clears menuWanted before reopening and returns early
    // through finishing).
    int fgMultiplier = 2;             // Fix P-A/Q3: [FrameGeneration] Multiplier, read at capture start (diagnostic)
    std::vector<CapPhase> phases;
    size_t current = 0;
    double phaseStartMs = 0;
    double markerMs = 0;
    double finishDeadlineMs = 0;
    int provider = EDPE_DEBUG_PROVIDER_FSR4;  // or EDPE_DEBUG_PROVIDER_FSR31
    std::wstring dir;
    std::ofstream events;
    std::ofstream summary;
    HANDLE pm = nullptr;
    std::vector<double> dt;
    double lastTickMs = 0;
    unsigned long long frames = 0;
    int savedBackend = 0, savedMode = 0, savedFsr4 = 0, savedFg = 0;
    std::string statusText;
    std::string banner;       // big always-visible capture overlay line: phase, menu state, countdown, verdict
    double bannerUntilMs = 0; // the FINISHED/FAILED verdict holds on screen until this time, then clears
} g_cap;

// Draws the capture banner top-center. Runs from frame() every menu/overlay frame while a capture is
// active or its verdict is still on screen. NoInputs: it must never steal game input (owner rule).
void capDrawBanner() {
    if (!g_cap.banner.empty() && !g_cap.active && nowMs() > g_cap.bannerUntilMs) {
        g_cap.banner.clear();  // verdict shown long enough; implWantsFrame clears the same way so neither reader latches on an expired banner
        return;
    }
    if (g_cap.banner.empty()) return;
    // Top-center of the viewport. SetNextWindowPos takes pixels (the game's backbuffer size), not
    // fractions, so centering needs the text width. This tree's ImGui is 1.92-style: CalcTextSize has
    // no font-size argument and ImFont::FontSize is private, so measure with the scaled font pushed.
    // PushStyleVar only takes a float here, so no window-padding override; the auto-sized window hugs
    // its text and the x offset centers it.
    const ImVec2 io_size = ImGui::GetIO().DisplaySize;
    ImFont* font = ImGui::GetFont();
    // PushFont's second parameter is a pixel size, not a scale factor: use style.FontSizeBase * 2.0f
    // (GetFontSize() already includes the global scale, re-passing it double-applies).
    const float fontSize = ImGui::GetStyle().FontSizeBase * 2.0f;
    ImGui::PushFont(font, fontSize);
    const ImVec2 sz = ImGui::CalcTextSize(g_cap.banner.c_str());
    ImGui::PopFont();
    const float x = std::max(0.0f, (io_size.x - sz.x) * 0.5f);
    ImGui::SetNextWindowPos(ImVec2{x, 8.0f}, ImGuiCond_Always);
    ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0.02f, 0.02f, 0.05f, 0.85f));
    if (ImGui::Begin("EDPE Capture##banner", nullptr,
                    ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize |
                    ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoBringToFrontOnFocus |
                    ImGuiWindowFlags_NoInputs)) {
        ImGui::PushFont(font, fontSize);  // same value as the measurement push above
        const bool bad = g_cap.banner.rfind("FAILED", 0) == 0 || g_cap.banner.find(" FAILED") != std::string::npos;
        ImGui::TextColored(bad ? ImVec4(1.0f, 0.35f, 0.3f, 1.0f) : ImVec4(0.3f, 1.0f, 0.4f, 1.0f), "%s", g_cap.banner.c_str());
        ImGui::PopFont();
    }
    ImGui::End();
    ImGui::PopStyleColor();
}

std::string capLocalTime() {
    SYSTEMTIME st;
    GetLocalTime(&st);
    char b[48];
    std::snprintf(b, sizeof(b), "%02d:%02d:%02d.%03d", st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
    return b;
}

void capEvent(const char* name, const std::string& detail) {
    if (!g_cap.events.is_open()) return;
    int configured = 0, active = 0, paused = 0;
    float rfps = 0, pfps = 0;
    g_host->getFrameGenState(&configured, &active, &paused, &rfps, &pfps);
    char line[512];
    std::snprintf(line, sizeof(line), "%.3f,%s,%s,%d,%d,%d,%d,%s,%.1f,%.1f,%s\n", nowMs(), capLocalTime().c_str(), name,
                  configured, active, paused, g_host->menuVisible() ? 1 : 0, providerLabel().c_str(), rfps, pfps, detail.c_str());
    g_cap.events << line;
    g_cap.events.flush();
}

std::vector<CapPhase> parseSequence(const std::string& text, int* droppedOut) {
    std::vector<CapPhase> out;
    if (droppedOut) *droppedOut = 0;
    size_t pos = 0;
    int dropped = 0;  // r10: malformed items are counted, never silently dropped
    while (pos < text.size()) {
        size_t comma = text.find(',', pos);
        std::string item = text.substr(pos, comma == std::string::npos ? std::string::npos : comma - pos);
        pos = comma == std::string::npos ? text.size() : comma + 1;
        if (item.empty()) continue;  // a trailing comma is formatting, not a typo
        const size_t colon = item.find(':');
        if (colon == std::string::npos) { ++dropped; continue; }
        std::string state = item.substr(0, colon);
        if (state != "on" && state != "off") { ++dropped; continue; }  // r10: unknown state would run as "off" and hide the typo
        const double secs = std::atof(item.c_str() + colon + 1);
        if (secs <= 0) { ++dropped; continue; }
        CapPhase p;
        p.fg = (state == "on");
        p.seconds = secs;
        p.name = state;
        const size_t colon2 = item.find(':', colon + 1);
        if (colon2 != std::string::npos && item.size() > colon2 + 2 && item[colon2 + 1] == 'm') {
            p.menu = item[colon2 + 2] == '1' ? 1 : 0;
            p.name += (p.menu == 1 ? "+menu" : "+nomenu");
        }
        out.push_back(p);
    }
    if (droppedOut) *droppedOut = dropped;
    return out;
}

std::string capIniString(const wchar_t* key, const wchar_t* def) {
    wchar_t b[1024]{};
    GetPrivateProfileStringW(L"Debug", key, def, b, 1024, (moduleDir() + L"edpe_debug.ini").c_str());
    std::string s;
    for (const wchar_t* c = b; *c; ++c) s.push_back(*c < 128 ? static_cast<char>(*c) : '?');
    return s;
}

std::wstring capIniWide(const wchar_t* key, const wchar_t* def) {
    wchar_t b[1024]{};
    GetPrivateProfileStringW(L"Debug", key, def, b, 1024, (moduleDir() + L"edpe_debug.ini").c_str());
    return b;
}

// Finds the game's main window (the largest visible top-level window of this process).
struct CapWindowSearch {
    DWORD pid = 0;
    HWND best = nullptr;
    long long area = 0;
};

BOOL CALLBACK capEnumWindow(HWND hwnd, LPARAM lp) {
    auto* s = reinterpret_cast<CapWindowSearch*>(lp);
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid != s->pid || !IsWindowVisible(hwnd)) return TRUE;
    RECT rc{};
    GetWindowRect(hwnd, &rc);
    // long long: width*height of a large virtual desktop overflows 32-bit and can wrap negative, mis-picking the window.
    const long long area = static_cast<long long>(rc.right - rc.left) * (rc.bottom - rc.top);
    if (area > s->area) { s->area = area; s->best = hwnd; }
    return TRUE;
}

// The menu is toggled by F5; post the key to the game window so EDPE handles it as a normal key press.
// A posted F5 can be swallowed (focus loss, raw-input path), so the request is remembered and
// tickCapture verifies it landed, re-posting within a bounded window before faulting. capSetMenu runs
// on the present thread (capApplyPhase/capFinish); verification runs in tickCapture, same thread.
void capSetMenu(int wanted) {
    if (wanted < 0) return;
    const bool visible = g_host->menuVisible() ? true : false;
    if ((visible ? 1 : 0) == wanted) {
        g_cap.menuWanted = -1;  // already in the wanted state: nothing to verify
        if (wanted == 0) g_cap.menuOpenedByCapture = true;  // capture hid it: teardown must reopen; set from
                                                              // the current visible state, self-heals via
                                                              // tickCapture's verify window if a queued toggle lands late
        return;
    }
    g_cap.menuWanted = wanted;
    g_cap.menuWantedSinceMs = nowMs();
    g_cap.menuDeadlineFrame = false;  // new window: the grace re-post is available again
    CapWindowSearch s;
    s.pid = GetCurrentProcessId();
    EnumWindows(capEnumWindow, reinterpret_cast<LPARAM>(&s));
    if (!s.best) {
        g_host->log(L"EDPE debug: capture could not find the game window to toggle the menu");
        return;  // menuWanted stays set: tickCapture's window scan adopts a window later and re-posts on the next such tick, or the deadline faults
    }
    g_cap.menuHwnd = s.best;  // reused by tickCapture's bounded re-post
    PostMessageW(s.best, WM_KEYDOWN, VK_F5, 1);
    PostMessageW(s.best, WM_KEYUP, VK_F5, static_cast<LPARAM>(0xC0000001));
}

// Confirm timeout for an FG-on phase: if frame generation is not active within this window the capture faults.
// 2 s is generous against the observed ~175 ms FG arm (docs/known-issues/frame-stalls.md) without masking a dead enable.
constexpr double kFgConfirmTimeoutMs = 2000.0;

// r12: the off-confirm requires a >=1 s settled-cadence streak, so its fault budget must exceed
// the streak floor: a disengage that settles within 1-2 s is healthy and must not fault.
// 3 s = the 1 s streak plus the old 2 s margin, applied to the off window only.
constexpr double kOffConfirmTimeoutMs = 3000.0;

void capWriteSummaryLine(const CapPhase& p);  // defined below; called by capApplyPhase's refusal recovery

void capApplyPhase() {
    const CapPhase& p = g_cap.phases[g_cap.current];
    // New phase armed: nothing measured yet. The flag stays set only where a refusal closes the
    // previous phase's complete window (off-branch refusal below); an fg-on fresh arm has none.
    g_cap.phaseMeasured = false;
    // Banner text for this phase: number, FG state, menu state. Countdown is refreshed per frame in
    // tickCapture; this sets the static part. menu=-1 (leave) is shown as-is from the current state.
    char b[128];
    const int menuState = p.menu >= 0 ? p.menu : (g_host->menuVisible() ? 1 : 0);
    std::snprintf(b, sizeof(b), "CAPTURE %zu/%zu: FG %s, menu %s", g_cap.current + 1,
                  g_cap.phases.size(), p.fg ? "ON" : "off", menuState ? "OPEN" : "closed");
    g_cap.banner = b;
    if (p.fg) {
        // Fix C: a refused enable faults now; tickCapture's failed-check runs the teardown.
        if (g_host->setFrameGenBackend(1) != 1) {
            g_host->log(L"EDPE debug: capture fault, setFrameGenBackend(1) refused");
            g_cap.failed = true;
            g_cap.failReason = "setFrameGenBackend refused";
            return;  // no stamp, no pending: tickCapture faults the capture
        }
        capSetMenu(p.menu);
        // Fix A/P-A: wait for FG to engage before measuring; phaseStartMs is stamped on confirm in tickCapture.
        g_cap.pendingConfirm = true;
        g_cap.pendingOff = false;
        g_cap.cadenceOkSinceMs = 0;  // r12: the streak belongs to one pendingOff window; start clean
        g_cap.pendingSinceMs = nowMs();  // plan L26: clock starts at first frame where configuredBackend != Off
        char d[96];
        std::snprintf(d, sizeof(d), "phase=%zu name=%s seconds=%.0f", g_cap.current, p.name.c_str(), p.seconds);
        capEvent("phase_pending_confirm", d);
        return;
    }
    if (g_host->setFrameGenBackend(0) != 1) {  // Fix C: a refused disable faults now (off-window must be FG-off)
        g_host->log(L"EDPE debug: capture fault, setFrameGenBackend(0) refused");
        g_cap.failed = true;
        g_cap.failReason = "setFrameGenBackend refused";
        // dt holds a claimable window only when that phase's data is still in dt. An off
        // predecessor whose phase already completed by rollover had its row written there
        // and its dt cleared by this arm: a later-tick refusal would write only the tail
        // under cur's name, so require dt non-empty. An fg-on predecessor re-emits its
        // window under its own name when prevPhaseComplete says dt survived the rollover
        // (full plus at most a few tail frames); a partial or absent window writes nothing.
        if (g_cap.current > 0 && !g_cap.phases[g_cap.current - 1].fg && !g_cap.dt.empty()) {
            g_cap.phaseMeasured = true;                  // dt holds the off predecessor's unclaimed non-empty window
        } else if (g_cap.current > 0 && g_cap.phases[g_cap.current - 1].fg && g_cap.prevPhaseComplete) {
            capWriteSummaryLine(g_cap.phases[g_cap.current - 1]);  // predecessor's row, its own name
            g_cap.prevPhaseComplete = false;  // dt consumed by this write
            g_cap.phaseMeasured = false;      // lockstep: no window left to claim at teardown
        }
        return;  // no stamp: tickCapture faults the capture
    }
    capSetMenu(p.menu);
    // Fix P-B: an off phase measures only after FG presentation actually stops (presented-fps cadence).
    // Only needed when the previous phase had FG on; after an off phase (or the settle at capture start,
    // where startCapture already forced the backend off) cadence is proven — stamp immediately.
    const bool fgWasOn = g_cap.current > 0 && g_cap.phases[g_cap.current - 1].fg;
    if (fgWasOn) {
        g_cap.pendingOff = true;
        g_cap.pendingConfirm = false;
        g_cap.cadenceOkSinceMs = 0;  // r12: fresh streak for this pendingOff window
        g_cap.pendingSinceMs = nowMs();
        char d[96];
        std::snprintf(d, sizeof(d), "phase=%zu name=%s seconds=%.0f", g_cap.current, p.name.c_str(), p.seconds);
        capEvent("phase_pending_off", d);
        return;
    }
    g_cap.phaseStartMs = nowMs();
    g_cap.dt.clear();
    g_cap.prevPhaseComplete = false;  // lockstep: dt cleared, no predecessor window left
    g_cap.phaseMeasured = true;  // measuring starts here (immediate stamp): dt is this phase's window
    char d[96];
    std::snprintf(d, sizeof(d), "phase=%zu name=%s seconds=%.0f", g_cap.current, p.name.c_str(), p.seconds);
    capEvent("phase_start", d);
    // No beep: system sounds can be off or swallowed by exclusive fullscreen; the banner is the
    // phase signal (owner decision 2026-12-11: drop sounds).
}

void capWriteSummaryLine(const CapPhase& p) {
    char line[256];
    std::snprintf(line, sizeof(line), "phase %zu fg=%-3s seconds=%.0f in-process frames=%zu median=%.2f ms p99=%.2f ms max=%.2f ms\n",
                  g_cap.current, p.name.c_str(), p.seconds, g_cap.dt.size(), percentile(g_cap.dt, 0.5),
                  percentile(g_cap.dt, 0.99), g_cap.dt.empty() ? 0.0 : *std::max_element(g_cap.dt.begin(), g_cap.dt.end()));
    g_cap.summary << line;
}

void startCapture(int provider) {
    if (g_cap.active || g_run.state == RunState::Running) return;
    // First thing: a refused start must not leave the previous run's status text on screen.
    g_cap.statusText.clear();
    const std::wstring pmPath = capIniWide(L"PresentMonPath", L"C:\\Program Files\\AMD\\CNext\\CNext\\PresentMon-x64.exe");
    if (GetFileAttributesW(pmPath.c_str()) == INVALID_FILE_ATTRIBUTES) {
        g_host->log(L"EDPE debug: capture not started, PresentMon not found (set PresentMonPath in edpe_debug.ini)");
        g_cap.statusText = "PresentMon not found";
        return;
    }
    if (provider == EDPE_DEBUG_PROVIDER_FSR4 && !g_host->isFsr4Available()) {
        g_host->log(L"EDPE debug: capture not started, FSR 4 is unavailable");
        g_cap.statusText = "FSR 4 unavailable";
        return;
    }
    int dropped = 0;
    g_cap.phases = parseSequence(capIniString(L"CaptureSequence", L"off:15:m1,off:20:m0,off:20:m1,on:15:m0,off:20:m0,off:20:m1"), &dropped);
    if (g_cap.phases.empty()) {
        g_host->log(L"EDPE debug: capture not started, CaptureSequence is empty or invalid");
        g_cap.statusText = "capture not started: CaptureSequence is empty or invalid";  // visible in the menu
        return;
    }
    if (dropped > 0) {
        // r10: a typo'd item silently shortened the schedule; run it, but say what was dropped.
        wchar_t w[96];
        swprintf_s(w, L"CaptureSequence: %d malformed item(s) dropped", dropped);
        g_host->log(w);
        char a[96];
        std::snprintf(a, sizeof(a), "CaptureSequence: %d malformed item(s) dropped", dropped);
        g_cap.statusText = a;  // visible in the menu next to the running capture
    }
    CapPhase settle;
    settle.fg = false;
    settle.seconds = std::max(1, static_cast<int>(GetPrivateProfileIntW(L"Debug", L"CaptureSettle", 3, (moduleDir() + L"edpe_debug.ini").c_str())));
    settle.name = "off";
    g_cap.phases.insert(g_cap.phases.begin(), settle);
    double total = 0;
    for (const auto& p : g_cap.phases) total += p.seconds;

    g_cap.provider = provider;
    g_host->getState(&g_cap.savedBackend, &g_cap.savedMode, &g_cap.savedFsr4);
    int cfg = 0, act = 0, pau = 0;
    float rf = 0, pf = 0;
    g_host->getFrameGenState(&cfg, &act, &pau, &rf, &pf);
    g_cap.savedFg = cfg;

    const std::string stamp = fileStamp();
    g_cap.dir = moduleDir() + L"edpe-capture-" + std::wstring(stamp.begin(), stamp.end()) +
                (provider == EDPE_DEBUG_PROVIDER_FSR4 ? L"-fsr4" : L"-fsr31") + L"\\";
    CreateDirectoryW(g_cap.dir.c_str(), nullptr);

    g_cap.events.open(g_cap.dir + L"events.csv");
    g_cap.summary.open(g_cap.dir + L"summary.txt");
    // r10: refuse the start when a stream failed to open: a capture with no files is a silent
    // no-op the player only notices as missing data. Nothing changed in host state yet, so a
    // plain close-and-return is the whole teardown here.
    if (!g_cap.events.is_open() || !g_cap.summary.is_open()) {
        g_host->log(L"EDPE debug: capture not started, could not open events.csv or summary.txt");
        g_cap.events.close();
        g_cap.summary.close();
        g_cap.statusText = "capture not started: could not open the capture files";  // visible in the menu
        return;
    }
    g_cap.events << "qpc_ms,local_time,event,fg_configured,fg_active,paused_for_menu,menu_open,provider,rendered_fps,presented_fps,detail\n";
    g_cap.summary << "EDPE capture " << timestamp() << "  build " << g_cfg.build << "  provider "
                  << (provider == EDPE_DEBUG_PROVIDER_FSR4 ? "FSR 4.1.2" : "FSR 3.1.2") << "\n";

    // Visual phase signal: the overlay hides during on+nomenu/off+nomenu phases, so a big always-on-
    // top banner is the only thing the player sees while walking the sequence. No audio: system sounds
    // can be off or swallowed by exclusive fullscreen (owner decision 2026-12-11: drop sounds).
    // capApplyPhase() sets the banner for phase 0 below; no placeholder text here.

    if (g_host->selectProvider(provider) != 1) {
        // r10: a refused provider selection means the whole schedule would run under the wrong
        // backend (FSR 3.1 capture on a host without the AMD backend). Bail before any launch.
        g_host->log(L"EDPE debug: capture not started, provider selection refused");
        g_cap.summary << "result: NOT STARTED (provider selection refused)\n";
        g_cap.events.close();
        g_cap.summary.close();
        g_cap.statusText = "capture not started: provider selection refused";  // visible in the menu
        return;
    }
    if (g_host->setFrameGenBackend(0) != 1) {  // Fix C: log only; a capture that never started cannot fault
        g_host->log(L"EDPE debug: setFrameGenBackend(0) refused at capture start");
        g_cap.summary << "warning: setFrameGenBackend(0) refused at capture start (FG-on phases still gated)\n";
    }

    // Fix P-A/Q3: record the configured multiplier in the summary (diagnostic); the off-confirm
    // threshold is a fixed 1.2x ratio, which holds for any multiplier >= 2. The on-gate uses host
    // state (isFrameGenActive + configured/active/paused), not a ratio (d3b9519).
    g_cap.fgMultiplier = std::max(2, static_cast<int>(GetPrivateProfileIntW(L"FrameGeneration", L"Multiplier", 2, (moduleDir() + L"edpe.ini").c_str())));
    g_cap.summary << "fg multiplier=" << g_cap.fgMultiplier << "\n";

    wchar_t cmd[2048];
    // Defense-in-depth: swprintf_s returns -1 and leaves cmd indeterminate on failure (buffer
    // too small, invalid format). Per MSVC's default invalid-parameter behavior the CRT
    // terminates before a -1 is observable, so this check is belt-and-braces, not a live bug.
    // cmdOk routes both failures through the same cleanup block below CreateProcessW.
    bool cmdOk = swprintf_s(cmd,
                             L"\"%s\" --process_id %lu --output_file \"%spresentmon.csv\" --session_name EDPEDbg%lu --timed %d "
                             L"--terminate_after_timed --no_console_stats --qpc_time_ms",
                             pmPath.c_str(), GetCurrentProcessId(), g_cap.dir.c_str(), GetCurrentProcessId(),
                             static_cast<int>(total) + 8) >= 0;
    if (!cmdOk) {
        g_host->log(L"EDPE debug: capture not started, PresentMon command formatting failed");
    }
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    if (!cmdOk || !CreateProcessW(nullptr, cmd, nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
        if (cmdOk) {
            // GetLastError() here is CreateProcessW's; on the formatting path it is stale but
            // harmless — the log line above already names which step failed. host->log takes a
            // plain wchar_t* (edpe_debug_api.h:94), no varargs, so format into a buffer first.
            wchar_t err[160];
            swprintf_s(err, L"EDPE debug: capture not started, PresentMon failed to launch (GetLastError=%lu)", GetLastError());
            g_host->log(err);
        }
        // Restore what the start attempt already changed: provider/FSR4 selection and FG backend
        // were switched above, before the launch. capFinish() never runs for a capture that
        // never began, so restore here (same calls, same saved values), then close the streams.
        if (g_host->setFrameGenBackend(g_cap.savedFg) != 1)
            g_host->log(L"EDPE debug: setFrameGenBackend restore refused after failed launch");
        g_host->setState(g_cap.savedBackend, g_cap.savedMode, g_cap.savedFsr4);
        g_cap.events.close();
        g_cap.summary.close();
        // No capture is running: clear the lifecycle flags explicitly. They still hold a previous
        // capture's values here, and leaving finishing/failed set would make tickCapture run
        // capFinish() on a capture that never began — restoring FG/backend from saved values this
        // run never wrote and writing capture_end into the closed stream above. The success path
        // re-inits every one of these below.
        g_cap.finishing = false;
        g_cap.failed = false;
        g_cap.statusText = "PresentMon failed to launch";  // visible in the menu, not just edpe.log
        return;
    }
    CloseHandle(pi.hThread);
    g_cap.pm = pi.hProcess;

    g_cap.active = true;
    g_cap.finishing = false;
    g_cap.pendingConfirm = false;
    g_cap.pendingOff = false;
    g_cap.cadenceOkSinceMs = 0;  // r12: no streak before the first pendingOff window
    g_cap.failed = false;
    g_cap.failReason = nullptr;
    g_cap.pendingSinceMs = 0;
    g_cap.pausedLogged = false;
    g_cap.menuWanted = -1;  // r10: no pending menu request at capture start
    g_cap.menuDeadlineFrame = false;  // fresh verify window: first past-window tick re-posts, second faults
    g_cap.phaseMeasured = false;  // no measuring window open before the first phase is armed
    g_cap.prevPhaseComplete = false;  // no predecessor window before the first phase is armed
    g_cap.menuOpenedByCapture = false;  // r10: teardown reopens only if a phase hides the menu
    g_cap.bannerUntilMs = 0;  // a new capture inside the previous verdict's 5 s window must not show the stale FINISHED/FAILED banner
    g_cap.current = 0;
    g_cap.frames = 0;
    g_cap.lastTickMs = 0;
    g_cap.markerMs = 0;
    char d[160];
    std::snprintf(d, sizeof(d), "presentmon_pid=%lu total_seconds=%.0f provider=%d", pi.dwProcessId, total, provider);
    capEvent("capture_start", d);
    capApplyPhase();
    g_host->log(L"EDPE debug: capture started (frame generation cycle recorded by PresentMon)");
}

void capFinish() {
    // Restore what the capture changed.
    if (g_host->setFrameGenBackend(g_cap.savedFg) != 1)  // Fix C: log only; never fault a finished capture
        g_host->log(L"EDPE debug: setFrameGenBackend restore refused");
    g_host->setState(g_cap.savedBackend, g_cap.savedMode, g_cap.savedFsr4);  // Fix E: setState(savedBackend, savedMode, savedFsr4) is the provider restore
    capEvent("capture_end", g_cap.failed ? "state restored after fault" : "state restored");
    g_cap.finishing = true;
    g_cap.finishDeadlineMs = nowMs() + 10000.0;
}

// DWM's own view of the display: refresh rate and composition rate (Hz) plus its refresh counter. Loaded at run time so
// the module needs no extra import library.
std::string capDwmText() {
    typedef HRESULT(WINAPI * GetTimingFn)(HWND, void*);
    static GetTimingFn fn = nullptr;
    static bool tried = false;
    if (!tried) {
        tried = true;
        // LOAD_LIBRARY_SEARCH_SYSTEM32: dwmapi is a system DLL. A bare name uses the standard search order, which
        // includes the game's working directory (where this proxy is deployed) and would let a dropped dwmapi.dll win.
        if (HMODULE m = LoadLibraryExW(L"dwmapi.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32))
            fn = reinterpret_cast<GetTimingFn>(GetProcAddress(m, "DwmGetCompositionTimingInfo"));
    }
    if (!fn) return "";
    DWM_TIMING_INFO ti{};
    ti.cbSize = sizeof(ti);
    if (FAILED(fn(nullptr, &ti))) return "";
    char buf[96];
    std::snprintf(buf, sizeof(buf), " dwm_refresh_hz=%.2f dwm_compose_hz=%.2f",
                  ti.rateRefresh.uiDenominator ? double(ti.rateRefresh.uiNumerator) / ti.rateRefresh.uiDenominator : 0.0,
                  ti.rateCompose.uiDenominator ? double(ti.rateCompose.uiNumerator) / ti.rateCompose.uiDenominator : 0.0);
    return buf;
}

void tickCapture() {
    if (!g_cap.active) return;
    const double now = nowMs();

    if (g_cap.finishing) {
        // r10: clear any pending menu request: capFinish's teardown must not fault over a toggle
        // that never verified, and tickCapture stops running once active goes false anyway.
        g_cap.menuWanted = -1;
        const bool done = !g_cap.pm || WaitForSingleObject(g_cap.pm, 0) == WAIT_OBJECT_0;
        if (done || now >= g_cap.finishDeadlineMs) {
            if (g_cap.pm) {
                if (!done) TerminateProcess(g_cap.pm, 0);
                CloseHandle(g_cap.pm);
                g_cap.pm = nullptr;
            }
            g_cap.events.close();
            g_cap.summary.close();
            g_cap.active = false;
            // Reopen the menu and report the verdict: an "on+nomenu" phase hid it, and without this
            // the player sees nothing at all when a capture faults (owner report 2026-12-11: after
            // an FSR3 capture fault the overlay never came back and there was no completion signal).
            // r10: reopen only if a capture phase actually hid the menu (menuOpenedByCapture); a
            // user who closed it before or during a leave-only sequence must not have it forced open.
            if (g_cap.menuOpenedByCapture) capSetMenu(1);
            g_cap.statusText = g_cap.failed
                ? "capture FAILED: " + std::string(g_cap.failReason ? g_cap.failReason : "see edpe.log")
                : "capture finished";
            // Verdict banner held for a few seconds; implWantsFrame and capDrawBanner clear it at
            // expiry — tickCapture stops running once inactive, so it cannot own the clear.
            g_cap.banner = g_cap.failed ? "CAPTURE FAILED - see edpe.log" : "CAPTURE FINISHED";
            g_cap.bannerUntilMs = nowMs() + 5000.0;
            // No completion beep: the banner verdict + reopened menu are the signal (owner decision 2026-12-11).
            g_host->log(g_cap.failed ? L"EDPE debug: capture FAILED (menu reopened, reason in edpe.log and summary.txt)"
                                      : L"EDPE debug: capture finished (events.csv, summary.txt and presentmon.csv in edpe-capture-<stamp>)");
        }
        return;
    }

    ++g_cap.frames;

    // Verify a menu request landed. A posted F5 can be swallowed (focus loss) or delayed in the queue; without this
    // an "off" phase measures with the wrong menu state, or a hidden-menu capture never comes back.
    // Re-post within a bounded window (same 2 s budget as the FG confirms), then fault distinctly.
    if (g_cap.menuWanted >= 0) {
        const int vis = g_host->menuVisible() ? 1 : 0;
        if (vis == g_cap.menuWanted) {
            g_cap.menuWanted = -1;
            g_cap.menuDeadlineFrame = false;  // window ended matched: reset the deadline flag with it
        } else if (now - g_cap.menuWantedSinceMs >= kFgConfirmTimeoutMs) {
            // Deadline: the first tick past the window re-posts once, do not fault yet — an F5
            // delivered on this very frame toggles the menu after the read above, and faulting
            // here would kill a capture that actually took effect. The next tick clears on a
            // matched state; only a still mismatched state faults (one tick past the window,
            // reason logged). Late toggles are safe: menu_visible flips synchronously in the wndproc.
            if (g_cap.menuDeadlineFrame) {
                g_host->log(L"EDPE debug: capture fault, menu toggle not confirmed");
                g_cap.failed = true;
                g_cap.failReason = "menu toggle not confirmed";
            } else {
                g_cap.menuDeadlineFrame = true;
                if (g_cap.menuHwnd) {  // no window at the deadline: nothing re-posts here; a window adopted by the pre-deadline scan re-posts on a later tick, otherwise the next past-window tick faults
                    PostMessageW(g_cap.menuHwnd, WM_KEYDOWN, VK_F5, 1);
                    PostMessageW(g_cap.menuHwnd, WM_KEYUP, VK_F5, static_cast<LPARAM>(0xC0000001));
                }
            }
        } else {
            if (g_cap.menuHwnd) {  // re-post to the window capSetMenu found; if none was found, wait for one
                PostMessageW(g_cap.menuHwnd, WM_KEYDOWN, VK_F5, 1);
                PostMessageW(g_cap.menuHwnd, WM_KEYUP, VK_F5, static_cast<LPARAM>(0xC0000001));
            } else {
                CapWindowSearch s;
                s.pid = GetCurrentProcessId();
                EnumWindows(capEnumWindow, reinterpret_cast<LPARAM>(&s));
                if (s.best) { g_cap.menuHwnd = s.best; }
            }
        }
    }

    // One getFrameGenState read per frame, reused by the pending gate and Fix D.
    int cfg = 0, act = 0, pau = 0;
    float rfps = 0, pfps = 0;
    g_host->getFrameGenState(&cfg, &act, &pau, &rfps, &pfps);
    // cfg feeds the off-confirm host-state check below (r10), act/pau/rfps/pfps the pending gates and the Fix D pause window.

    if (g_cap.pendingConfirm) {
        // Fix A/B/P-A: the FG-on phase does not measure until FG engagement is proven.
        // Primary proof is the host's own state: configured=1, active=1 and not paused come from
        // the FG backend itself (getFrameGenState), so they are the callee's word that interpolation
        // is running. The pfps/rfps cadence ratio is recorded as evidence, not a gate: on a
        // display whose refresh caps the presented rate (240 Hz panel, 60 fps simulation -> FG
        // output also lands on the refresh grid) pfps can equal rfps even with FG running, and
        // gating on the ratio faults a healthy capture (observed 2026-12-11: rfps=60 pfps=60,
        // capture_fault "fg not confirmed" while fg=1 active=1 in the marker log).
        const bool fsr4Ok = g_cap.provider != EDPE_DEBUG_PROVIDER_FSR4 || g_host->isFsr4Running();
        const bool engaged = act != 0 && !pau;
        if (g_host->isFrameGenActive() && fsr4Ok && engaged) {
            g_cap.pendingConfirm = false;
            g_cap.phaseStartMs = nowMs();
            g_cap.dt.clear();  // frames before confirm are neither measured nor carried over
            g_cap.prevPhaseComplete = false;  // lockstep: dt cleared, no predecessor window left
            g_cap.phaseMeasured = true;  // on-confirm: this phase's window opens now
            char d[160];
            std::snprintf(d, sizeof(d), "phase=%zu name=%s seconds=%.0f confirm_ms=%.0f pfps=%.1f rfps=%.1f", g_cap.current,
                          g_cap.phases[g_cap.current].name.c_str(), g_cap.phases[g_cap.current].seconds,
                          nowMs() - g_cap.pendingSinceMs, pfps, rfps);  // name/seconds are consumed by analyze_capture.py and present_mode_timeline.py
            capEvent("phase_start", d);
        } else if (now - g_cap.pendingSinceMs >= kFgConfirmTimeoutMs) {
            // Fix A step 4 / Fix B: FG never engaged (or FSR 4 dropped) within the timeout; fault and tear down.
            g_host->log(L"EDPE debug: capture fault, frame generation not confirmed within timeout");
            g_cap.failed = true;
            g_cap.failReason = (g_cap.provider == EDPE_DEBUG_PROVIDER_FSR4 && !g_host->isFsr4Running())
                                   ? "fsr4 provider dropped" : "fg not confirmed";
        }
    } else if (g_cap.pendingOff) {
        // Fix P-B: an off phase does not measure until presentation cadence proves FG disengaged.
        // pfps <= 1.2 * rfps catches any real FG ratio (>=1.5x at 2x); partial ratios are post-hoc via P-C.
        // r10: three requirements, each closing one false-pass mode:
        // - hostOff (!act || cfg == 0): host-state proof FG is gone. act is the presenter's own
        //   word for this frame; cfg (configuredBackend) only updates where onPresent reaches its
        //   publish (fg_integration.cpp:679) — the exclusive-fullscreen early return can leave it
        //   stale, so cfg alone must never fault a healthy capture (r12 B-R12-1).
        // - rfps > 0: the ratio must be measured against a real refresh, not the zero default.
        // - a >=1 s streak of cadence-good frames (cadenceOkSince), not one sample: rfps is a
        //   rolling average, so the window frame right after the off-switch can pass while FG
        //   still presents (r10 :471). The streak starts at the first good frame, so a slow
        //   disengage extends the pending window instead of faulting early; the 2 s timeout only
        //   fires if cadence never settles (r12 B-R12-2).
        const bool hostOff = !act || cfg == 0;
        const bool cadenceOk = rfps > 0 && pfps <= 1.2 * rfps;
        if (cadenceOk && g_cap.cadenceOkSinceMs == 0) g_cap.cadenceOkSinceMs = now;
        if (!cadenceOk) g_cap.cadenceOkSinceMs = 0;
        const bool offOk = hostOff && cadenceOk && g_cap.cadenceOkSinceMs != 0 &&
                           now - g_cap.cadenceOkSinceMs >= 1000.0;
        if (offOk) {
            g_cap.pendingOff = false;
            g_cap.phaseStartMs = nowMs();
            g_cap.dt.clear();  // frames before off-confirm are neither measured nor carried over
            g_cap.prevPhaseComplete = false;  // lockstep: dt cleared, no predecessor window left
            g_cap.phaseMeasured = true;  // off-confirm: this phase's window opens now
            char d[160];
            std::snprintf(d, sizeof(d), "phase=%zu name=%s seconds=%.0f confirm_ms=%.0f pfps=%.1f rfps=%.1f",
                          g_cap.current, g_cap.phases[g_cap.current].name.c_str(), g_cap.phases[g_cap.current].seconds,
                          nowMs() - g_cap.pendingSinceMs, pfps, rfps);
            capEvent("phase_start", d);  // off-confirm also emits phase_start so analyze_capture sees the window (R1)
        } else if (now - g_cap.pendingSinceMs >= kOffConfirmTimeoutMs) {
            // Fix P-B: FG kept presenting after the off-switch — the presenter-latch failure mode.
            // r12: budget is kOffConfirmTimeoutMs (3 s) so a healthy 1-2 s settle streak completes;
            // only cadence that never settles faults.
            g_host->log(L"EDPE debug: capture fault, FG still presenting after off-switch");
            g_cap.failed = true;
            g_cap.failReason = "fg stuck on";
        }
    } else {
        if (g_cap.lastTickMs > 0) g_cap.dt.push_back(now - g_cap.lastTickMs);

        // Fix D: extend paused windows. During post-confirm "on" measure windows, a menu pause must not
        // pollute FG-on numbers: clear dt and re-stamp so the window restarts once the menu closes.
        if (g_cap.current < g_cap.phases.size() && g_cap.phases[g_cap.current].fg) {
            const bool nowPaused = pau != 0;
            if (nowPaused && !g_cap.pausedLogged) {  // edge-trigger: log once per pause episode, not every frame
                g_host->log(L"EDPE debug: capture FG paused for menu, extending measure window");
                g_cap.pausedLogged = true;
            } else if (!nowPaused) {
                g_cap.pausedLogged = false;
            }
            if (nowPaused) {
                g_cap.dt.clear();
                g_cap.prevPhaseComplete = false;  // lockstep: dt cleared, no predecessor window left
                g_cap.phaseStartMs = now;  // Fix D: the window restarts, it does not close; phaseMeasured stays set
            }
        }
    }
    g_cap.lastTickMs = now;

    if (now - g_cap.markerMs >= 1000.0) {
        // F3: marker runs every tick, including the teardown frame where current == phases.size().
        // Bound it. Marker gains the current phase (same key=value pattern as phase_start at
        // :464/:484) so analyze_capture can name marker-only windows.
        g_cap.markerMs = now;
        if (g_cap.current < g_cap.phases.size()) {
            const CapPhase& mk = g_cap.phases[g_cap.current];
            char md[160];
            std::snprintf(md, sizeof(md), "frames=%llu phase=%zu name=%s seconds=%.0f",
                          g_cap.frames, g_cap.current, mk.name.c_str(), mk.seconds);
            capEvent("marker", std::string(md) + capDwmText());
        } else {
            capEvent("marker", "frames=" + std::to_string(g_cap.frames) + capDwmText());
        }
    }

    char st[160];
    const CapPhase& cur = g_cap.phases[g_cap.current];
    if (g_cap.pendingConfirm) {
        // Fix A step 5: phaseStartMs is unset while pending; never print a bogus "s left".
        std::snprintf(st, sizeof(st), "capture: confirming FG... (phase %zu/%zu)", g_cap.current + 1, g_cap.phases.size());
        g_cap.banner = st;
        g_cap.statusText = st;  // keep statusText live through the confirm window
    } else if (g_cap.pendingOff) {
        std::snprintf(st, sizeof(st), "capture: FG off confirming... (phase %zu/%zu)", g_cap.current + 1, g_cap.phases.size());
        g_cap.banner = st;
        g_cap.statusText = st;  // keep statusText live through the off-confirm window
    } else {
        std::snprintf(st, sizeof(st), "capture: phase %zu/%zu fg=%s (%.0f s left)", g_cap.current + 1, g_cap.phases.size(),
                      cur.name.c_str(), std::max(0.0, cur.seconds - (now - g_cap.phaseStartMs) / 1000.0));
        g_cap.statusText = st;
        // Banner: same info, player-facing wording with the menu state of this phase.
        std::snprintf(st, sizeof(st), "CAPTURE %zu/%zu: FG %s, menu %s, %.0f s", g_cap.current + 1, g_cap.phases.size(),
                      cur.fg ? "ON" : "off", (cur.menu >= 0 ? cur.menu : (g_host->menuVisible() ? 1 : 0)) ? "OPEN" : "closed",
                      std::max(0.0, cur.seconds - (now - g_cap.phaseStartMs) / 1000.0));
        g_cap.banner = st;
    }

    // Fix A step 1 / fault teardown: an un-confirmed phase never rolls over on time alone; a fault ends the capture.
    if (g_cap.failed) {
        // Fix A step 6 / Fix B: fault teardown is capFinish()-equivalent — restores state, stops PresentMon,
        // closes csv/summary; a bare return would leave g_cap.active true with no files written.
        const char* reason = g_cap.failReason ? g_cap.failReason : "fg not confirmed";
        // Summary rows follow measurement state, not fault state: write only when dt holds a
        // complete window for cur. A never-started phase (capApplyPhase refusal) has the flag
        // false and writes nothing; a phase that measured before the fault keeps its row (400673b).
        if (g_cap.phaseMeasured) capWriteSummaryLine(cur);
        capEvent("capture_fault", reason);
        g_cap.summary << "result: FAILED (" << reason << ")\n";
        capFinish();  // never reentrant from capApplyPhase; runs here from tickCapture's failed-check
        return;
    }

    if (!g_cap.pendingConfirm && !g_cap.pendingOff && now - g_cap.phaseStartMs >= cur.seconds * 1000.0) {
        capWriteSummaryLine(cur);
        ++g_cap.current;
        if (g_cap.current >= g_cap.phases.size()) {
            capFinish();
        } else {
            capApplyPhase();                           // a refusal here returns before the set below: no double-write
            g_cap.prevPhaseComplete = true;          // prev phase's complete window now sits in dt, recoverable
        }                                            // at a later-tick refusal (capApplyPhase off-branch, :260 else-if)
    }
}
