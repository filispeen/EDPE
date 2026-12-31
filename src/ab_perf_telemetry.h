#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <functional>

namespace edpe {

struct FrameWindowSummary {
    uint32_t sampleCount = 0u;
    uint32_t stutterCount25Ms = 0u;
    float avgMs = 0.0f;
    float avgFps = 0.0f;
    float medianMs = 0.0f;
    float p95Ms = 0.0f;
    float p99Ms = 0.0f;
    float maxMs = 0.0f;
    float madJitterMs = 0.0f;
    float onePercentLowFps = 0.0f;
    float zeroPointOnePercentLowFps = 0.0f;
    bool valid = false;
};

// Fixed-capacity non-overlapping frame-time accumulator (zero heap allocations).
// Intended for periodic 300-frame A/B performance logging in edpe.log.
class FrameWindowAccumulator {
public:
    static constexpr size_t kCapacity = 300u;
    static constexpr size_t kMinSamples = 5u;
    static constexpr float kStutterThresholdMs = 25.0f;
    static constexpr float kMinValidMs = 0.5f;
    static constexpr float kMaxValidMs = 1000.0f;

    void push(float frametimeMs) noexcept {
        if (!std::isfinite(frametimeMs) || frametimeMs <= kMinValidMs || frametimeMs >= kMaxValidMs) {
            return;
        }
        if (count_ >= kCapacity) {
            return;
        }
        samples_[count_] = frametimeMs;
        ++count_;
        sumMs_ += static_cast<double>(frametimeMs);
        if (frametimeMs > maxMs_) {
            maxMs_ = frametimeMs;
        }
        if (frametimeMs >= kStutterThresholdMs) {
            ++stutterCount25Ms_;
        }
    }

    size_t count() const noexcept { return count_; }

    void reset() noexcept {
        count_ = 0u;
        sumMs_ = 0.0;
        maxMs_ = 0.0f;
        stutterCount25Ms_ = 0u;
    }

