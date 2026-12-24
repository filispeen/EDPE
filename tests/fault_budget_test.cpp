#include "guarded_call.h"

#include <atomic>
#include <cstdint>
#include <cstring>
#include <iostream>

#define EXPECT_TRUE(cond)                                                                \
    do {                                                                                 \
        if (!(cond)) {                                                                   \
            std::cerr << "FAIL at line " << __LINE__ << ": condition false: " #cond "\n";\
            return 1;                                                                    \
        }                                                                                \
    } while (0)

#define EXPECT_FALSE(cond) EXPECT_TRUE(!(cond))

namespace {

void sampleTargetFunction() noexcept {}

struct HappyCtx {
    int calls = 0;
};

void happyCallback(void* raw) {
    auto* ctx = static_cast<HappyCtx*>(raw);
    ++ctx->calls;
}

#ifdef _MSC_VER
struct FaultTestCtx {
    int calls = 0;
    uintptr_t fakeTarget = 0x12345678ull;
};

void raiseAvCallback(void* raw) {
    auto* ctx = static_cast<FaultTestCtx*>(raw);
    ++ctx->calls;
    ULONG_PTR params[2] = {0u, static_cast<ULONG_PTR>(ctx->fakeTarget)};
    RaiseException(STATUS_ACCESS_VIOLATION, 0u, 2u, params);
}

struct LoggedEvent {
    int count = 0;
    uint32_t lastCode = 0u;
    bool sawTripped = false;
    bool hasModule = false;
};

LoggedEvent g_logged{};

void onTestFaultLog(const char* /*site*/, const edpe::FaultLocation& loc, bool nowTripped) {
    ++g_logged.count;
    g_logged.lastCode = loc.exceptionCode;
    if (nowTripped) {
        g_logged.sawTripped = true;
    }
    if (loc.moduleName[0] != '\0' && std::strcmp(loc.moduleName, "<unknown>") != 0) {
        g_logged.hasModule = true;
    }
}
#endif

} // namespace

