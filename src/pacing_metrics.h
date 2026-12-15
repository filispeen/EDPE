#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <functional>

namespace edpe {

// Fixed-width telemetry string formatters so numeric value changes (e.g. 8.2 <-> 10.2)
// never alter Performance HUD column widths or trigger horizontal jitter.
inline void formatPacingDetailLine(char* buf, size_t bufSize, float low01Fps, float p99Ms, float jitterMs) {
    if (!buf || bufSize == 0) return;
    std::snprintf(buf, bufSize, "0.1%% %5.1f | p99 %5.1f | Jit %5.2fms",
        (std::max)(0.0f, low01Fps),
        (std::max)(0.0f, p99Ms),
        (std::max)(0.0f, jitterMs));
}

inline void formatDriverLatencyLine(char* buf, size_t bufSize, float simMs, float queueMs, float gpuMs) {
    if (!buf || bufSize == 0) return;
    std::snprintf(buf, bufSize, "Sim %4.1f | Q %4.1f | GPU %4.1f ms",
        (std::max)(0.0f, simMs),
        (std::max)(0.0f, queueMs),
        (std::max)(0.0f, gpuMs));
}

struct PacingMetricsSummary {
    float zeroPointOnePercentLowFps = 0.0f;
    float p99FrametimeMs = 0.0f;
    float jitterMs = 0.0f;
    size_t sampleCount = 0;
    bool valid = false;
};

// Fixed-capacity (1000-sample) ring buffer computing 0.1% Low FPS, p99 frametime,
// and median absolute deviation (MAD) jitter with zero heap allocations.
class PacingMetricsRing {
public:
    static constexpr size_t kCapacity = 1000;
    static constexpr size_t kMinSamples = 5;

    void reset() {
        writeIndex_ = 0;
        count_ = 0;
    }

    void push(float frametimeMs) {
        if (!std::isfinite(frametimeMs) || frametimeMs <= 0.5f || frametimeMs >= 1000.0f) {
            return;
        }
        ring_[writeIndex_] = frametimeMs;
        writeIndex_ = (writeIndex_ + 1) % kCapacity;
        if (count_ < kCapacity) {
            ++count_;
        }
    }

    size_t size() const { return count_; }

    PacingMetricsSummary compute(float currentAvgFps = 0.0f) const {
        PacingMetricsSummary summary{};
        summary.sampleCount = count_;
        if (count_ < kMinSamples) {
            summary.zeroPointOnePercentLowFps = currentAvgFps;
            return summary;
        }

        const size_t startIndex = (count_ < kCapacity) ? 0 : writeIndex_;
        for (size_t i = 0; i < count_; ++i) {
            scratch_[i] = ring_[(startIndex + i) % kCapacity];
        }

        // 1. 0.1% Low FPS: average of slowest ceil(n * 0.001) samples (at least 1).
        const size_t numSlowest = (std::max)(size_t(1), static_cast<size_t>(std::ceil(static_cast<double>(count_) * 0.001)));
        std::nth_element(
            scratch_.begin(),
            scratch_.begin() + static_cast<std::ptrdiff_t>(numSlowest - 1),
            scratch_.begin() + static_cast<std::ptrdiff_t>(count_),
            std::greater<float>());

        double sumSlowest = 0.0;
        for (size_t i = 0; i < numSlowest; ++i) {
            sumSlowest += static_cast<double>(scratch_[i]);
        }
        const double avgSlowestMs = sumSlowest / static_cast<double>(numSlowest);
        if (avgSlowestMs > 0.001) {
            const float low01 = static_cast<float>(1000.0 / avgSlowestMs);
            summary.zeroPointOnePercentLowFps = (currentAvgFps > 0.0f) ? (std::min)(currentAvgFps, low01) : low01;
        } else {
            summary.zeroPointOnePercentLowFps = currentAvgFps;
        }

        // 2. p99 frametime (ms): 99th percentile in ascending order.
        const size_t p99Rank = (std::max)(size_t(1), static_cast<size_t>(std::ceil(static_cast<double>(count_) * 0.99)));
        const size_t p99Index = (std::min)(count_ - 1, p99Rank - 1);
        std::nth_element(
            scratch_.begin(),
            scratch_.begin() + static_cast<std::ptrdiff_t>(p99Index),
            scratch_.begin() + static_cast<std::ptrdiff_t>(count_));
        summary.p99FrametimeMs = scratch_[p99Index];

        // 3. Frametime jitter: Median Absolute Deviation (MAD) around median frametime.
        const size_t midIndex = count_ / 2;
        std::nth_element(
            scratch_.begin(),
            scratch_.begin() + static_cast<std::ptrdiff_t>(midIndex),
            scratch_.begin() + static_cast<std::ptrdiff_t>(count_));
        const float medianMs = scratch_[midIndex];
        for (size_t i = 0; i < count_; ++i) {
            scratch_[i] = std::fabs(scratch_[i] - medianMs);
        }
        std::nth_element(
            scratch_.begin(),
            scratch_.begin() + static_cast<std::ptrdiff_t>(midIndex),
            scratch_.begin() + static_cast<std::ptrdiff_t>(count_));
        summary.jitterMs = scratch_[midIndex];
        summary.valid = true;
        return summary;
    }

private:
    std::array<float, kCapacity> ring_{};
    mutable std::array<float, kCapacity> scratch_{};
    size_t writeIndex_ = 0;
    size_t count_ = 0;
};

} // namespace edpe