    FrameWindowSummary computeAndReset() noexcept {
        FrameWindowSummary out{};
        out.sampleCount = static_cast<uint32_t>(count_);
        out.stutterCount25Ms = stutterCount25Ms_;
        out.maxMs = maxMs_;

        if (count_ < kMinSamples) {
            reset();
            return out;
        }

        const size_t n = count_;
        const double avgMs = sumMs_ / static_cast<double>(n);
        out.avgMs = static_cast<float>(avgMs);
        out.avgFps = (avgMs > 0.001) ? static_cast<float>(1000.0 / avgMs) : 0.0f;

        for (size_t i = 0u; i < n; ++i) {
            scratch_[i] = samples_[i];
        }

        // 1% and 0.1% Low FPS: average of slowest ceil(n * pct) samples (at least 1).
        auto computeTailLowFps = [&](double frac) noexcept -> float {
            const size_t numSlowest = (std::max)(
                size_t(1u), static_cast<size_t>(std::ceil(static_cast<double>(n) * frac)));
            const size_t clampedSlowest = (std::min)(n, numSlowest);
            std::nth_element(
                scratch_.begin(),
                scratch_.begin() + static_cast<std::ptrdiff_t>(clampedSlowest - 1u),
                scratch_.begin() + static_cast<std::ptrdiff_t>(n),
                std::greater<float>());
            double slowSum = 0.0;
            for (size_t i = 0u; i < clampedSlowest; ++i) {
                slowSum += static_cast<double>(scratch_[i]);
            }
            const double slowAvg = slowSum / static_cast<double>(clampedSlowest);
            if (slowAvg <= 0.001) {
                return out.avgFps;
            }
            const float lowFps = static_cast<float>(1000.0 / slowAvg);
            return (out.avgFps > 0.0f) ? (std::min)(out.avgFps, lowFps) : lowFps;
        };

        out.onePercentLowFps = computeTailLowFps(0.01);
        out.zeroPointOnePercentLowFps = computeTailLowFps(0.001);

        // Ascending percentiles: p99, p95, and exact median (average of middle pair when n is even).
        const size_t p99Rank = (std::max)(size_t(1u), static_cast<size_t>(std::ceil(static_cast<double>(n) * 0.99)));
        const size_t p95Rank = (std::max)(size_t(1u), static_cast<size_t>(std::ceil(static_cast<double>(n) * 0.95)));
        const size_t p99Idx = (std::min)(n - 1u, p99Rank - 1u);
        const size_t p95Idx = (std::min)(n - 1u, p95Rank - 1u);
        const size_t midIdx = n / 2u;

        std::nth_element(
            scratch_.begin(),
            scratch_.begin() + static_cast<std::ptrdiff_t>(p99Idx),
            scratch_.begin() + static_cast<std::ptrdiff_t>(n));
        out.p99Ms = scratch_[p99Idx];

        if (p95Idx == p99Idx) {
            out.p95Ms = out.p99Ms;
        } else {
            std::nth_element(
                scratch_.begin(),
                scratch_.begin() + static_cast<std::ptrdiff_t>(p95Idx),
                scratch_.begin() + static_cast<std::ptrdiff_t>(p99Idx));
            out.p95Ms = scratch_[p95Idx];
        }

        if (midIdx <= p95Idx) {
            if (midIdx == p95Idx) {
                out.medianMs = out.p95Ms;
            } else {
                std::nth_element(
                    scratch_.begin(),
                    scratch_.begin() + static_cast<std::ptrdiff_t>(midIdx),
                    scratch_.begin() + static_cast<std::ptrdiff_t>(p95Idx));
                out.medianMs = scratch_[midIdx];
            }
        } else {
            std::nth_element(
                scratch_.begin() + static_cast<std::ptrdiff_t>(p95Idx + 1u),
                scratch_.begin() + static_cast<std::ptrdiff_t>(midIdx),
                scratch_.begin() + static_cast<std::ptrdiff_t>(n));
            out.medianMs = scratch_[midIdx];
        }

        if ((n & 1u) == 0u) {
            const float lowMid = *std::max_element(
                scratch_.begin(),
                scratch_.begin() + static_cast<std::ptrdiff_t>(midIdx));
            out.medianMs = 0.5f * (lowMid + out.medianMs);
        }

        // MAD jitter around exact median (exact even/odd median).
        for (size_t i = 0u; i < n; ++i) {
            scratch_[i] = std::fabs(scratch_[i] - out.medianMs);
        }
        std::nth_element(
            scratch_.begin(),
            scratch_.begin() + static_cast<std::ptrdiff_t>(midIdx),
            scratch_.begin() + static_cast<std::ptrdiff_t>(n));
        float mad = scratch_[midIdx];
        if ((n & 1u) == 0u) {
            const float lowMad = *std::max_element(
                scratch_.begin(),
                scratch_.begin() + static_cast<std::ptrdiff_t>(midIdx));
            mad = 0.5f * (lowMad + mad);
        }
        out.madJitterMs = mad;
        out.valid = true;

        reset();
        return out;
    }

private:
    std::array<float, kCapacity> samples_{};
    std::array<float, kCapacity> scratch_{};
    size_t count_ = 0u;
    double sumMs_ = 0.0;
    float maxMs_ = 0.0f;
    uint32_t stutterCount25Ms_ = 0u;
};

struct AbVramSnapshot {
    uint64_t localUsedBytes = 0u;
    uint64_t localBudgetBytes = 0u;
    bool localBudgetAvailable = false;
    uint64_t sharedUsedBytes = 0u;
    bool sharedAvailable = false;
};

struct AbOptWindowReport {
    uint32_t windowFrames = 0u;
    // MEM-04: idle VRAM releases & reallocations
    uint32_t mem04Releases = 0u;
    uint32_t mem04Reallocs = 0u;
    uint64_t mem04FreedBytes = 0u;
    // MEM-05: transient pool, CB upload cache, UI localized scissor, space dust skip
    uint64_t poolHits = 0u;
    uint64_t poolMisses = 0u;
    uint64_t poolEvictions = 0u;
    size_t poolCurrentSlots = 0u;
    uint64_t cbSkips = 0u;
    uint64_t cbTotal = 0u;
    uint32_t uiScissorFrames = 0u;
    uint64_t spaceDustSkippedDraws = 0u;
    // CPU-02: structural refusal stand-down
    uint32_t standDownFrames = 0u;
    uint32_t standDownTransitions = 0u;
    // CPU-03: DSV resolution memoization
    uint64_t dsvMemoHits = 0u;
    uint64_t dsvMemoMisses = 0u;
    // GPU-09: unified TIMESTAMP_DISJOINT domain
    uint32_t disjointBegins = 0u;
    uint32_t disjointPolls = 0u;
    uint32_t disjointResolved = 0u;
    uint32_t disjointDropped = 0u;
};

constexpr uint64_t safeDeltaU64(uint64_t current, uint64_t previous) noexcept {
    return (current >= previous) ? (current - previous) : 0u;
}

inline size_t formatAbFrameLogLine(
    char* buf,
    size_t cap,
    uint64_t frame,
    const FrameWindowSummary& fw,
    const AbVramSnapshot& vram,
    const char* affinityOutcome) noexcept {
    if (!buf || cap == 0u) {
        return 0u;
    }
    constexpr double kMiB = 1024.0 * 1024.0;
    char vramBuf[64]{};
    if (vram.localBudgetAvailable) {
        const unsigned long long usedMB = static_cast<unsigned long long>(
            std::llround(static_cast<double>(vram.localUsedBytes) / kMiB));
        const unsigned long long budgetMB = static_cast<unsigned long long>(
            std::llround(static_cast<double>(vram.localBudgetBytes) / kMiB));
        std::snprintf(vramBuf, sizeof(vramBuf), "%llu/%lluMB", usedMB, budgetMB);
    } else if (vram.localUsedBytes > 0u) {
        const unsigned long long usedMB = static_cast<unsigned long long>(
            std::llround(static_cast<double>(vram.localUsedBytes) / kMiB));
        std::snprintf(vramBuf, sizeof(vramBuf), "%llu/n/a", usedMB);
    } else {
        std::snprintf(vramBuf, sizeof(vramBuf), "n/a");
    }

    char sharedBuf[32]{};
    if (vram.sharedAvailable) {
        const unsigned long long sharedMB = static_cast<unsigned long long>(
            std::llround(static_cast<double>(vram.sharedUsedBytes) / kMiB));
        std::snprintf(sharedBuf, sizeof(sharedBuf), "%lluMB", sharedMB);
    } else {
        std::snprintf(sharedBuf, sizeof(sharedBuf), "n/a");
    }

    const char* aff = (affinityOutcome && affinityOutcome[0] != '\0') ? affinityOutcome : "unknown";
    const int n = std::snprintf(
        buf,
        cap,
        "EDPE PROFILE_FRAME (300f) frame=%llu n=%u | avg=%.2fms (%.1f fps) med=%.2f p95=%.2f p99=%.2f max=%.2f jit=%.2f | 1%%=%.1f 0.1%%=%.1f stut25=%u | vram=%s shared=%s | aff=%s",
        static_cast<unsigned long long>(frame),
        fw.sampleCount,
        fw.avgMs,
        fw.avgFps,
        fw.medianMs,
        fw.p95Ms,
        fw.p99Ms,
        fw.maxMs,
        fw.madJitterMs,
        fw.onePercentLowFps,
        fw.zeroPointOnePercentLowFps,
        fw.stutterCount25Ms,
        vramBuf,
        sharedBuf,
        aff);
    if (n <= 0) {
        buf[0] = '\0';
        return 0u;
    }
    return (static_cast<size_t>(n) >= cap) ? (cap - 1u) : static_cast<size_t>(n);
}

inline size_t formatAbOptSubLogLine(
    char* buf,
    size_t cap,
    uint64_t frame,
    const AbOptWindowReport& r) noexcept {
    if (!buf || cap == 0u) {
        return 0u;
    }
    constexpr double kMiB = 1024.0 * 1024.0;
    const double freedMB = static_cast<double>(r.mem04FreedBytes) / kMiB;
    const int n = std::snprintf(
        buf,
        cap,
        "EDPE PROFILE_SUB (300f OPT) frame=%llu | MEM04(rel=%u realloc=%u freed=%.1fMB) | MEM05(pool=%llu/%llu ev=%llu cur=%zu cbSkip=%llu/%llu sci=%u dust=%llu) | CPU02(sd=%u/%u tr=%u) | CPU03(dsvMemo=%llu/%llu) | GPU09(disjB=%u poll=%u ok=%u drop=%u)",
        static_cast<unsigned long long>(frame),
        r.mem04Releases,
        r.mem04Reallocs,
        freedMB,
        static_cast<unsigned long long>(r.poolHits),
        static_cast<unsigned long long>(r.poolMisses),
        static_cast<unsigned long long>(r.poolEvictions),
        r.poolCurrentSlots,
        static_cast<unsigned long long>(r.cbSkips),
        static_cast<unsigned long long>(r.cbTotal),
        r.uiScissorFrames,
        static_cast<unsigned long long>(r.spaceDustSkippedDraws),
        r.standDownFrames,
        r.windowFrames,
        r.standDownTransitions,
        static_cast<unsigned long long>(r.dsvMemoHits),
        static_cast<unsigned long long>(r.dsvMemoMisses),
        r.disjointBegins,
        r.disjointPolls,
        r.disjointResolved,
        r.disjointDropped);
    if (n <= 0) {
        buf[0] = '\0';
        return 0u;
    }
    return (static_cast<size_t>(n) >= cap) ? (cap - 1u) : static_cast<size_t>(n);
}

// Pure ASCII widening helper (avoids locale/codecvt dependencies on hot/cold log paths).
inline void widenAsciiLine(const char* src, wchar_t* dst, size_t dstCap) noexcept {
    if (!dst || dstCap == 0u) {
        return;
    }
    if (!src) {
        dst[0] = L'\0';
        return;
    }
    size_t i = 0u;
    while (i + 1u < dstCap && src[i] != '\0') {
        const unsigned char ch = static_cast<unsigned char>(src[i]);
        dst[i] = (ch < 0x80u) ? static_cast<wchar_t>(ch) : L'?';
        ++i;
    }
    dst[i] = L'\0';
}

} // namespace edpe
