#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <type_traits>

namespace edpe {

struct JumpFrameSample {
    // Frame identification
    uint64_t frame = 0;
    uint64_t sceneSeq = 0;
    uint32_t seqDeltaSincePresent = 0;
    bool resizedSinceLastEval = false;

    // History and reset flags
    bool evalReset = false;
    bool fgReset = false;
    bool originReanchor = false;
    bool teleportHold = false;
    bool probeFallback = false;
    uint32_t consecutiveFallbackFrames = 0;
    bool recoveredFromFallback = false;

    // Jitter and upstream
    bool jitterActive = false;
    bool hasFreshSceneJitter = false;
    uint32_t upstreamInjectedDraws = 0;
    uint32_t cb1Writes = 0;
    float jitX = 0.0f;
    float jitY = 0.0f;
    float prevJitX = 0.0f;
    float prevJitY = 0.0f;

    // Camera delta
    float moveDist = 0.0f;
    float rotDeg = 0.0f;
    float camPos[3] = {0.0f, 0.0f, 0.0f};
    float prevCamPos[3] = {0.0f, 0.0f, 0.0f};
};

static_assert(std::is_trivially_copyable_v<JumpFrameSample>,
              "JumpFrameSample must remain trivially copyable for zero-allocation ring buffer writes");

enum JumpAnomalyMask : uint32_t {
    kJumpAnomalyNone = 0u,
    kOriginReanchorNoReset = 1u << 0,
    kFallbackFrame = 1u << 1,
    kFallbackRecoveryNoReset = 1u << 2,
    kTeleportHoldNoReset = 1u << 3,
    kUpstreamJitterBlindSpot = 1u << 4,
    kMidframeSeqAdvance = 1u << 5,
    kResizeWithoutReset = 1u << 6,
    kManualMark = 1u << 7,
};

constexpr size_t kJumpAnomalyBitCount = 8;

constexpr uint32_t classifyJumpAnomalies(const JumpFrameSample& sample) noexcept {
    uint32_t mask = kJumpAnomalyNone;
    if (sample.originReanchor && !sample.evalReset) {
        mask |= kOriginReanchorNoReset;
    }
    if (sample.consecutiveFallbackFrames >= 1u) {
        mask |= kFallbackFrame;
    }
    if (sample.recoveredFromFallback && !sample.evalReset) {
        mask |= kFallbackRecoveryNoReset;
    }
    if (sample.teleportHold && !sample.evalReset) {
        mask |= kTeleportHoldNoReset;
    }
    if (sample.upstreamInjectedDraws > 0u && !sample.hasFreshSceneJitter) {
        mask |= kUpstreamJitterBlindSpot;
    }
    if (sample.seqDeltaSincePresent > 1u) {
        mask |= kMidframeSeqAdvance;
    }
    if (sample.resizedSinceLastEval && !sample.evalReset) {
        mask |= kResizeWithoutReset;
    }
    return mask;
}

inline void formatJumpAnomalyMaskTags(uint32_t mask, char* outBuf, size_t outSize) noexcept {
    if (!outBuf || outSize == 0) {
        return;
    }
    if (mask == kJumpAnomalyNone) {
        std::snprintf(outBuf, outSize, "NONE");
        return;
    }

    struct TagEntry {
        uint32_t bit;
        const char* name;
    };
    static constexpr TagEntry kTags[] = {
        {kOriginReanchorNoReset, "REANCH"},
        {kFallbackFrame, "FB"},
        {kFallbackRecoveryNoReset, "FB_REC"},
        {kTeleportHoldNoReset, "TP_HOLD"},
        {kUpstreamJitterBlindSpot, "UP_BLIND"},
        {kMidframeSeqAdvance, "MID_SEQ"},
        {kResizeWithoutReset, "RESIZE"},
        {kManualMark, "MANUAL"},
    };

    size_t pos = 0;
    outBuf[0] = '\0';
    for (const auto& entry : kTags) {
        if ((mask & entry.bit) == 0u) {
            continue;
        }
        const int written = std::snprintf(
            outBuf + pos,
            outSize - pos,
            "%s%s",
            (pos > 0 ? "|" : ""),
            entry.name);
        if (written <= 0) {
            break;
        }
        const size_t step = static_cast<size_t>(written);
        if (pos + step >= outSize) {
            pos = outSize - 1;
            break;
        }
        pos += step;
    }
}

inline void formatJumpFrameLine(const JumpFrameSample& s,
                                uint32_t mask,
                                const char* phaseTag,
                                const char* extraSuffix,
                                char* outBuf,
                                size_t outSize) noexcept {
    if (!outBuf || outSize == 0) {
        return;
    }
    char tagBuf[96]{};
    formatJumpAnomalyMaskTags(mask, tagBuf, sizeof(tagBuf));

    const char* phase = (phaseTag && phaseTag[0] != '\0') ? phaseTag : "";
    const char* suffix = (extraSuffix && extraSuffix[0] != '\0') ? extraSuffix : "";

    std::snprintf(
        outBuf,
        outSize,
        "[JUMP-TRAP]%s%s f=%llu seq=%llu dSeq=%u mask=0x%02X(%s) rst=%u fgRst=%u reanch=%u "
        "fb=%u rec=%u hold=%u upInj=%u cb1W=%u freshJ=%u jit=(%.4f,%.4f) pJit=(%.4f,%.4f) "
        "mv=%.3f rot=%.3f%s%s",
        (phase[0] != '\0' ? " " : ""),
        phase,
        static_cast<unsigned long long>(s.frame),
        static_cast<unsigned long long>(s.sceneSeq),
        static_cast<unsigned>(s.seqDeltaSincePresent),
        static_cast<unsigned>(mask),
        tagBuf,
        s.evalReset ? 1u : 0u,
        s.fgReset ? 1u : 0u,
        s.originReanchor ? 1u : 0u,
        static_cast<unsigned>(s.consecutiveFallbackFrames),
        s.recoveredFromFallback ? 1u : 0u,
        s.teleportHold ? 1u : 0u,
        static_cast<unsigned>(s.upstreamInjectedDraws),
        static_cast<unsigned>(s.cb1Writes),
        s.hasFreshSceneJitter ? 1u : 0u,
        static_cast<double>(s.jitX),
        static_cast<double>(s.jitY),
        static_cast<double>(s.prevJitX),
        static_cast<double>(s.prevJitY),
        static_cast<double>(s.moveDist),
        static_cast<double>(s.rotDeg),
        (suffix[0] != '\0' ? " " : ""),
        suffix);
}

template <size_t Capacity = 480>
class JumpDebugTrap {
    static_assert(Capacity >= 6, "JumpDebugTrap capacity must hold at least 6 frames");

public:
    static constexpr size_t kDefaultHistoryWindow = 6;   // [N-5 .. N]
    static constexpr uint32_t kDefaultPostDumpFrames = 2; // N+1, N+2
    static constexpr size_t kDefaultManualWindow = 360;
    static constexpr uint64_t kDefaultCooldownMs = 3000;

