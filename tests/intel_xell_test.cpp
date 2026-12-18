#include "intel_xell_backend.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <vector>

namespace {

int gFailures = 0;

void check(bool cond, const char* expr, int line) {
    if (!cond) {
        std::fprintf(stderr, "FAIL line %d: %s\n", line, expr);
        ++gFailures;
    }
}

#define CHECK(expr) check((expr), #expr, __LINE__)

struct MockXeLLState {
    int createCalls = 0;
    int destroyCalls = 0;
    int setSleepModeCalls = 0;
    int sleepCalls = 0;
    int markerCalls = 0;
    int getReportsCalls = 0;

    int32_t nextCreateRc = 0;
    int32_t nextSetSleepModeRc = 0;
    int32_t nextGetReportsRc = 0;

    void* handleToken = reinterpret_cast<void*>(0x12345678ULL);
    uint32_t lastMinIntervalUs = 999999u;
    bool lastLowLatency = false;
    bool lastBoost = false;
    uint32_t lastSleepFrameId = 0;
    std::vector<uint32_t> markerTypes;
    std::vector<uint32_t> markerFrameIds;
    edpe::XeLLFrameReportSample reports[64]{};

    static int32_t createContext(void* ctx, ID3D12Device* dev12, void** outHandle) {
        auto* s = static_cast<MockXeLLState*>(ctx);
        ++s->createCalls;
        if (!dev12) return -1;
        if (s->nextCreateRc == 0 && outHandle) {
            *outHandle = s->handleToken;
        }
        return s->nextCreateRc;
    }

    static int32_t destroyContext(void* ctx, void* handle) {
        auto* s = static_cast<MockXeLLState*>(ctx);
        if (handle == s->handleToken) {
            ++s->destroyCalls;
        }
        return 0;
    }

    static int32_t setSleepMode(void* ctx, void* /*handle*/,
                                uint32_t minIntervalUs, bool lowLatency, bool boost) {
        auto* s = static_cast<MockXeLLState*>(ctx);
        ++s->setSleepModeCalls;
        s->lastMinIntervalUs = minIntervalUs;
        s->lastLowLatency = lowLatency;
        s->lastBoost = boost;
        return s->nextSetSleepModeRc;
    }

    static int32_t sleep(void* ctx, void* /*handle*/, uint32_t frameId) {
        auto* s = static_cast<MockXeLLState*>(ctx);
        ++s->sleepCalls;
        s->lastSleepFrameId = frameId;
        return 0;
    }

    static int32_t addMarkerData(void* ctx, void* /*handle*/, uint32_t frameId, uint32_t markerType) {
        auto* s = static_cast<MockXeLLState*>(ctx);
        ++s->markerCalls;
        s->markerFrameIds.push_back(frameId);
        s->markerTypes.push_back(markerType);
        return 0;
    }

    static int32_t getFramesReports(void* ctx, void* /*handle*/, edpe::XeLLFrameReportSample* out64) {
        auto* s = static_cast<MockXeLLState*>(ctx);
        ++s->getReportsCalls;
        if (s->nextGetReportsRc == 0 && out64) {
            std::memcpy(out64, s->reports, sizeof(s->reports));
        }
        return s->nextGetReportsRc;
    }

