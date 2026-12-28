#pragma once

#include <windows.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>

namespace edpe {

struct PercentileSummary {
    float median = 0.0f;
    float p95 = 0.0f;
    float p99 = 0.0f;
    size_t count = 0u;
    bool valid = false;
};

// Computes median, p95, and p99 in-place in O(N) using std::nth_element (avoids full std::sort).
// Matches sorted order-statistics:
//   p99:    sorted[ceil(n * 0.99) - 1]
//   p95:    sorted[ceil(n * 0.95) - 1]
//   median: odd n -> sorted[n/2]; even n -> 0.5 * (sorted[n/2 - 1] + sorted[n/2]).
inline PercentileSummary computePercentilesNthElement(float* data, size_t count) noexcept {
    PercentileSummary out{};
    out.count = count;
    if (!data || count == 0u) {
        return out;
    }
    if (count == 1u) {
        out.median = out.p95 = out.p99 = data[0];
        out.valid = true;
        return out;
    }

    auto rankIdx = [&](double q) noexcept -> size_t {
        const size_t rank = (std::max)(size_t(1u), static_cast<size_t>(std::ceil(static_cast<double>(count) * q)));
        return (std::min)(count - 1u, rank - 1u);
    };
    const size_t p99Idx = rankIdx(0.99);
    const size_t p95Idx = rankIdx(0.95);
    const size_t midIdx = count / 2u;

    std::nth_element(data, data + static_cast<std::ptrdiff_t>(p99Idx), data + static_cast<std::ptrdiff_t>(count));
    out.p99 = data[p99Idx];

    if (p95Idx == p99Idx) {
        out.p95 = out.p99;
    } else {
        std::nth_element(data, data + static_cast<std::ptrdiff_t>(p95Idx), data + static_cast<std::ptrdiff_t>(p99Idx));
        out.p95 = data[p95Idx];
    }

    if (midIdx <= p95Idx) {
        if (midIdx == p95Idx) {
            out.median = out.p95;
        } else {
            std::nth_element(data, data + static_cast<std::ptrdiff_t>(midIdx), data + static_cast<std::ptrdiff_t>(p95Idx));
            out.median = data[midIdx];
        }
    } else {
        std::nth_element(data + static_cast<std::ptrdiff_t>(p95Idx + 1u),
                         data + static_cast<std::ptrdiff_t>(midIdx),
                         data + static_cast<std::ptrdiff_t>(count));
        out.median = data[midIdx];
    }

    if ((count & 1u) == 0u) {
        float* loEnd = data + static_cast<std::ptrdiff_t>(midIdx);
        const float lowMid = *std::max_element(data, loEnd);
        out.median = 0.5f * (lowMid + out.median);
    }

    out.valid = true;
    return out;
}

enum class ProfileZone : uint32_t {
    MapUnmap = 0,
    OMSetRenderTargets,
    CameraDeltaCopy,
    DrawProbe,
    TemporalUpscale,
    Count
};

enum class GpuProfileZone : uint32_t {
    DepthCopy = 0,
    MotionPass,
    ResidualFlow,
    ColorPrep,
    UpscaleEval,
    UiComposite,
    HudBloom,
    WeaponMotion,
    FgDilate,
    EmissiveCopy,
    VisorDivert,
    VisorTonemap,
    TaaPrepass,
    TaaPatchDiv,
    TaaResolve,
    TaaPostBlit,
    RFlowPyr,
    RFlowSearch,
    RFlowApply,
    Count
};

class Profiler {
public:
    using GpuZoneBeginFn = void(*)(void* context, void* device, GpuProfileZone zone);
    using GpuZoneEndFn = void(*)(void* context, GpuProfileZone zone);

    static Profiler& instance() {
        static Profiler s_instance;
        return s_instance;
    }

    void setEnabled(bool enabled) {
        enabled_.store(enabled, std::memory_order_relaxed);
    }

    bool isEnabled() const {
        return enabled_.load(std::memory_order_relaxed);
    }

    void setGpuZoneHooks(GpuZoneBeginFn beginFn, GpuZoneEndFn endFn) noexcept {
        gpuZoneBeginFn_.store(beginFn, std::memory_order_release);
        gpuZoneEndFn_.store(endFn, std::memory_order_release);
    }

    void beginGpuZone(void* context, void* device, GpuProfileZone zone) const noexcept {
        if (!isEnabled()) return;
        const auto fn = gpuZoneBeginFn_.load(std::memory_order_acquire);
        if (fn) fn(context, device, zone);
    }

    void endGpuZone(void* context, GpuProfileZone zone) const noexcept {
        const auto fn = gpuZoneEndFn_.load(std::memory_order_acquire);
        if (fn) fn(context, zone);
    }

    void accumulate(ProfileZone zone, int64_t ticks) {
        if (!isEnabled()) return;
        currentTicks_[static_cast<uint32_t>(zone)].fetch_add(ticks, std::memory_order_relaxed);
    }

    void submitGpuSample(const double (&zoneMs)[static_cast<uint32_t>(GpuProfileZone::Count)]) {
        if (!isEnabled()) return;
        const uint32_t gpuCount = static_cast<uint32_t>(GpuProfileZone::Count);
        for (uint32_t i = 0; i < gpuCount; ++i) {
            gpuWindowSumMs_[i] += zoneMs[i];
        }
        ++gpuWindowSamples_;
    }

