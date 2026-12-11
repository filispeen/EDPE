#pragma once

#include "camera_delta.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>

namespace edpe {

struct CameraAngularStep {
    float yawDeg = 0.0f;
    float pitchDeg = 0.0f;
    float predMvX = 0.0f;
    float predMvY = 0.0f;
};

struct MvSampleStats {
    unsigned validCount = 0;
    float medMvX = std::numeric_limits<float>::quiet_NaN();
    float medMvY = std::numeric_limits<float>::quiet_NaN();
    float maxAbsX = std::numeric_limits<float>::quiet_NaN();
};

struct FrameCameraTraceStats {
    unsigned long long frame = ~0ull;
    uint32_t candidateCount = 0;
    uint32_t stageWrites = 0;
    uint32_t fltHits = 0;
    uint32_t winnerUnmapIdx = 0; // 1-based; 0 if no write to s_staged_camera occurred
    uintptr_t winnerCbPtr = 0;
    float maxOverwriteRotDeg = 0.0f;
    bool winnerInScene = false;
    bool winnerParseOk = false;
    bool winnerSkipOnFootIpd = false;

    void resetForFrame(unsigned long long f = ~0ull) {
        frame = f;
        candidateCount = 0;
        stageWrites = 0;
        fltHits = 0;
        winnerUnmapIdx = 0;
        winnerCbPtr = 0;
        maxOverwriteRotDeg = 0.0f;
        winnerInScene = false;
        winnerParseOk = false;
        winnerSkipOnFootIpd = false;
    }

    void recordCandidate(unsigned long long curFrame) {
        if (curFrame != frame) {
            resetForFrame(curFrame);
        }
        ++candidateCount;
    }

    void recordFltHit() {
        ++fltHits;
    }

    void recordStageWrite(uintptr_t cbPtr, float overwriteRotDeg,
                          bool inScene, bool parseOk, bool skipOnFootIpd) {
        ++stageWrites;
        winnerUnmapIdx = candidateCount;
        winnerCbPtr = cbPtr;
        winnerInScene = inScene;
        winnerParseOk = parseOk;
        winnerSkipOnFootIpd = skipOnFootIpd;
        if (std::isfinite(overwriteRotDeg)) {
            maxOverwriteRotDeg = (std::max)(maxOverwriteRotDeg, overwriteRotDeg);
        }
    }
};

inline bool shouldCheckStereoProbeVsCommitted(bool allowFallbackRecovery, bool skipOnFootIpdProbe) {
    return !allowFallbackRecovery && !skipOnFootIpdProbe;
}

inline CameraAngularStep computeCameraAngularStep(
    const CameraProjection& prev,
    const CameraProjection& now,
    unsigned renderWidth,
    unsigned renderHeight)
{
    const Vec3 fwdNow = cameraForward(now);
    const float rx = dot(cameraRight(prev), fwdNow);
    const float ry = dot(cameraUp(prev), fwdNow);
    const float rz = dot(cameraForward(prev), fwdNow);
    if (!std::isfinite(rx) || !std::isfinite(ry) || !std::isfinite(rz)) {
        return {};
    }

    constexpr float kRadToDeg = 180.0f / 3.14159265358979323846f;
    CameraAngularStep step{};
    step.yawDeg = std::atan2(rx, rz) * kRadToDeg;
    step.pitchDeg = std::atan2(ry, rz) * kRadToDeg;

    if (renderWidth == 0 || renderHeight == 0 ||
        !std::isfinite(prev.scaleX) || !std::isfinite(prev.scaleY) ||
        prev.scaleX <= 0.0f || prev.scaleY <= 0.0f ||
        rz <= 0.1f) {
        step.predMvX = 0.0f;
        step.predMvY = 0.0f;
        return step;
    }

    step.predMvX = +(rx / rz) * prev.scaleX * (0.5f * static_cast<float>(renderWidth));
    step.predMvY = -(ry / rz) * prev.scaleY * (0.5f * static_cast<float>(renderHeight));
    return step;
}

// Full IEEE 754 binary16 -> binary32 conversion (±0.0f, subnormals, normals, ±Inf, quiet NaN).
inline float halfToFloat(uint16_t h) {
    const uint32_t sign = static_cast<uint32_t>(h & 0x8000u) << 16;
    const uint32_t exp = (static_cast<uint32_t>(h) >> 10) & 0x1Fu;
    uint32_t mant = static_cast<uint32_t>(h) & 0x03FFu;
    uint32_t bits = 0;

    if (exp == 0u) {
        if (mant == 0u) {
            bits = sign;
        } else {
            uint32_t e = 127u - 14u;
            while ((mant & 0x0400u) == 0u) {
                mant <<= 1;
                --e;
            }
            mant &= 0x03FFu;
            bits = sign | (e << 23) | (mant << 13);
        }
    } else if (exp == 31u) {
        if (mant == 0u) {
            bits = sign | 0x7F800000u;
        } else {
            bits = sign | 0x7FC00000u | (mant << 13);
        }
    } else {
        bits = sign | ((exp + (127u - 15u)) << 23) | (mant << 13);
    }

    float out = 0.0f;
    std::memcpy(&out, &bits, sizeof(out));
    return out;
}

inline MvSampleStats computeMvSampleStats(const float vx[5], const float vy[5]) {
    float validX[5]{};
    float validY[5]{};
    unsigned n = 0;
    float maxAbs = 0.0f;

    for (unsigned i = 0; i < 5; ++i) {
        if (std::isfinite(vx[i]) && std::isfinite(vy[i])) {
            validX[n] = vx[i];
            validY[n] = vy[i];
            maxAbs = (std::max)(maxAbs, std::fabs(vx[i]));
            ++n;
        }
    }

    MvSampleStats stats{};
    if (n == 0) {
        return stats;
    }

    std::sort(validX, validX + n);
    std::sort(validY, validY + n);

    stats.validCount = n;
    if ((n & 1u) != 0u) {
        stats.medMvX = validX[n / 2];
        stats.medMvY = validY[n / 2];
    } else {
        stats.medMvX = 0.5f * (validX[n / 2 - 1] + validX[n / 2]);
        stats.medMvY = 0.5f * (validY[n / 2 - 1] + validY[n / 2]);
    }
    stats.maxAbsX = maxAbs;
    return stats;
}

} // namespace edpe
