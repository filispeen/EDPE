#pragma once

#include "latency_backend.h"

#include <atomic>
#include <cstddef>
#include <cstdint>

#if defined(_MSC_VER)
#include <intrin.h>
#endif

namespace edpe {

// Pure C++ mirror of sl::ReflexReport timestamps (all in microseconds) so telemetry parsing
// is completely decoupled from Streamline SDK headers and directly unit-testable.
struct SlReflexFrameReportSample {
    uint64_t frameID = 0;
    uint64_t inputSampleTime = 0;
    uint64_t simStartTime = 0;
    uint64_t simEndTime = 0;
    uint64_t renderSubmitStartTime = 0;
    uint64_t renderSubmitEndTime = 0;
    uint64_t presentStartTime = 0;
    uint64_t presentEndTime = 0;
    uint64_t driverStartTime = 0;
    uint64_t driverEndTime = 0;
    uint64_t osRenderQueueStartTime = 0;
    uint64_t osRenderQueueEndTime = 0;
    uint64_t gpuRenderStartTime = 0;
    uint64_t gpuRenderEndTime = 0;
    uint32_t gpuActiveRenderTimeUs = 0;
    uint32_t gpuFrameTimeUs = 0;
};

namespace detail {

inline float safeMicrosDeltaMs(uint64_t startUs, uint64_t endUs) {
    // Reject missing, reversed/wrapped, or implausibly large (> 10 s) deltas.
    constexpr uint64_t kMaxPlausibleDeltaUs = 10'000'000ULL;
    if (startUs == 0 || endUs <= startUs) {
        return 0.0f;
    }
    const uint64_t delta = endUs - startUs;
    if (delta > kMaxPlausibleDeltaUs) {
        return 0.0f;
    }
    return static_cast<float>(delta) / 1000.0f;
}

inline void cpuRelaxPause() {
#if defined(_MSC_VER) && (defined(_M_X64) || defined(_M_IX86))
    _mm_pause();
#elif defined(__x86_64__) || defined(__i386__)
    __builtin_ia32_pause();
#endif
}

} // namespace detail

// Parses a Streamline sl::ReflexState::frameReport[64] ring into unified LatencyTelemetry.
// Selects the latest completed frame (highest frameID with valid monotonic timestamps) and
// guards against zero/uninitialized entries, uint64 wrap-around, and non-monotonic spikes.
inline bool parseStreamlineReflexTelemetry(const SlReflexFrameReportSample* reports,
                                           size_t count,
                                           bool latencyReportAvailable,
                                           LatencyTelemetry& outTelemetry) {
    outTelemetry.hasDriverTimingBreakdown = false;
    outTelemetry.totalPipelineLatencyMs = 0.0f;
    outTelemetry.simulationMs = 0.0f;
    outTelemetry.renderSubmitMs = 0.0f;
    outTelemetry.driverQueueMs = 0.0f;
    outTelemetry.gpuRenderMs = 0.0f;

    if (!latencyReportAvailable || !reports || count == 0) {
        return false;
    }

    const SlReflexFrameReportSample* best = nullptr;
    for (size_t i = 0; i < count; ++i) {
        const auto& r = reports[i];
        if (r.frameID == 0 || r.simStartTime == 0 || r.gpuRenderEndTime <= r.simStartTime) {
            continue;
        }
        const float totalMs = detail::safeMicrosDeltaMs(r.simStartTime, r.gpuRenderEndTime);
        if (totalMs <= 0.0f) {
            continue;
        }
        if (!best || r.frameID > best->frameID) {
            best = &r;
        }
    }

    if (!best) {
        return false;
    }

    const float simMs = detail::safeMicrosDeltaMs(best->simStartTime, best->simEndTime);
    const float submitMs = detail::safeMicrosDeltaMs(best->renderSubmitStartTime, best->renderSubmitEndTime);
    const float driverMs = detail::safeMicrosDeltaMs(best->driverStartTime, best->driverEndTime);
    const float osQueueMs = detail::safeMicrosDeltaMs(best->osRenderQueueStartTime, best->osRenderQueueEndTime);
    float gpuMs = detail::safeMicrosDeltaMs(best->gpuRenderStartTime, best->gpuRenderEndTime);
    if (gpuMs <= 0.0f && best->gpuActiveRenderTimeUs > 0 && best->gpuActiveRenderTimeUs <= 10'000'000u) {
        gpuMs = static_cast<float>(best->gpuActiveRenderTimeUs) / 1000.0f;
    }

    const float totalMs = detail::safeMicrosDeltaMs(best->simStartTime, best->gpuRenderEndTime);
    if (totalMs <= 0.0f) {
        return false;
    }

    outTelemetry.hasDriverTimingBreakdown = true;
    outTelemetry.totalPipelineLatencyMs = totalMs;
    outTelemetry.simulationMs = simMs;
    outTelemetry.renderSubmitMs = submitMs;
    outTelemetry.driverQueueMs = (osQueueMs > 0.0f) ? osQueueMs : driverMs;
    outTelemetry.gpuRenderMs = gpuMs;
    return true;
}

// Lock-free atomic gate for off-thread Streamline PCL eInputSample dispatch.
// Guarantees:
// - Never acquires a mutex on the input/WndProc thread (zero lock-order inversion risk).
// - Deduplicates to at most 1 eInputSample emission per frameId.
// - beginTeardown() atomically closes the gate and waits for all in-flight calls to finish
//   before Streamline tokens/resources are released.
// - abandonForProcessExit() closes the gate immediately without spinning.
class SlInputSampleGate {
public:
    void arm() {
        lastSampledFrameId_.store(0, std::memory_order_release);
        clearToken();
        shuttingDown_.store(false, std::memory_order_seq_cst);
    }