    explicit JumpDebugTrap(uint64_t cooldownMs = kDefaultCooldownMs) noexcept
        : cooldownMs_(cooldownMs) {}

    void reset() noexcept {
        writeIndex_ = 0;
        count_ = 0;
        postDumpRemaining_ = 0;
        lastTriggerMs_.fill(0);
        hasTriggered_.fill(false);
    }

    size_t size() const noexcept { return count_; }
    static constexpr size_t capacity() noexcept { return Capacity; }
    uint32_t postDumpRemaining() const noexcept { return postDumpRemaining_; }

    /// Records a single frame sample into the fixed ring buffer (zero allocations on hot path).
    /// Returns the bitmask of anomaly classes that passed cooldown and triggered a dump (0 if none).
    template <typename EmitFn>
    uint32_t recordFrame(const JumpFrameSample& sample, uint64_t nowMs, EmitFn&& emitLine) {
        ring_[writeIndex_] = sample;
        writeIndex_ = (writeIndex_ + 1) % Capacity;
        if (count_ < Capacity) {
            ++count_;
        }

        const uint32_t mask = classifyJumpAnomalies(sample);
        uint32_t triggeredMask = kJumpAnomalyNone;

        if (mask != kJumpAnomalyNone) {
            for (size_t bit = 0; bit < kJumpAnomalyBitCount; ++bit) {
                const uint32_t bitMask = (1u << bit);
                if ((mask & bitMask) == 0u) {
                    continue;
                }
                const bool ready = !hasTriggered_[bit] ||
                                   (nowMs >= lastTriggerMs_[bit] &&
                                    (nowMs - lastTriggerMs_[bit]) >= cooldownMs_);
                if (ready) {
                    triggeredMask |= bitMask;
                    lastTriggerMs_[bit] = nowMs;
                    hasTriggered_[bit] = true;
                }
            }
        }

        if (triggeredMask != kJumpAnomalyNone) {
            const size_t window = std::min(count_, kDefaultHistoryWindow);
            const size_t startAge = window - 1;
            char lineBuf[512]{};
            for (size_t offset = 0; offset < window; ++offset) {
                const size_t age = startAge - offset;
                const JumpFrameSample& s = sampleAtAge(age);
                const uint32_t sMask = classifyJumpAnomalies(s);
                const char* phase = (age == 0) ? "TRIG" : "HIST";
                formatJumpFrameLine(s, sMask, phase, nullptr, lineBuf, sizeof(lineBuf));
                emitLine(lineBuf);
            }
            postDumpRemaining_ = kDefaultPostDumpFrames;
            return triggeredMask;
        }

        if (postDumpRemaining_ > 0u) {
            char lineBuf[512]{};
            formatJumpFrameLine(sample, mask, "POST", nullptr, lineBuf, sizeof(lineBuf));
            emitLine(lineBuf);
            --postDumpRemaining_;
        }

        return kJumpAnomalyNone;
    }