    void setDirectColorStatus(bool active, uint32_t format) {
        directColorActive_.store(active, std::memory_order_relaxed);
        directColorFormat_.store(format, std::memory_order_relaxed);
    }

    bool isDirectColorActive() const {
        return directColorActive_.load(std::memory_order_relaxed);
    }

    uint32_t getDirectColorFormat() const {
        return directColorFormat_.load(std::memory_order_relaxed);
    }

    bool onFrameEnd() {
        if (!isEnabled()) return false;
        if (freq_.QuadPart == 0) {
            QueryPerformanceFrequency(&freq_);
            if (freq_.QuadPart == 0) return false;
        }

        const uint32_t count = static_cast<uint32_t>(ProfileZone::Count);
        for (uint32_t i = 0; i < count; ++i) {
            windowTicks_[i] += currentTicks_[i].exchange(0, std::memory_order_relaxed);
        }

        ++framesInWindow_;
        if (framesInWindow_ >= 120) {
            const double divisor = static_cast<double>(freq_.QuadPart) * static_cast<double>(framesInWindow_);
            for (uint32_t i = 0; i < count; ++i) {
                avgMs_[i] = static_cast<float>((static_cast<double>(windowTicks_[i]) * 1000.0) / divisor);
                windowTicks_[i] = 0;
            }
            framesInWindow_ = 0;

            const uint32_t gpuCount = static_cast<uint32_t>(GpuProfileZone::Count);
            if (gpuWindowSamples_ > 0) {
                const double invSamples = 1.0 / static_cast<double>(gpuWindowSamples_);
                for (uint32_t i = 0; i < gpuCount; ++i) {
                    gpuAvgMs_[i] = static_cast<float>(gpuWindowSumMs_[i] * invSamples);
                    gpuWindowSumMs_[i] = 0.0;
                }
                gpuWindowSamples_ = 0;
            } else {
                for (uint32_t i = 0; i < gpuCount; ++i) {
                    gpuAvgMs_[i] = 0.0f;
                    gpuWindowSumMs_[i] = 0.0;
                }
            }
            return true;
        }
        return false;
    }

    float getAvgMs(ProfileZone zone) const {
        const uint32_t idx = static_cast<uint32_t>(zone);
        return idx < static_cast<uint32_t>(ProfileZone::Count) ? avgMs_[idx] : 0.0f;
    }

    float getGpuAvgMs(GpuProfileZone zone) const {
        const uint32_t idx = static_cast<uint32_t>(zone);
        return idx < static_cast<uint32_t>(GpuProfileZone::Count) ? gpuAvgMs_[idx] : 0.0f;
    }

private:
    Profiler() {
        QueryPerformanceFrequency(&freq_);
    }

    std::atomic<bool> enabled_{false};
    std::atomic<GpuZoneBeginFn> gpuZoneBeginFn_{nullptr};
    std::atomic<GpuZoneEndFn> gpuZoneEndFn_{nullptr};
    std::atomic<bool> directColorActive_{false};
    std::atomic<uint32_t> directColorFormat_{0};
    LARGE_INTEGER freq_{};
    std::atomic<int64_t> currentTicks_[static_cast<uint32_t>(ProfileZone::Count)]{};
    int64_t windowTicks_[static_cast<uint32_t>(ProfileZone::Count)]{};
    float avgMs_[static_cast<uint32_t>(ProfileZone::Count)]{};
    double gpuWindowSumMs_[static_cast<uint32_t>(GpuProfileZone::Count)]{};
    float gpuAvgMs_[static_cast<uint32_t>(GpuProfileZone::Count)]{};
    uint32_t gpuWindowSamples_{0};
    uint32_t framesInWindow_{0};
};

class ScopedProfileTimer {
public:
    inline ScopedProfileTimer(ProfileZone zone, int64_t multiplier = 1) : zone_(zone), multiplier_(multiplier) {
        if (Profiler::instance().isEnabled()) {
            QueryPerformanceCounter(&start_);
        }
    }

    inline ~ScopedProfileTimer() {
        if (start_.QuadPart > 0) {
            LARGE_INTEGER end;
            QueryPerformanceCounter(&end);
            Profiler::instance().accumulate(zone_, (end.QuadPart - start_.QuadPart) * multiplier_);
        }
    }

private:
    ProfileZone zone_;
    int64_t multiplier_{1};
    LARGE_INTEGER start_{};
};

class ScopedGpuProfileZone {
public:
    inline ScopedGpuProfileZone(void* context, void* device, GpuProfileZone zone) noexcept
        : context_(context), zone_(zone) {
        auto& prof = Profiler::instance();
        if (prof.isEnabled() && context_ && device) {
            prof.beginGpuZone(context_, device, zone_);
            active_ = true;
        }
    }

    inline ~ScopedGpuProfileZone() noexcept {
        if (active_) {
            Profiler::instance().endGpuZone(context_, zone_);
        }
    }

    ScopedGpuProfileZone(const ScopedGpuProfileZone&) = delete;
    ScopedGpuProfileZone& operator=(const ScopedGpuProfileZone&) = delete;

private:
    void* context_ = nullptr;
    GpuProfileZone zone_ = GpuProfileZone::Count;
    bool active_ = false;
};

}
