#include "dpi_awareness.h"
#include "config.h"

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>

namespace {

int g_checks = 0;
int g_failures = 0;

#define CHECK(cond)                                                                      \
    do {                                                                                 \
        ++g_checks;                                                                      \
        if (!(cond)) {                                                                   \
            std::fprintf(stderr, "FAIL at line %d: %s\n", __LINE__, #cond);              \
            ++g_failures;                                                                \
        }                                                                                \
    } while (0)

#ifdef _WIN32
int g_mockCalls = 0;
edpe::DpiAwarenessContextHandle g_lastCtx = nullptr;
BOOL g_mockReturn = TRUE;
DWORD g_mockLastError = 0u;

BOOL WINAPI mockSetProcessDpiAwarenessContext(edpe::DpiAwarenessContextHandle ctx) {
    ++g_mockCalls;
    g_lastCtx = ctx;
    return g_mockReturn;
}

DWORD WINAPI mockGetLastError() {
    return g_mockLastError;
}

void resetMock(BOOL ret, DWORD err) {
    g_mockCalls = 0;
    g_lastCtx = nullptr;
    g_mockReturn = ret;
    g_mockLastError = err;
}

void testDpiPolicy() {
    // 1. enabled = false -> strict no-op
    resetMock(TRUE, 0u);
    {
        const auto r = edpe::applyEarlyPerMonitorDpiAwarenessWith(
            false, false, &mockSetProcessDpiAwarenessContext, &mockGetLastError);
        CHECK(r.outcome == edpe::DpiAwarenessOutcome::kSkippedDisabled);
        CHECK(!r.invoked);
        CHECK(g_mockCalls == 0);
    }

    // 2. isWine = true -> strict no-op even when enabled
    resetMock(TRUE, 0u);
    {
        const auto r = edpe::applyEarlyPerMonitorDpiAwarenessWith(
            true, true, &mockSetProcessDpiAwarenessContext, &mockGetLastError);
        CHECK(r.outcome == edpe::DpiAwarenessOutcome::kSkippedWine);
        CHECK(!r.invoked);
        CHECK(g_mockCalls == 0);
    }

    // 3. missing export (nullptr) -> strict no-op (pre-Win10 1703)
    resetMock(TRUE, 0u);
    {
        const auto r = edpe::applyEarlyPerMonitorDpiAwarenessWith(
            true, false, nullptr, &mockGetLastError);
        CHECK(r.outcome == edpe::DpiAwarenessOutcome::kSkippedUnsupported);
        CHECK(!r.invoked);
        CHECK(g_mockCalls == 0);
    }

    // 4. already DPI-aware (ERROR_ACCESS_DENIED) -> clean no-op without failure
    resetMock(FALSE, ERROR_ACCESS_DENIED);
    {
        const auto r = edpe::applyEarlyPerMonitorDpiAwarenessWith(
            true, false, &mockSetProcessDpiAwarenessContext, &mockGetLastError);
        CHECK(r.outcome == edpe::DpiAwarenessOutcome::kAlreadyAware);
        CHECK(r.invoked);
        CHECK(r.lastError == ERROR_ACCESS_DENIED);
        CHECK(g_mockCalls == 1);
        CHECK(g_lastCtx == edpe::perMonitorAwareContext());
    }

    // 5. success -> kApplied with exact DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE (-3)
    resetMock(TRUE, 0u);
    {
        const auto r = edpe::applyEarlyPerMonitorDpiAwarenessWith(
            true, false, &mockSetProcessDpiAwarenessContext, &mockGetLastError);
        CHECK(r.outcome == edpe::DpiAwarenessOutcome::kApplied);
        CHECK(r.invoked);
        CHECK(r.lastError == 0u);
        CHECK(g_mockCalls == 1);
        CHECK(g_lastCtx == reinterpret_cast<edpe::DpiAwarenessContextHandle>(static_cast<intptr_t>(-3)));
    }

    // 6. other Win32 failure -> kFailed with exact error code
    resetMock(FALSE, ERROR_INVALID_PARAMETER);
    {
        const auto r = edpe::applyEarlyPerMonitorDpiAwarenessWith(
            true, false, &mockSetProcessDpiAwarenessContext, &mockGetLastError);
        CHECK(r.outcome == edpe::DpiAwarenessOutcome::kFailed);
        CHECK(r.invoked);
        CHECK(r.lastError == ERROR_INVALID_PARAMETER);
    }
}

void testConfigRoundTrip() {
    namespace fs = std::filesystem;
    const fs::path tmpPath = fs::temp_directory_path() / L"edpe_dpi_awareness_test.ini";
    std::error_code ec;
    fs::remove(tmpPath, ec);

    // Default when key absent -> true (1)
    {
        std::ofstream f(tmpPath);
        f << "[Upscaler]\nBackend=0\n";
    }
    auto& cfg = edpe::Config::instance();
    const bool origVal = cfg.displayForcePerMonitorDpi;

    cfg.loadFrom(tmpPath.wstring());
    CHECK(cfg.displayForcePerMonitorDpi == true);

    // Explicit 0 -> false
    {
        std::ofstream f(tmpPath);
        f << "[Display]\nForcePerMonitorDpi=0\n";
    }
    cfg.loadFrom(tmpPath.wstring());
    CHECK(cfg.displayForcePerMonitorDpi == false);

    // Explicit 1 -> true
    {
        std::ofstream f(tmpPath);
        f << "[Display]\nForcePerMonitorDpi=1\n";
    }
    cfg.loadFrom(tmpPath.wstring());
    CHECK(cfg.displayForcePerMonitorDpi == true);

    // Restore singleton field & remove temp file
    cfg.displayForcePerMonitorDpi = origVal;
    fs::remove(tmpPath, ec);
}
#endif

} // namespace

int main() {
#ifdef _WIN32
    testDpiPolicy();
    testConfigRoundTrip();
#endif
    std::printf("dpi_awareness_test: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