    /// Dumps up to the last kDefaultManualWindow (360) frames in chronological order with a
    /// [JUMP-TRAP MANUAL] header and annotations for any non-zero anomaly masks or peak frames.
    template <typename EmitFn>
    size_t triggerManualDump(uint64_t nowMs, EmitFn&& emitLine) {
        lastTriggerMs_[7] = nowMs;
        hasTriggered_[7] = true;

        const size_t maxWindow = std::min(Capacity, kDefaultManualWindow);
        const size_t window = std::min(count_, maxWindow);
        char lineBuf[512]{};
        if (window == 0) {
            std::snprintf(lineBuf, sizeof(lineBuf),
                          "[JUMP-TRAP MANUAL] frames=0 (buffer empty)");
            emitLine(lineBuf);
            return 0;
        }

        const size_t startAge = window - 1;
        uint32_t combinedAnomalies = kJumpAnomalyNone;
        float maxMove = -1.0f;
        float maxRot = -1.0f;
        uint64_t peakMoveFrame = 0;
        uint64_t peakRotFrame = 0;
        size_t peakMoveOffset = 0;
        size_t peakRotOffset = 0;

        for (size_t offset = 0; offset < window; ++offset) {
            const JumpFrameSample& s = sampleAtAge(startAge - offset);
            combinedAnomalies |= classifyJumpAnomalies(s);
            const float mv = std::isfinite(s.moveDist) ? s.moveDist : 0.0f;
            const float rot = std::isfinite(s.rotDeg) ? s.rotDeg : 0.0f;
            if (mv > maxMove) {
                maxMove = mv;
                peakMoveFrame = s.frame;
                peakMoveOffset = offset;
            }
            if (rot > maxRot) {
                maxRot = rot;
                peakRotFrame = s.frame;
                peakRotOffset = offset;
            }
        }

        const JumpFrameSample& firstSample = sampleAtAge(startAge);
        const JumpFrameSample& lastSample = sampleAtAge(0);
        char anomTags[96]{};
        formatJumpAnomalyMaskTags(combinedAnomalies, anomTags, sizeof(anomTags));

        std::snprintf(
            lineBuf,
            sizeof(lineBuf),
            "[JUMP-TRAP MANUAL] frames=%u range=%llu..%llu anomalies=0x%02X(%s) "
            "peakMv=%.3f@f%llu peakRot=%.3f@f%llu",
            static_cast<unsigned>(window),
            static_cast<unsigned long long>(firstSample.frame),
            static_cast<unsigned long long>(lastSample.frame),
            static_cast<unsigned>(combinedAnomalies),
            anomTags,
            static_cast<double>(maxMove > 0.0f ? maxMove : 0.0f),
            static_cast<unsigned long long>(peakMoveFrame),
            static_cast<double>(maxRot > 0.0f ? maxRot : 0.0f),
            static_cast<unsigned long long>(peakRotFrame));
        emitLine(lineBuf);

        for (size_t offset = 0; offset < window; ++offset) {
            const size_t age = startAge - offset;
            const JumpFrameSample& s = sampleAtAge(age);
            uint32_t sMask = classifyJumpAnomalies(s);
            if (age == 0) {
                sMask |= kManualMark;
            }
            const bool isPeakMv = (maxMove > 0.0f && offset == peakMoveOffset);
            const bool isPeakRot = (maxRot > 0.0f && offset == peakRotOffset);
            const char* suffix = nullptr;
            if (isPeakMv && isPeakRot) {
                suffix = "<PEAK_MV,PEAK_ROT>";
            } else if (isPeakMv) {
                suffix = "<PEAK_MV>";
            } else if (isPeakRot) {
                suffix = "<PEAK_ROT>";
            }
            formatJumpFrameLine(s, sMask, "MAN", suffix, lineBuf, sizeof(lineBuf));
            emitLine(lineBuf);
        }

        return window;
    }

private:
    /// Returns the sample `age` frames behind the latest written sample (age 0 = newest).
    const JumpFrameSample& sampleAtAge(size_t age) const noexcept {
        const size_t newest = (writeIndex_ + Capacity - 1) % Capacity;
        const size_t idx = (newest + Capacity - age) % Capacity;
        return ring_[idx];
    }

    std::array<JumpFrameSample, Capacity> ring_{};
    size_t writeIndex_ = 0;
    size_t count_ = 0;
    uint32_t postDumpRemaining_ = 0;
    uint64_t cooldownMs_ = kDefaultCooldownMs;
    std::array<uint64_t, kJumpAnomalyBitCount> lastTriggerMs_{};
    std::array<bool, kJumpAnomalyBitCount> hasTriggered_{};
};

} // namespace edpe