int main() {
    // 1. Session-wide FaultBudget (windowMs == 0): 1..N-1 faults do not trip; N-th trips.
    {
        edpe::FaultBudget budget("test_session", 4u, 0u);
        edpe::FaultLocation loc{};
        loc.exceptionCode = 0xC0000005u;

        EXPECT_FALSE(budget.isTripped());
        EXPECT_TRUE(budget.faultCount() == 0u);
        EXPECT_TRUE(budget.consumeFirstLogFlag());
        EXPECT_FALSE(budget.consumeFirstLogFlag());

        EXPECT_FALSE(budget.recordFault(loc, 100u));
        EXPECT_FALSE(budget.isTripped());
        EXPECT_TRUE(budget.faultCount() == 1u);

        EXPECT_FALSE(budget.recordFault(loc, 200u));
        EXPECT_FALSE(budget.recordFault(loc, 300u));
        EXPECT_FALSE(budget.isTripped());
        EXPECT_TRUE(budget.faultCount() == 3u);

        EXPECT_TRUE(budget.recordFault(loc, 400u));
        EXPECT_TRUE(budget.isTripped());
        EXPECT_TRUE(budget.faultCount() == 4u);

        // reset() restores clean state including first-log flag.
        budget.reset();
        EXPECT_FALSE(budget.isTripped());
        EXPECT_TRUE(budget.faultCount() == 0u);
        EXPECT_TRUE(budget.consumeFirstLogFlag());
        EXPECT_FALSE(budget.consumeFirstLogFlag());
    }

    // 2. Sliding-window FaultBudget (windowMs = 5000): stale faults expire; N faults within window trip.
    {
        edpe::FaultBudget budget("test_window", 3u, 5000u);
        edpe::FaultLocation loc{};
        loc.exceptionCode = 0xC0000005u;

        EXPECT_FALSE(budget.recordFault(loc, 1000u));
        EXPECT_FALSE(budget.recordFault(loc, 2000u));
        // Third fault arrives after 1000ms and 2000ms have expired (> 5000ms window).
        EXPECT_FALSE(budget.recordFault(loc, 8000u));
        EXPECT_FALSE(budget.isTripped());

        // Two more faults inside [8000, 13000] bring recent count to 3 -> trip.
        EXPECT_FALSE(budget.recordFault(loc, 9000u));
        EXPECT_TRUE(budget.recordFault(loc, 10500u));
        EXPECT_TRUE(budget.isTripped());
        EXPECT_TRUE(budget.faultCount() == 5u);
    }

    // 3. resolveFaultLocation + formatting.
    {
        const auto nullLoc = edpe::resolveFaultLocation(0xC0000005u, nullptr, true, 0u, 0x10ull);
        EXPECT_TRUE(std::strcmp(nullLoc.moduleName, "<unknown>") == 0);
        EXPECT_TRUE(nullLoc.moduleOffset == 0u);
        EXPECT_TRUE(nullLoc.hasAccessInfo);
        EXPECT_TRUE(nullLoc.targetAddr == 0x10ull);

        wchar_t msg[256]{};
        edpe::formatFaultBudgetMessage(msg, 256u, "test_site", nullLoc, 1u, 4u, false);
        EXPECT_TRUE(std::wcsstr(msg, L"site=test_site") != nullptr);
        EXPECT_TRUE(std::wcsstr(msg, L"code=0xC0000005") != nullptr);
        EXPECT_TRUE(std::wcsstr(msg, L"av=read@0x10") != nullptr);

#ifdef _WIN32
        const auto selfLoc = edpe::resolveFaultLocation(
            0xC0000005u,
            reinterpret_cast<const void*>(&sampleTargetFunction),
            false,
            0u,
            0u);
        EXPECT_TRUE(selfLoc.moduleOffset > 0u);
        EXPECT_TRUE(std::strcmp(selfLoc.moduleName, "<unknown>") != 0);
        EXPECT_TRUE(std::strstr(selfLoc.moduleName, ".exe") != nullptr ||
                    std::strstr(selfLoc.moduleName, ".EXE") != nullptr);
        // Ensure basename only (no directory separators).
        EXPECT_TRUE(std::strchr(selfLoc.moduleName, '\\') == nullptr);
        EXPECT_TRUE(std::strchr(selfLoc.moduleName, '/') == nullptr);
#else
        (void)&sampleTargetFunction;
#endif
    }

    // 4. runWithSehBudget happy path.
    {
        edpe::FaultBudget budget("happy_site", 3u, 0u);
        HappyCtx ctx{};
        EXPECT_TRUE(edpe::runWithSehBudget(budget, &happyCallback, &ctx, nullptr));
        EXPECT_TRUE(ctx.calls == 1);
        EXPECT_TRUE(budget.faultCount() == 0u);
        EXPECT_FALSE(budget.isTripped());
    }

    // 5. Real Windows MSVC SEH interception and stand-down.
#ifdef _MSC_VER
    {
        g_logged = LoggedEvent{};
        edpe::FaultBudget budget("seh_av_site", 3u, 0u);
        FaultTestCtx ctx{};

        EXPECT_FALSE(edpe::runWithSehBudget(budget, &raiseAvCallback, &ctx, &onTestFaultLog));
        EXPECT_TRUE(ctx.calls == 1);
        EXPECT_TRUE(budget.faultCount() == 1u);
        EXPECT_FALSE(budget.isTripped());
        EXPECT_TRUE(g_logged.count == 1);
        EXPECT_TRUE(g_logged.lastCode == EXCEPTION_ACCESS_VIOLATION);
        EXPECT_TRUE(g_logged.hasModule);
        EXPECT_FALSE(g_logged.sawTripped);

        // Second fault: still below limit, no duplicate log.
        EXPECT_FALSE(edpe::runWithSehBudget(budget, &raiseAvCallback, &ctx, &onTestFaultLog));
        EXPECT_TRUE(ctx.calls == 2);
        EXPECT_TRUE(budget.faultCount() == 2u);
        EXPECT_FALSE(budget.isTripped());
        EXPECT_TRUE(g_logged.count == 1);

        // Third fault: reaches limit -> trips and logs final stand-down once.
        EXPECT_FALSE(edpe::runWithSehBudget(budget, &raiseAvCallback, &ctx, &onTestFaultLog));
        EXPECT_TRUE(ctx.calls == 3);
        EXPECT_TRUE(budget.faultCount() == 3u);
        EXPECT_TRUE(budget.isTripped());
        EXPECT_TRUE(g_logged.count == 2);
        EXPECT_TRUE(g_logged.sawTripped);

        // Fourth call: budget is tripped -> callback is NOT invoked at all (fail-open).
        EXPECT_FALSE(edpe::runWithSehBudget(budget, &raiseAvCallback, &ctx, &onTestFaultLog));
        EXPECT_TRUE(ctx.calls == 3);
        EXPECT_TRUE(budget.faultCount() == 3u);
        EXPECT_TRUE(g_logged.count == 2);
    }
#endif

    std::cout << "All fault_budget checks passed successfully\n";
    return 0;
}