    void publishToken(void* token, uint64_t frameId) {
        if (shuttingDown_.load(std::memory_order_acquire)) {
            return;
        }
        // Single-writer seqlock (present thread only): odd seq means write in progress.
        const uint64_t s = seq_.load(std::memory_order_relaxed);
        seq_.store(s + 1, std::memory_order_release);
        activeToken_.store((token && frameId != 0) ? token : nullptr, std::memory_order_relaxed);
        activeFrameId_.store((token && frameId != 0) ? frameId : 0, std::memory_order_relaxed);
        seq_.store(s + 2, std::memory_order_release);
    }

    void clearToken() {
        const uint64_t s = seq_.load(std::memory_order_relaxed);
        seq_.store(s + 1, std::memory_order_release);
        activeToken_.store(nullptr, std::memory_order_relaxed);
        activeFrameId_.store(0, std::memory_order_relaxed);
        seq_.store(s + 2, std::memory_order_release);
    }

    void beginTeardown() {
        shuttingDown_.store(true, std::memory_order_seq_cst);
        clearToken();
        while (inFlight_.load(std::memory_order_acquire) > 0) {
            detail::cpuRelaxPause();
        }
    }

    void abandonForProcessExit() {
        shuttingDown_.store(true, std::memory_order_seq_cst);
        activeToken_.store(nullptr, std::memory_order_relaxed);
        activeFrameId_.store(0, std::memory_order_relaxed);
    }

    // Invokes fn(token, frameId) at most once per frameId while holding an in-flight guard.
    // Returns true if fn was invoked.
    template <typename Fn>
    bool dispatchOncePerFrame(Fn&& fn) {
        inFlight_.fetch_add(1, std::memory_order_seq_cst);
        bool dispatched = false;
        if (!shuttingDown_.load(std::memory_order_seq_cst)) {
            void* tok = nullptr;
            uint64_t fid = 0;
            // Bounded non-blocking seqlock snapshot (at most 3 tries so input thread never stalls).
            for (int attempt = 0; attempt < 3; ++attempt) {
                const uint64_t s0 = seq_.load(std::memory_order_acquire);
                if (s0 & 1u) {
                    detail::cpuRelaxPause();
                    continue;
                }
                void* t = activeToken_.load(std::memory_order_relaxed);
                const uint64_t f = activeFrameId_.load(std::memory_order_relaxed);
                std::atomic_thread_fence(std::memory_order_acquire);
                if (seq_.load(std::memory_order_relaxed) == s0) {
                    tok = t;
                    fid = f;
                    break;
                }
            }
            if (tok && fid != 0) {
                uint64_t prev = lastSampledFrameId_.load(std::memory_order_acquire);
                while (prev < fid) {
                    if (lastSampledFrameId_.compare_exchange_weak(
                            prev, fid, std::memory_order_acq_rel, std::memory_order_acquire)) {
                        fn(tok, fid);
                        dispatched = true;
                        break;
                    }
                }
            }
        }
        inFlight_.fetch_sub(1, std::memory_order_release);
        return dispatched;
    }

    uint32_t inFlightCount() const {
        return inFlight_.load(std::memory_order_acquire);
    }

private:
    std::atomic<bool> shuttingDown_{true};
    std::atomic<uint32_t> inFlight_{0};
    std::atomic<uint64_t> seq_{0};
    std::atomic<void*> activeToken_{nullptr};
    std::atomic<uint64_t> activeFrameId_{0};
    std::atomic<uint64_t> lastSampledFrameId_{0};
};

} // namespace edpe
