#include "sl_reflex_telemetry.h"
#include "latency_manager.h"

#include <atomic>
#include <cmath>
#include <cstdio>
#include <thread>
#include <vector>

using namespace edpe;

namespace {

int fail(int code, const char* msg) {
    std::fprintf(stderr, "sl_pcl_telemetry_test FAIL (%d): %s\n", code, msg);
    return code;
}

bool approxEq(float a, float b, float eps = 0.02f) {
    return std::fabs(a - b) <= eps;
}

} // namespace

int main() {
    // 1. Empty / unavailable / null report handling.
    {
        LatencyTelemetry tel{};
        tel.hasDriverTimingBreakdown = true;
        if (parseStreamlineReflexTelemetry(nullptr, 64, true, tel) || tel.hasDriverTimingBreakdown) {
            return fail(1, "Null report array must clear hasDriverTimingBreakdown");
        }
        SlReflexFrameReportSample empty[4]{};
        if (parseStreamlineReflexTelemetry(empty, 4, false, tel) || tel.hasDriverTimingBreakdown) {
            return fail(2, "latencyReportAvailable=false must return false");
        }
        if (parseStreamlineReflexTelemetry(empty, 4, true, tel) || tel.hasDriverTimingBreakdown) {
            return fail(3, "All-zero reports must return false");
        }
    }

    // 2. Non-monotonic / wrapped / implausible (>10s) timestamps rejected.
    {
        SlReflexFrameReportSample bad[3]{};
        // Reversed timestamps
        bad[0].frameID = 10;
        bad[0].simStartTime = 50000;
        bad[0].gpuRenderEndTime = 40000;
        // Implausibly large wrap-around delta (>10s)
        bad[1].frameID = 11;
        bad[1].simStartTime = 1000;
        bad[1].gpuRenderEndTime = 1000 + 20'000'000ULL;
        // Zero frameID
        bad[2].frameID = 0;
        bad[2].simStartTime = 1000;
        bad[2].gpuRenderEndTime = 15000;

        LatencyTelemetry tel{};
        if (parseStreamlineReflexTelemetry(bad, 3, true, tel) || tel.hasDriverTimingBreakdown) {
            return fail(4, "Corrupt/wrapped timestamps must be rejected");
        }
    }

    // 3. Ring-buffer selection of highest valid frameID and accurate ms breakdown.
    {
        SlReflexFrameReportSample ring[64]{};
        // Older valid frame at slot 60
        ring[60].frameID = 100;
        ring[60].simStartTime = 100000;
        ring[60].simEndTime = 103000;          // 3.0 ms
        ring[60].renderSubmitStartTime = 103000;
        ring[60].renderSubmitEndTime = 105000; // 2.0 ms
        ring[60].osRenderQueueStartTime = 105000;
        ring[60].osRenderQueueEndTime = 107500; // 2.5 ms
        ring[60].gpuRenderStartTime = 107500;
        ring[60].gpuRenderEndTime = 115000;    // 7.5 ms, total = 15.0 ms

        // Newest valid frame wrapped around to slot 3
        ring[3].frameID = 105;
        ring[3].simStartTime = 200000;
        ring[3].simEndTime = 202500;           // 2.5 ms
        ring[3].renderSubmitStartTime = 202500;
        ring[3].renderSubmitEndTime = 204000;  // 1.5 ms
        ring[3].osRenderQueueStartTime = 204000;
        ring[3].osRenderQueueEndTime = 205200; // 1.2 ms
        ring[3].gpuRenderStartTime = 205200;
        ring[3].gpuRenderEndTime = 211700;     // 6.5 ms, total = 11.7 ms

        // Incomplete future frame at slot 4 (gpuRenderEndTime == 0) must be skipped
        ring[4].frameID = 106;
        ring[4].simStartTime = 220000;
        ring[4].gpuRenderEndTime = 0;

        LatencyTelemetry tel{};
        if (!parseStreamlineReflexTelemetry(ring, 64, true, tel)) {
            return fail(5, "Valid ring buffer failed to parse");
        }
        if (!tel.hasDriverTimingBreakdown ||
            !approxEq(tel.simulationMs, 2.5f) ||
            !approxEq(tel.renderSubmitMs, 1.5f) ||
            !approxEq(tel.driverQueueMs, 1.2f) ||
            !approxEq(tel.gpuRenderMs, 6.5f) ||
            !approxEq(tel.totalPipelineLatencyMs, 11.7f)) {
            return fail(6, "Parsed Reflex telemetry breakdown values mismatch");
        }
    }

    // 4. Fallbacks: driverStart/End when osRenderQueue is 0, gpuActiveRenderTimeUs when gpuRenderStart is 0.
    {
        SlReflexFrameReportSample r{};
        r.frameID = 7;
        r.simStartTime = 10000;
        r.simEndTime = 11000;       // 1.0 ms
        r.driverStartTime = 11000;
        r.driverEndTime = 12800;    // 1.8 ms
        r.gpuRenderStartTime = 0;
        r.gpuRenderEndTime = 18000; // total 8.0 ms
        r.gpuActiveRenderTimeUs = 4200; // 4.2 ms

        LatencyTelemetry tel{};
        if (!parseStreamlineReflexTelemetry(&r, 1, true, tel)) {
            return fail(7, "Fallback timing parse failed");
        }
        if (!approxEq(tel.driverQueueMs, 1.8f) || !approxEq(tel.gpuRenderMs, 4.2f) ||
            !approxEq(tel.totalPipelineLatencyMs, 8.0f)) {
            return fail(8, "Fallback driverQueueMs/gpuRenderMs mismatch");
        }
    }

    // 5. SlInputSampleGate deduplication (1/frame), clearToken, and teardown drain.
    {
        SlInputSampleGate gate;
        int dummyTok1 = 1;
        int dummyTok2 = 2;
        int calls = 0;
        void* lastTok = nullptr;
        uint64_t lastFid = 0;

        // Disarmed by default -> must not dispatch.
        gate.publishToken(&dummyTok1, 1);
        if (gate.dispatchOncePerFrame([&](void* t, uint64_t f) { ++calls; lastTok = t; lastFid = f; })) {
            return fail(9, "Disarmed gate must not dispatch");
        }

        gate.arm();
        gate.publishToken(&dummyTok1, 10);
        if (!gate.dispatchOncePerFrame([&](void* t, uint64_t f) { ++calls; lastTok = t; lastFid = f; })) {
            return fail(10, "First dispatch for frame 10 must succeed");
        }
        if (calls != 1 || lastTok != &dummyTok1 || lastFid != 10) {
            return fail(11, "First dispatch passed wrong token/frameId");
        }
        // Duplicate call for same frame 10 -> must be deduplicated.
        if (gate.dispatchOncePerFrame([&](void* t, uint64_t f) { ++calls; lastTok = t; lastFid = f; })) {
            return fail(12, "Duplicate dispatch for same frameId must be suppressed");
        }
        if (calls != 1) return fail(13, "Duplicate dispatch incremented call count");

        // Advance to frame 11 -> must dispatch once.
        gate.publishToken(&dummyTok2, 11);
        if (!gate.dispatchOncePerFrame([&](void* t, uint64_t f) { ++calls; lastTok = t; lastFid = f; })) {
            return fail(14, "Dispatch for frame 11 must succeed");
        }
        if (calls != 2 || lastTok != &dummyTok2 || lastFid != 11) {
            return fail(15, "Frame 11 dispatch passed wrong token/frameId");
        }

        // clearToken suppresses dispatch.
        gate.clearToken();
        if (gate.dispatchOncePerFrame([&](void*, uint64_t) { ++calls; })) {
            return fail(16, "Cleared token must not dispatch");
        }

        // Multi-threaded stress test + teardown drain.
        std::atomic<uint64_t> totalDispatches{0};
        std::atomic<bool> stopReaders{false};
        std::atomic<bool> tornDown{false};
        std::atomic<bool> dispatchAfterTeardown{false};

        std::atomic<int> readyReaders{0};
        std::vector<std::thread> readers;
        for (int t = 0; t < 4; ++t) {
            readers.emplace_back([&]() {
                readyReaders.fetch_add(1, std::memory_order_release);
                while (!stopReaders.load(std::memory_order_acquire)) {
                    gate.dispatchOncePerFrame([&](void* tok, uint64_t fid) {
                        if (tornDown.load(std::memory_order_acquire)) {
                            dispatchAfterTeardown.store(true, std::memory_order_release);
                        }
                        if (tok != nullptr && fid > 0) {
                            totalDispatches.fetch_add(1, std::memory_order_relaxed);
                        }
                    });
                }
            });
        }

        while (readyReaders.load(std::memory_order_acquire) < 4) {
            std::this_thread::yield();
        }
        for (uint64_t fid = 20; fid < 220; ++fid) {
            gate.publishToken(&dummyTok1, fid);
            std::this_thread::yield();
        }
        gate.beginTeardown();
        tornDown.store(true, std::memory_order_release);
        std::this_thread::yield();
        stopReaders.store(true, std::memory_order_release);
        for (auto& th : readers) th.join();

        if (gate.inFlightCount() != 0) {
            return fail(17, "inFlightCount must be 0 after beginTeardown");
        }
        if (dispatchAfterTeardown.load(std::memory_order_acquire)) {
            return fail(18, "Callback fired after beginTeardown completed");
        }
        if (totalDispatches.load(std::memory_order_acquire) == 0 ||
            totalDispatches.load(std::memory_order_acquire) > 200) {
            return fail(19, "Multi-threaded deduplication violated (expected 1..200 dispatches)");
        }
    }

    // 6. LatencyManager external input sample routing (used by DLSS-G when standalone D3D11 is off).
    {
        LatencyManager mgr;
        std::atomic<int> extCalls{0};
        mgr.setExternalInputSampleHandler(
            [](void* ctx) {
                static_cast<std::atomic<int>*>(ctx)->fetch_add(1, std::memory_order_relaxed);
            },
            &extCalls);
        mgr.notifyInputSample();
        if (extCalls.load() != 1) {
            return fail(20, "LatencyManager did not route notifyInputSample to external handler");
        }
        mgr.clearExternalInputSampleHandler(false);
        mgr.notifyInputSample();
        if (extCalls.load() != 1) {
            return fail(21, "LatencyManager continued routing after clearExternalInputSampleHandler");
        }
    }

    std::printf("sl_pcl_telemetry_test: ALL PASSED\n");
    return 0;
}