    edpe::IntelXeLLOps ops() {
        edpe::IntelXeLLOps o{};
        o.ctx = this;
        o.createContext = &createContext;
        o.destroyContext = &destroyContext;
        o.setSleepMode = &setSleepMode;
        o.sleep = &sleep;
        o.addMarkerData = &addMarkerData;
        o.getFramesReports = &getFramesReports;
        return o;
    }
};

void testD3D12OnlyGate() {
    MockXeLLState st;
    edpe::IntelXeLLBackend backend(st.ops());
    auto* fakeD3d11 = reinterpret_cast<ID3D11Device*>(0x1000ULL);

    CHECK(backend.kind() == edpe::LatencyBackendKind::IntelXeLLD3D12);
    CHECK(!backend.initialize(fakeD3d11, nullptr));
    CHECK(!backend.isAvailable());
    CHECK(!backend.isActive());
    CHECK(st.createCalls == 0);
    CHECK(backend.unavailableReason() != nullptr);
    CHECK(std::wcsstr(backend.unavailableReason(), L"D3D12") != nullptr);

    // Ensure calls after failed init are safe no-ops.
    backend.configure(edpe::LatencyMode::On, 0.0f, true);
    backend.sleep(1);
    backend.setMarker(edpe::LatencyMarker::PresentStart, 1);
    CHECK(st.setSleepModeCalls == 0);
    CHECK(st.sleepCalls == 0);
    CHECK(st.markerCalls == 0);
}

void testCreateContextFailureFailsOpen() {
    MockXeLLState st;
    st.nextCreateRc = -42;
    edpe::IntelXeLLBackend backend(st.ops());
    auto* fakeD3d12 = reinterpret_cast<ID3D12Device*>(0x2000ULL);

    CHECK(!backend.initialize(nullptr, fakeD3d12));
    CHECK(!backend.isAvailable());
    CHECK(st.createCalls == 1);
    CHECK(std::wcsstr(backend.unavailableReason(), L"-42") != nullptr);
}

void testHappyPathConfigureSleepMarkersAndTelemetry() {
    MockXeLLState st;
    // Populate a valid nanosecond report (frame 42):
    // sim = 2.0 ms, submit = 1.5 ms, present = 1.0 ms, total = 8.5 ms -> gpu = 5.0 ms.
    st.reports[0].frameId = 41;
    st.reports[0].simStartNs = 1'000'000'000ULL;
    st.reports[0].presentEndNs = 1'005'000'000ULL;

    st.reports[1].frameId = 42;
    st.reports[1].simStartNs = 2'000'000'000ULL;
    st.reports[1].simEndNs = 2'002'000'000ULL;
    st.reports[1].renderSubmitStartNs = 2'002'500'000ULL;
    st.reports[1].renderSubmitEndNs = 2'004'000'000ULL;
    st.reports[1].presentStartNs = 2'007'500'000ULL;
    st.reports[1].presentEndNs = 2'008'500'000ULL;

    auto* fakeD3d12 = reinterpret_cast<ID3D12Device*>(0x2000ULL);
    {
        edpe::IntelXeLLBackend backend(st.ops());
        CHECK(backend.initialize(nullptr, fakeD3d12));
        CHECK(backend.isAvailable());
        CHECK(!backend.isActive());

        // FG-coupled mode: maxFpsCap = 0 -> minimumIntervalUs = 0.
        backend.configure(edpe::LatencyMode::On, 0.0f, true);
        CHECK(backend.isActive());
        CHECK(st.setSleepModeCalls == 1);
        CHECK(st.lastMinIntervalUs == 0u);
        CHECK(st.lastLowLatency);
        CHECK(!st.lastBoost);

        // Redundant configure should deduplicate.
        backend.configure(edpe::LatencyMode::On, 0.0f, true);
        CHECK(st.setSleepModeCalls == 1);

        // Markers + sleep.
        backend.setMarker(edpe::LatencyMarker::PresentStart, 100ULL);
        backend.setMarker(edpe::LatencyMarker::PresentEnd, 100ULL);
        backend.sleep(101ULL);
        backend.setMarker(edpe::LatencyMarker::SimulationStart, 101ULL);
        CHECK(st.sleepCalls == 1);
        CHECK(st.lastSleepFrameId == 101u);
        CHECK(st.markerCalls == 3);
        CHECK(st.getReportsCalls == 1);

        const edpe::LatencyTelemetry tel = backend.queryTelemetry();
        CHECK(tel.active);
        CHECK(tel.activeBackend == edpe::LatencyBackendKind::IntelXeLLD3D12);
        CHECK(tel.activeMode == edpe::LatencyMode::On);
        CHECK(tel.hasDriverTimingBreakdown);
        CHECK(std::fabs(tel.totalPipelineLatencyMs - 8.5f) < 0.01f);
        CHECK(std::fabs(tel.simulationMs - 2.0f) < 0.01f);
        CHECK(std::fabs(tel.renderSubmitMs - 1.5f) < 0.01f);
        CHECK(std::fabs(tel.driverQueueMs - 1.0f) < 0.01f);
        CHECK(std::fabs(tel.gpuRenderMs - 5.0f) < 0.01f);

        // OnBoost with explicit FPS cap.
        backend.configure(edpe::LatencyMode::OnBoost, 60.0f, false);
        CHECK(st.setSleepModeCalls == 2);
        CHECK(st.lastMinIntervalUs == 16667u);
        CHECK(st.lastLowLatency);
        CHECK(st.lastBoost);

        // Turn Off -> markers/sleep become no-ops.
        backend.configure(edpe::LatencyMode::Off, 0.0f, false);
        CHECK(!backend.isActive());
        backend.sleep(102ULL);
        backend.setMarker(edpe::LatencyMarker::InputSample, 102ULL);
        CHECK(st.sleepCalls == 1);
        CHECK(st.markerCalls == 3);
    }
    // Destructor calls destroyContext once.
    CHECK(st.destroyCalls == 1);
}

void testParseXeLLReportsRejectsCorruptAndWrappedTimestamps() {
    edpe::XeLLFrameReportSample bad[3]{};
    // 0: frameId == 0
    bad[0].frameId = 0;
    bad[0].simStartNs = 1'000'000ULL;
    bad[0].presentEndNs = 5'000'000ULL;
    // 1: reversed/wrapped timestamp
    bad[1].frameId = 10;
    bad[1].simStartNs = 9'000'000ULL;
    bad[1].presentEndNs = 5'000'000ULL;
    // 2: implausibly large delta (> 10 s)
    bad[2].frameId = 11;
    bad[2].simStartNs = 1'000'000ULL;
    bad[2].presentEndNs = 20'000'000'000ULL;

    edpe::LatencyTelemetry out{};
    CHECK(!edpe::parseXeLLFrameReports(bad, 3, out));
    CHECK(!out.hasDriverTimingBreakdown);
    CHECK(!edpe::parseXeLLFrameReports(nullptr, 0, out));
}

void testAbandonForProcessExitSkipsDestroyAndCalls() {
    MockXeLLState st;
    auto* fakeD3d12 = reinterpret_cast<ID3D12Device*>(0x3000ULL);
    {
        edpe::IntelXeLLBackend backend(st.ops());
        CHECK(backend.initialize(nullptr, fakeD3d12));
        backend.configure(edpe::LatencyMode::On, 0.0f, true);
        CHECK(backend.isActive());

        backend.abandonForProcessExit();
        CHECK(!backend.isAvailable());
        CHECK(!backend.isActive());

        backend.configure(edpe::LatencyMode::Off, 0.0f, false);
        backend.sleep(5ULL);
        backend.setMarker(edpe::LatencyMarker::PresentStart, 5ULL);
        backend.shutdown();
    }
    CHECK(st.destroyCalls == 0);
    CHECK(st.sleepCalls == 0);
    CHECK(st.markerCalls == 0);
}

} // namespace

int main() {
    testD3D12OnlyGate();
    testCreateContextFailureFailsOpen();
    testHappyPathConfigureSleepMarkersAndTelemetry();
    testParseXeLLReportsRejectsCorruptAndWrappedTimestamps();
    testAbandonForProcessExitSkipsDestroyAndCalls();

    if (gFailures != 0) {
        std::fprintf(stderr, "intel_xell_test: %d failure(s)\n", gFailures);
        return 1;
    }
    std::printf("intel_xell_test: ALL PASSED\n");
    return 0;
}
