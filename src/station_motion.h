#pragma once

#include "celestial_motion.h"
#include "temporal_math.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <unordered_map>
#include <vector>

#ifdef _WIN32
#include <d3d11_1.h>
#include <wrl/client.h>
#include <mutex>
#endif

namespace edpe {

inline constexpr uint32_t kInstancePoolStrideBytes = 336u;
inline constexpr uint32_t kMinInstancePoolRecords = 64u;
inline constexpr uint32_t kMaxInstancePoolRecords = 32768u;
inline constexpr uint32_t kMinStationClusterInliers = 16u;
inline constexpr float kMinStationSpatialSpanM = 180.0f;
inline constexpr float kMinStationRotDegPerFrame = 0.015f;
inline constexpr uint32_t kMinStationConsecutiveFrames = 5u;
inline constexpr uint32_t kMinStationSteadyLockFrames = 8u;
inline constexpr uint32_t kMaxStationCoastFrames = 6u;
inline constexpr float kMaxStationRotDegPerFrame = 0.5f;
inline constexpr float kStationMinDepthZ = 8.0f;

struct Quat4 {
    double x = 0.0;
    double y = 0.0;
    double z = 0.0;
    double w = 1.0;
};

struct InstancePose {
    uint32_t slot = 0;
    uint64_t signature = 0;
    float scale = 1.0f;
    float pos[3]{0.0f, 0.0f, 0.0f};
    Quat4 q{};
};

struct StationMotionSolution {
    bool valid = false;
    bool usedKabsch = false;
    uint32_t inlierCount = 0;
    double rotationDeg = 0.0;
    double rmsErrorM = 0.0;
    double maxPxDelta = 0.0;
    double spatialSpanM = 0.0;
    double meanDistM = 0.0;
    double maxDistM = 0.0;
    double viewRotDeg = 0.0;
    double viewTransM = 0.0;
    double deltaR[9]{1.0, 0.0, 0.0, 0.0, 1.0, 0.0, 0.0, 0.0, 1.0}; // X_prev = deltaR * X_cur + deltaT
    double deltaT[3]{0.0, 0.0, 0.0};
    float bboxMin[3]{0.0f, 0.0f, 0.0f};
    float bboxMax[3]{0.0f, 0.0f, 0.0f};
    CelestialRecord record{};
};

// Temporal gate requiring sustained, axis- and rate-consistent station rotation
// before arming StationMotion, preventing 1-on/1-off false flickers on stationary
// Fleet Carriers while tolerating an isolated 1-frame miss after a steady lock.
struct StationMotionTemporalGate {
    uint32_t consecutiveValidFrames = 0u;
    uint32_t steadyValidRun = 0u;
    uint32_t missedValidFrames = 0u;
    bool hasPrevValid = false;
    double prevAxis[3]{0.0, 0.0, 0.0};
    double prevRotDeg = 0.0;

    void reset() noexcept {
        consecutiveValidFrames = 0u;
        steadyValidRun = 0u;
        missedValidFrames = 0u;
        hasPrevValid = false;
        prevAxis[0] = 0.0;
        prevAxis[1] = 0.0;
        prevAxis[2] = 0.0;
        prevRotDeg = 0.0;
    }

    bool update(const StationMotionSolution& sol, bool canActivate) noexcept {
        if (!sol.valid || !canActivate) {
            const bool hadLongLock = (steadyValidRun >= kMinStationSteadyLockFrames);
            steadyValidRun = 0u;
            if (!canActivate || !hadLongLock || ++missedValidFrames > 1u) {
                reset();
            }
            return false;
        }

        const double ax = sol.deltaR[7] - sol.deltaR[5];
        const double ay = sol.deltaR[2] - sol.deltaR[6];
        const double az = sol.deltaR[3] - sol.deltaR[1];
        const double axisLen = std::sqrt(ax * ax + ay * ay + az * az);
        const bool axisValid = std::isfinite(axisLen) && (axisLen > 1e-6);
        const double nx = axisValid ? (ax / axisLen) : 0.0;
        const double ny = axisValid ? (ay / axisLen) : 0.0;
        const double nz = axisValid ? (az / axisLen) : 0.0;

        if (hasPrevValid) {
            const double axisDot = axisValid
                ? (nx * prevAxis[0] + ny * prevAxis[1] + nz * prevAxis[2])
                : -1.0;
            const double rateTol = (std::max)(0.03, 0.60 * (std::max)(sol.rotationDeg, prevRotDeg));
            if (!axisValid || axisDot < 0.96 || std::fabs(sol.rotationDeg - prevRotDeg) > rateTol) {
                consecutiveValidFrames = 0u;
                steadyValidRun = 0u;
                missedValidFrames = 0u;
            }
        }

        missedValidFrames = 0u;
        ++consecutiveValidFrames;
        ++steadyValidRun;
        if (axisValid) {
            prevAxis[0] = nx;
            prevAxis[1] = ny;
            prevAxis[2] = nz;
            prevRotDeg = sol.rotationDeg;
            hasPrevValid = true;
        } else {
            hasPrevValid = false;
        }
        return consecutiveValidFrames >= kMinStationConsecutiveFrames;
    }
};

inline Quat4 canonicalizeQuat(Quat4 q) {
    const double lenSq = q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w;
    if (!(lenSq > 1e-12)) {
        return {0.0, 0.0, 0.0, 1.0};
    }
    const double invLen = 1.0 / std::sqrt(lenSq);
    q.x *= invLen;
    q.y *= invLen;
    q.z *= invLen;
    q.w *= invLen;
    if (q.w < 0.0) {
        q.x = -q.x;
        q.y = -q.y;
        q.z = -q.z;
        q.w = -q.w;
    }
    return q;
}

// Unpacks Cobra's 4 x unorm16 quaternion at bytes 8..15 of the 336-byte t33 record.
inline Quat4 unpackInstanceQuat(uint32_t qLo, uint32_t qHi) {
    constexpr double kScale = 2.0 / 65535.0;
    Quat4 q;
    q.x = static_cast<double>(qLo & 0xFFFFu) * kScale - 1.0;
    q.y = static_cast<double>(qLo >> 16u) * kScale - 1.0;
    q.z = static_cast<double>(qHi & 0xFFFFu) * kScale - 1.0;
    q.w = static_cast<double>(qHi >> 16u) * kScale - 1.0;
    return canonicalizeQuat(q);
}

inline Quat4 quatConjugate(const Quat4& q) {
    return {-q.x, -q.y, -q.z, q.w};
}

inline Quat4 quatMul(const Quat4& a, const Quat4& b) {
    return {
        a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y,
        a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x,
        a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w,
        a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z
    };
}

inline double quatAngleDeg(const Quat4& q) {
    const double v = std::sqrt(q.x * q.x + q.y * q.y + q.z * q.z);
    const double w = std::fabs(q.w);
    return 2.0 * std::atan2(v, w) * 57.29577951308232;
}

inline void quatToMat3(const Quat4& q, double (&m)[9]) {
    const double xx = q.x * q.x, yy = q.y * q.y, zz = q.z * q.z;
    const double xy = q.x * q.y, xz = q.x * q.z, yz = q.y * q.z;
    const double wx = q.w * q.x, wy = q.w * q.y, wz = q.w * q.z;
    m[0] = 1.0 - 2.0 * (yy + zz);
    m[1] = 2.0 * (xy - wz);
    m[2] = 2.0 * (xz + wy);
    m[3] = 2.0 * (xy + wz);
    m[4] = 1.0 - 2.0 * (xx + zz);
    m[5] = 2.0 * (yz - wx);
    m[6] = 2.0 * (xz - wy);
    m[7] = 2.0 * (yz + wx);
    m[8] = 1.0 - 2.0 * (xx + yy);
}

inline uint64_t hashInstanceInvariantBytes(const uint8_t* rec, uint32_t scaleBits) {
    uint64_t h = 14695981039346656037ull;
    auto mix = [&h](uint32_t v) {
        h ^= static_cast<uint64_t>(v);
        h *= 1099511628211ull;
    };
    mix(scaleBits);
    // Bytes 56..287 carry per-type invariant instance metadata (sampled at 16-byte stride).
    for (uint32_t off = 56u; off < 288u; off += 16u) {
        uint32_t word = 0;
        std::memcpy(&word, rec + off, sizeof(word));
        mix(word);
    }
    return h;
}

// Extracts all valid rigid-body (boneBase == 0) instance poses from a 336-byte-stride t33 snapshot.
inline void extractRigidInstancePoses(const uint8_t* data, size_t byteWidth, std::vector<InstancePose>& out) {
    out.clear();
    if (!data || byteWidth < kInstancePoolStrideBytes) return;
    const uint32_t recordCount = static_cast<uint32_t>(
        (std::min<size_t>)(byteWidth / kInstancePoolStrideBytes, kMaxInstancePoolRecords));
    out.reserve(recordCount / 2u);

    for (uint32_t i = 0; i < recordCount; ++i) {
        const uint8_t* rec = data + static_cast<size_t>(i) * kInstancePoolStrideBytes;
        uint32_t header[4]{};
        float pos[3]{};
        std::memcpy(header, rec, sizeof(header));
        if (header[0] != 0u) continue; // Skinned record (boneBase != 0).

        float scale = 0.0f;
        std::memcpy(&scale, &header[1], sizeof(scale));
        if (!std::isfinite(scale) || scale <= 1e-4f || scale > 1e4f) continue;

        std::memcpy(pos, rec + 16u, sizeof(pos));
        if (!std::isfinite(pos[0]) || !std::isfinite(pos[1]) || !std::isfinite(pos[2])) continue;
        if (std::fabs(pos[0]) < 1e-6f && std::fabs(pos[1]) < 1e-6f && std::fabs(pos[2]) < 1e-6f) continue;

        InstancePose pose{};
        pose.slot = i;
        pose.scale = scale;
        pose.pos[0] = pos[0];
        pose.pos[1] = pos[1];
        pose.pos[2] = pos[2];
        pose.q = unpackInstanceQuat(header[2], header[3]);
        pose.signature = hashInstanceInvariantBytes(rec, header[1]);
        out.push_back(pose);
    }
}

// Composes view-space relative transform M_view = V_prev * D_station * V_now^-1
// and builds a CelestialRecord covering the station's projected screen AABB & depth span.
inline bool buildStationMotionRecord(
    const double (&deltaR)[9],
    const double (&deltaT)[3],
    const float (&bboxMin)[3],
    const float (&bboxMax)[3],
    const CameraProjection& camNow,
    const CameraProjection& camPrev,
    uint32_t width,
    uint32_t height,
    CelestialRecord* outRecord)
{
    if (!outRecord || !width || !height ||
        !(camNow.scaleX > 0.0f && camNow.scaleY > 0.0f && camNow.depthB > 0.0f &&
          camPrev.scaleX > 0.0f && camPrev.scaleY > 0.0f)) {
        return false;
    }

    const float* n = camNow.worldFromView;
    const float* p = camPrev.worldFromView;

    // A = deltaR * R_now (3x3)
    double A[9]{};
    for (unsigned r = 0; r < 3; ++r) {
        for (unsigned c = 0; c < 3; ++c) {
            A[r * 3 + c] =
                deltaR[r * 3 + 0] * static_cast<double>(n[0 * 4 + c]) +
                deltaR[r * 3 + 1] * static_cast<double>(n[1 * 4 + c]) +
                deltaR[r * 3 + 2] * static_cast<double>(n[2 * 4 + c]);
        }
    }

    // u = deltaR * C_now + deltaT - C_prev
    const double cn[3] = {n[3], n[7], n[11]};
    const double cp[3] = {p[3], p[7], p[11]};
    double u[3]{};
    for (unsigned r = 0; r < 3; ++r) {
        u[r] = deltaR[r * 3 + 0] * cn[0] +
               deltaR[r * 3 + 1] * cn[1] +
               deltaR[r * 3 + 2] * cn[2] +
               deltaT[r] - cp[r];
    }

    // M_view = R_prev^T * A, t_view = R_prev^T * u
    CelestialRecord rec{};
    float* rows[3] = {rec.relRow0, rec.relRow1, rec.relRow2};
    for (unsigned r = 0; r < 3; ++r) {
        const double p0 = static_cast<double>(p[0 * 4 + r]);
        const double p1 = static_cast<double>(p[1 * 4 + r]);
        const double p2 = static_cast<double>(p[2 * 4 + r]);
        for (unsigned c = 0; c < 3; ++c) {
            rows[r][c] = static_cast<float>(
                p0 * A[0 * 3 + c] + p1 * A[1 * 3 + c] + p2 * A[2 * 3 + c]);
        }
        rows[r][3] = static_cast<float>(p0 * u[0] + p1 * u[1] + p2 * u[2]);
    }

    // Pad inlier world AABB so outer station structure/trusses/panels are enclosed.
    const float extX = bboxMax[0] - bboxMin[0];
    const float extY = bboxMax[1] - bboxMin[1];
    const float extZ = bboxMax[2] - bboxMin[2];
    const float diag = std::sqrt(extX * extX + extY * extY + extZ * extZ);
    const float pad = std::clamp(0.20f * diag, 80.0f, 350.0f);

    const float pMin[3] = {bboxMin[0] - pad, bboxMin[1] - pad, bboxMin[2] - pad};
    const float pMax[3] = {bboxMax[0] + pad, bboxMax[1] + pad, bboxMax[2] + pad};

    const float wf = static_cast<float>(width);
    const float hf = static_cast<float>(height);

    bool straddlesNear = false;
    double minViewZ = 1e30;
    double maxViewZ = 0.0;
    float minPx = wf, maxPx = 0.0f;
    float minPy = hf, maxPy = 0.0f;

    for (unsigned ci = 0; ci < 8u; ++ci) {
        const double wx = (ci & 1u) ? pMax[0] : pMin[0];
        const double wy = (ci & 2u) ? pMax[1] : pMin[1];
        const double wz = (ci & 4u) ? pMax[2] : pMin[2];
        const double dx = wx - cn[0];
        const double dy = wy - cn[1];
        const double dz = wz - cn[2];
        const double vx = n[0] * dx + n[4] * dy + n[8] * dz;
        const double vy = n[1] * dx + n[5] * dy + n[9] * dz;
        const double vz = n[2] * dx + n[6] * dy + n[10] * dz;
        if (vz <= 0.5) {
            straddlesNear = true;
        } else {
            minViewZ = (std::min)(minViewZ, vz);
            maxViewZ = (std::max)(maxViewZ, vz);
            const float px = static_cast<float>((camNow.scaleX * (vx / vz) + 1.0) * 0.5 * wf);
            const float py = static_cast<float>((1.0 - camNow.scaleY * (vy / vz)) * 0.5 * hf);
            minPx = (std::min)(minPx, px);
            maxPx = (std::max)(maxPx, px);
            minPy = (std::min)(minPy, py);
            maxPy = (std::max)(maxPy, py);
        }
    }

    if (maxViewZ <= 0.5) {
        return false; // Entire station is behind the camera.
    }

    const float depthB = camNow.depthB;
    if (straddlesNear) {
        // Camera is inside or right at the station (docking bay / mail slot / pad):
        // cover full screen beyond kStationMinDepthZ up to the far end of the station.
        rec.box[0] = 0.0f;
        rec.box[1] = 0.0f;
        rec.box[2] = wf;
        rec.box[3] = hf;
        rec.span[0] = depthB / static_cast<float>((std::max)(maxViewZ * 1.25, 200.0));
        rec.span[1] = (std::min)(1.0f, depthB / kStationMinDepthZ);
    } else {
        constexpr float kBoxSlackPx = 8.0f;
        const float bx0 = std::clamp(minPx - kBoxSlackPx, 0.0f, wf);
        const float by0 = std::clamp(minPy - kBoxSlackPx, 0.0f, hf);
        const float bx1 = std::clamp(maxPx + kBoxSlackPx, 0.0f, wf);
        const float by1 = std::clamp(maxPy + kBoxSlackPx, 0.0f, hf);
        if (bx1 <= bx0 || by1 <= by0) {
            return false; // Station is completely off-screen.
        }
        rec.box[0] = bx0;
        rec.box[1] = by0;
        rec.box[2] = bx1;
        rec.box[3] = by1;
        rec.span[0] = depthB / static_cast<float>(maxViewZ * 1.15);
        rec.span[1] = (std::min)(1.0f, depthB / static_cast<float>((std::max)(static_cast<double>(kStationMinDepthZ), minViewZ * 0.85)));
    }

    rec.span[2] = 0.0f;
    rec.span[3] = 1e6f;
    rec.center[0] = 0.5f * (rec.box[0] + rec.box[2]);
    rec.center[1] = 0.5f * (rec.box[1] + rec.box[3]);
    rec.center[2] = 1.0f;
    rec.center[3] = 1.0f; // 1.0 tags StationMotion (Supercruise CelestialRecord uses 0.0).

    *outRecord = rec;
    return true;
}

// Holds the last steady-locked station transform so transient multi-frame t33 skips,
// pool re-allocations, or brief dt-jitter re-warmup can coast up to kMaxStationCoastFrames
// using live camera reprojection without dropping StationMotion back to worldMv.
struct StationMotionCoastState {
    uint32_t steadyLockedFrames = 0u;
    uint32_t coastFramesUsed = 0u;
    bool hasModel = false;
    double deltaR[9]{1.0, 0.0, 0.0, 0.0, 1.0, 0.0, 0.0, 0.0, 1.0};
    double deltaT[3]{0.0, 0.0, 0.0};
    float bboxMin[3]{0.0f, 0.0f, 0.0f};
    float bboxMax[3]{0.0f, 0.0f, 0.0f};
    uint32_t inlierCount = 0u;
    double rotationDeg = 0.0;

    void reset() noexcept {
        steadyLockedFrames = 0u;
        coastFramesUsed = 0u;
        hasModel = false;
        inlierCount = 0u;
        rotationDeg = 0.0;
    }

    void onLockedSolution(const StationMotionSolution& sol) noexcept {
        for (int i = 0; i < 9; ++i) deltaR[i] = sol.deltaR[i];
        for (int i = 0; i < 3; ++i) {
            deltaT[i] = sol.deltaT[i];
            bboxMin[i] = sol.bboxMin[i];
            bboxMax[i] = sol.bboxMax[i];
        }
        inlierCount = sol.inlierCount;
        rotationDeg = sol.rotationDeg;
        hasModel = true;
        coastFramesUsed = 0u;
        if (steadyLockedFrames < 1000000u) {
            ++steadyLockedFrames;
        }
    }

    bool tryCoast(const CameraProjection& camNow,
                  const CameraProjection& camPrev,
                  uint32_t width,
                  uint32_t height,
                  CelestialRecord* outRecord) noexcept {
        if (!outRecord || !hasModel ||
            steadyLockedFrames < kMinStationSteadyLockFrames ||
            coastFramesUsed >= kMaxStationCoastFrames) {
            reset();
            return false;
        }
        if (!buildStationMotionRecord(deltaR, deltaT, bboxMin, bboxMax,
                                      camNow, camPrev, width, height, outRecord)) {
            reset();
            return false;
        }
        ++coastFramesUsed;
        return true;
    }
};

struct StationMotionScratch {
    struct SigEntry {
        uint64_t signature = 0;
        uint32_t prevIdx = 0;
    };
    struct MatchedPair {
        uint32_t prevIdx;
        uint32_t curIdx;
        Quat4 deltaQ;
        double deltaR[9];
        double deltaT[3];
        double rotDeg;
        double distToCam;
    };

    std::vector<uint32_t> slotToPrev;
    std::vector<uint32_t> slotStamp;
    uint32_t currentStamp = 0;
    std::vector<SigEntry> prevBySig;
    std::vector<MatchedPair> pairs;
    std::vector<size_t> inliers;

    void resetSlotTable(size_t maxSlots) {
        if (slotToPrev.size() < maxSlots) {
            slotToPrev.resize(maxSlots, 0u);
            slotStamp.resize(maxSlots, 0u);
        }
        ++currentStamp;
        if (currentStamp == 0u) {
            std::fill(slotStamp.begin(), slotStamp.end(), 0u);
            currentStamp = 1u;
        }
    }
};

// Refines rigid rotation R (X_prev - prevMean ≈ R * (X_cur - curMean)) from float32 inlier
// positions via 3x3 Kabsch/SVD (symmetric Jacobi eigendecomposition of H^T * H).
// Guarantees proper rotation det(R) == +1 and ||R^T R - I||_inf < 1e-5; returns false on
// collinear/degenerate clusters so caller can safely fall back to qMean.
inline bool refineRigidRotationKabsch(
    const std::vector<InstancePose>& prevPoses,
    const std::vector<InstancePose>& curPoses,
    const std::vector<StationMotionScratch::MatchedPair>& pairs,
    const std::vector<size_t>& inliers,
    const double (&curMean)[3],
    const double (&prevMean)[3],
    double (&outR)[9])
{
    double H[3][3]{};
    for (size_t idx : inliers) {
        const auto& mp = pairs[idx];
        const InstancePose& cur = curPoses[mp.curIdx];
        const InstancePose& prev = prevPoses[mp.prevIdx];
        const double px = static_cast<double>(cur.pos[0]) - curMean[0];
        const double py = static_cast<double>(cur.pos[1]) - curMean[1];
        const double pz = static_cast<double>(cur.pos[2]) - curMean[2];
        const double qx = static_cast<double>(prev.pos[0]) - prevMean[0];
        const double qy = static_cast<double>(prev.pos[1]) - prevMean[1];
        const double qz = static_cast<double>(prev.pos[2]) - prevMean[2];
        H[0][0] += qx * px; H[0][1] += qx * py; H[0][2] += qx * pz;
        H[1][0] += qy * px; H[1][1] += qy * py; H[1][2] += qy * pz;
        H[2][0] += qz * px; H[2][1] += qz * py; H[2][2] += qz * pz;
    }

    double maxAbsH = 0.0;
    for (int r = 0; r < 3; ++r) {
        for (int c = 0; c < 3; ++c) {
            if (!std::isfinite(H[r][c])) return false;
            maxAbsH = (std::max)(maxAbsH, std::fabs(H[r][c]));
        }
    }
    if (!(maxAbsH > 1e-6)) return false;

    const double invScale = 1.0 / maxAbsH;
    double Hs[3][3]{};
    for (int r = 0; r < 3; ++r) {
        for (int c = 0; c < 3; ++c) {
            Hs[r][c] = H[r][c] * invScale;
        }
    }

    // S = Hs^T * Hs (symmetric positive semi-definite 3x3).
    double S[3][3]{};
    for (int r = 0; r < 3; ++r) {
        for (int c = r; c < 3; ++c) {
            const double val = Hs[0][r] * Hs[0][c] + Hs[1][r] * Hs[1][c] + Hs[2][r] * Hs[2][c];
            S[r][c] = val;
            S[c][r] = val;
        }
    }

    double V[3][3] = {
        {1.0, 0.0, 0.0},
        {0.0, 1.0, 0.0},
        {0.0, 0.0, 1.0}
    };
    for (int sweep = 0; sweep < 50; ++sweep) {
        int p = 0, q = 1;
        double maxOff = std::fabs(S[0][1]);
        if (std::fabs(S[0][2]) > maxOff) { maxOff = std::fabs(S[0][2]); p = 0; q = 2; }
        if (std::fabs(S[1][2]) > maxOff) { maxOff = std::fabs(S[1][2]); p = 1; q = 2; }
        if (maxOff <= 1e-15) break;

        const double app = S[p][p];
        const double aqq = S[q][q];
        const double apq = S[p][q];
        const double tau = (aqq - app) / (2.0 * apq);
        const double t = (tau >= 0.0)
            ? (1.0 / (tau + std::sqrt(1.0 + tau * tau)))
            : (-1.0 / (-tau + std::sqrt(1.0 + tau * tau)));
        const double c = 1.0 / std::sqrt(1.0 + t * t);
        const double s = t * c;

        const int r = 3 - p - q;
        const double arp = S[r][p];
        const double arq = S[r][q];
        S[p][p] = app - t * apq;
        S[q][q] = aqq + t * apq;
        S[p][q] = 0.0;
        S[q][p] = 0.0;
        S[r][p] = c * arp - s * arq;
        S[p][r] = S[r][p];
        S[r][q] = s * arp + c * arq;
        S[q][r] = S[r][q];

        for (int i = 0; i < 3; ++i) {
            const double vip = V[i][p];
            const double viq = V[i][q];
            V[i][p] = c * vip - s * viq;
            V[i][q] = s * vip + c * viq;
        }
    }

    // Sort eigenpairs descending: eval[order[0]] >= eval[order[1]] >= eval[order[2]].
    int order[3] = {0, 1, 2};
    const double evals[3] = {S[0][0], S[1][1], S[2][2]};
    if (evals[order[0]] < evals[order[1]]) std::swap(order[0], order[1]);
    if (evals[order[1]] < evals[order[2]]) std::swap(order[1], order[2]);
    if (evals[order[0]] < evals[order[1]]) std::swap(order[0], order[1]);

    double Vs[3][3]{};
    for (int col = 0; col < 3; ++col) {
        for (int row = 0; row < 3; ++row) {
            Vs[row][col] = V[row][order[col]];
        }
    }
    const double detV =
        Vs[0][0] * (Vs[1][1] * Vs[2][2] - Vs[1][2] * Vs[2][1]) -
        Vs[0][1] * (Vs[1][0] * Vs[2][2] - Vs[1][2] * Vs[2][0]) +
        Vs[0][2] * (Vs[1][0] * Vs[2][1] - Vs[1][1] * Vs[2][0]);
    if (!std::isfinite(detV) || std::fabs(detV) < 0.5) return false;
    if (detV < 0.0) {
        Vs[0][2] = -Vs[0][2];
        Vs[1][2] = -Vs[1][2];
        Vs[2][2] = -Vs[2][2];
    }

    // Conditioning check: need at least two well-conditioned singular values
    // (coplanar decks are valid because the 3rd axis is uniquely fixed by right-hand rule;
    // collinear clusters have sigma1 ~ 0 and must fall back to qMean).
    const double ev0 = evals[order[0]];
    const double ev1 = evals[order[1]];
    if (!std::isfinite(ev0) || !std::isfinite(ev1) || ev0 <= 0.0 || ev1 <= 0.0) return false;
    const double sigma0 = maxAbsH * std::sqrt(ev0);
    const double sigma1 = maxAbsH * std::sqrt(ev1);
    if (!(sigma0 > 1e-6) || !(sigma1 > 1.0) || !(sigma1 / sigma0 > 1e-5)) {
        return false;
    }

    // Compute U[:,0] and U[:,1] from Hs * Vs, then U[:,2] = U[:,0] x U[:,1] so det(U) == +1.
    // With det(Vs) == +1 and sorted singular values, R = [u0, u1, u0 x u1] * Vs^T is always
    // the optimal proper SO(3) Kabsch rotation (automatically flipping the smallest singular value
    // if det(U_raw * Vs^T) == -1).
    double u0[3]{
        Hs[0][0] * Vs[0][0] + Hs[0][1] * Vs[1][0] + Hs[0][2] * Vs[2][0],
        Hs[1][0] * Vs[0][0] + Hs[1][1] * Vs[1][0] + Hs[1][2] * Vs[2][0],
        Hs[2][0] * Vs[0][0] + Hs[2][1] * Vs[1][0] + Hs[2][2] * Vs[2][0]
    };
    const double n0 = std::sqrt(u0[0] * u0[0] + u0[1] * u0[1] + u0[2] * u0[2]);
    if (!(n0 > 1e-9) || !std::isfinite(n0)) return false;
    u0[0] /= n0; u0[1] /= n0; u0[2] /= n0;

    double u1[3]{
        Hs[0][0] * Vs[0][1] + Hs[0][1] * Vs[1][1] + Hs[0][2] * Vs[2][1],
        Hs[1][0] * Vs[0][1] + Hs[1][1] * Vs[1][1] + Hs[1][2] * Vs[2][1],
        Hs[2][0] * Vs[0][1] + Hs[2][1] * Vs[1][1] + Hs[2][2] * Vs[2][1]
    };
    const double dot01 = u0[0] * u1[0] + u0[1] * u1[1] + u0[2] * u1[2];
    u1[0] -= dot01 * u0[0];
    u1[1] -= dot01 * u0[1];
    u1[2] -= dot01 * u0[2];
    const double n1 = std::sqrt(u1[0] * u1[0] + u1[1] * u1[1] + u1[2] * u1[2]);
    if (!(n1 > 1e-9) || !std::isfinite(n1)) return false;
    u1[0] /= n1; u1[1] /= n1; u1[2] /= n1;

    const double u2[3]{
        u0[1] * u1[2] - u0[2] * u1[1],
        u0[2] * u1[0] - u0[0] * u1[2],
        u0[0] * u1[1] - u0[1] * u1[0]
    };

    double R[9]{};
    for (int r = 0; r < 3; ++r) {
        for (int c = 0; c < 3; ++c) {
            const double val = u0[r] * Vs[c][0] + u1[r] * Vs[c][1] + u2[r] * Vs[c][2];
            if (!std::isfinite(val)) return false;
            R[r * 3 + c] = val;
        }
    }

    const double detR =
        R[0] * (R[4] * R[8] - R[5] * R[7]) -
        R[1] * (R[3] * R[8] - R[5] * R[6]) +
        R[2] * (R[3] * R[7] - R[4] * R[6]);
    if (!std::isfinite(detR) || std::fabs(detR - 1.0) >= 1e-6) return false;

    double maxOrthoErr = 0.0;
    for (int r = 0; r < 3; ++r) {
        for (int c = 0; c < 3; ++c) {
            const double dot = R[0 * 3 + r] * R[0 * 3 + c] +
                               R[1 * 3 + r] * R[1 * 3 + c] +
                               R[2 * 3 + r] * R[2 * 3 + c];
            const double target = (r == c) ? 1.0 : 0.0;
            maxOrthoErr = (std::max)(maxOrthoErr, std::fabs(dot - target));
        }
    }
    if (!std::isfinite(maxOrthoErr) || maxOrthoErr >= 1e-5) return false;

    for (int i = 0; i < 9; ++i) outR[i] = R[i];
    return true;
}

// Computes the maximum screen-space pixel difference between StationMotion reprojection
// (`record`) and static-world camera reprojection (`worldMv`) across frustum-visible
// inliers, cluster centroid, and AABB corners (strictly guarded against near-plane and
// far off-screen projective singularities).
inline double computeMaxStationWorldPxDelta(
    const CelestialRecord& record,
    const float (&bMin)[3],
    const float (&bMax)[3],
    const double (&curMean)[3],
    const CameraProjection& camNow,
    const CameraProjection& camPrev,
    uint32_t width,
    uint32_t height,
    uint32_t* outSampledCount = nullptr,
    const std::vector<InstancePose>* curPoses = nullptr,
    const std::vector<StationMotionScratch::MatchedPair>* pairs = nullptr,
    const std::vector<size_t>* inliers = nullptr)
{
    const float* n = camNow.worldFromView;
    const float* p = camPrev.worldFromView;
    const double cn[3] = {n[3], n[7], n[11]};
    const double cp[3] = {p[3], p[7], p[11]};

    // Camera-only view-space relative transform: V_prev * V_now^-1.
    double camRelR[9]{};
    double camRelT[3]{};
    const double dC[3] = {cn[0] - cp[0], cn[1] - cp[1], cn[2] - cp[2]};
    for (unsigned r = 0; r < 3; ++r) {
        const double p0 = static_cast<double>(p[0 * 4 + r]);
        const double p1 = static_cast<double>(p[1 * 4 + r]);
        const double p2 = static_cast<double>(p[2 * 4 + r]);
        for (unsigned c = 0; c < 3; ++c) {
            camRelR[r * 3 + c] = p0 * static_cast<double>(n[0 * 4 + c]) +
                                 p1 * static_cast<double>(n[1 * 4 + c]) +
                                 p2 * static_cast<double>(n[2 * 4 + c]);
        }
        camRelT[r] = p0 * dC[0] + p1 * dC[1] + p2 * dC[2];
    }

    const double wf = static_cast<double>(width);
    const double hf = static_cast<double>(height);
    const double padX = 0.10 * wf;
    const double padY = 0.10 * hf;
    double maxPxDelta = 0.0;
    uint32_t sampled = 0u;

    auto evalWorldPoint = [&](double wx, double wy, double wz) {
        const double dx = wx - cn[0];
        const double dy = wy - cn[1];
        const double dz = wz - cn[2];
        const double vx = n[0] * dx + n[4] * dy + n[8] * dz;
        const double vy = n[1] * dx + n[5] * dy + n[9] * dz;
        const double vz = n[2] * dx + n[6] * dy + n[10] * dz;
        // StationMotion only applies beyond kStationMinDepthZ; reject near-plane points
        // so projective division never explodes on near/behind-camera AABB corners.
        if (!(vz >= static_cast<double>(kStationMinDepthZ))) return;

        const double curPx = (static_cast<double>(camNow.scaleX) * (vx / vz) + 1.0) * 0.5 * wf;
        const double curPy = (1.0 - static_cast<double>(camNow.scaleY) * (vy / vz)) * 0.5 * hf;
        if (!std::isfinite(curPx) || !std::isfinite(curPy) ||
            curPx < -padX || curPx > wf + padX ||
            curPy < -padY || curPy > hf + padY) {
            return;
        }

        const double stX = record.relRow0[0] * vx + record.relRow0[1] * vy + record.relRow0[2] * vz + record.relRow0[3];
        const double stY = record.relRow1[0] * vx + record.relRow1[1] * vy + record.relRow1[2] * vz + record.relRow1[3];
        const double stZ = record.relRow2[0] * vx + record.relRow2[1] * vy + record.relRow2[2] * vz + record.relRow2[3];

        const double wX = camRelR[0] * vx + camRelR[1] * vy + camRelR[2] * vz + camRelT[0];
        const double wY = camRelR[3] * vx + camRelR[4] * vy + camRelR[5] * vz + camRelT[1];
        const double wZ = camRelR[6] * vx + camRelR[7] * vy + camRelR[8] * vz + camRelT[2];
        if (!(stZ >= 1.0) || !(wZ >= 1.0)) return;

        const double stPx = (static_cast<double>(camPrev.scaleX) * (stX / stZ) + 1.0) * 0.5 * wf;
        const double stPy = (1.0 - static_cast<double>(camPrev.scaleY) * (stY / stZ)) * 0.5 * hf;
        const double wPx  = (static_cast<double>(camPrev.scaleX) * (wX / wZ) + 1.0) * 0.5 * wf;
        const double wPy  = (1.0 - static_cast<double>(camPrev.scaleY) * (wY / wZ)) * 0.5 * hf;
        const double delta = std::hypot(stPx - wPx, stPy - wPy);
        if (std::isfinite(delta)) {
            maxPxDelta = (std::max)(maxPxDelta, delta);
            ++sampled;
        }
    };

    if (curPoses && pairs && inliers && !inliers->empty()) {
        const size_t step = (std::max<size_t>)(1u, inliers->size() / 64u);
        for (size_t i = 0; i < inliers->size(); i += step) {
            const auto& mp = (*pairs)[(*inliers)[i]];
            const auto& cur = (*curPoses)[mp.curIdx];
            evalWorldPoint(static_cast<double>(cur.pos[0]),
                           static_cast<double>(cur.pos[1]),
                           static_cast<double>(cur.pos[2]));
        }
    }
    for (unsigned ci = 0; ci < 8u; ++ci) {
        evalWorldPoint(
            (ci & 1u) ? static_cast<double>(bMax[0]) : static_cast<double>(bMin[0]),
            (ci & 2u) ? static_cast<double>(bMax[1]) : static_cast<double>(bMin[1]),
            (ci & 4u) ? static_cast<double>(bMax[2]) : static_cast<double>(bMin[2]));
    }
    evalWorldPoint(curMean[0], curMean[1], curMean[2]);

    if (outSampledCount) *outSampledCount = sampled;
    return maxPxDelta;
}

// Detects the dominant rigid rotating body (station) between prevPoses and curPoses
// via flat direct-indexed slot lookup + sorted signature matching and consensus clustering.
inline StationMotionSolution solveRotatingStation(
    const std::vector<InstancePose>& prevPoses,
    const std::vector<InstancePose>& curPoses,
    const CameraProjection& camNow,
    const CameraProjection& camPrev,
    uint32_t width,
    uint32_t height,
    StationMotionScratch* externalScratch = nullptr)
{
    StationMotionSolution sol{};
    if (prevPoses.size() < kMinStationClusterInliers || curPoses.size() < kMinStationClusterInliers) {
        return sol;
    }

    StationMotionScratch localScratch;
    StationMotionScratch& scratch = externalScratch ? *externalScratch : localScratch;

    uint32_t maxSlot = 0u;
    for (const auto& p : prevPoses) {
        if (p.slot > maxSlot) maxSlot = p.slot;
    }
    const size_t slotCap = (std::min<size_t>)(static_cast<size_t>(maxSlot) + 1u, kMaxInstancePoolRecords);
    scratch.resetSlotTable(slotCap);
    scratch.prevBySig.clear();
    scratch.prevBySig.reserve(prevPoses.size());

    const uint32_t stamp = scratch.currentStamp;
    for (uint32_t i = 0; i < static_cast<uint32_t>(prevPoses.size()); ++i) {
        const uint32_t s = prevPoses[i].slot;
        if (s < slotCap) {
            scratch.slotToPrev[s] = i;
            scratch.slotStamp[s] = stamp;
        }
        scratch.prevBySig.push_back({prevPoses[i].signature, i});
    }
    std::sort(scratch.prevBySig.begin(), scratch.prevBySig.end(),
        [](const StationMotionScratch::SigEntry& a, const StationMotionScratch::SigEntry& b) {
            return a.signature < b.signature;
        });

    using MatchedPair = StationMotionScratch::MatchedPair;

    const double camX = camNow.worldFromView[3];
    const double camY = camNow.worldFromView[7];
    const double camZ = camNow.worldFromView[11];

    auto& pairs = scratch.pairs;
    pairs.clear();
    pairs.reserve(curPoses.size());

    for (uint32_t ci = 0; ci < static_cast<uint32_t>(curPoses.size()); ++ci) {
        const InstancePose& cur = curPoses[ci];
        const double dcx = static_cast<double>(cur.pos[0]) - camX;
        const double dcy = static_cast<double>(cur.pos[1]) - camY;
        const double dcz = static_cast<double>(cur.pos[2]) - camZ;
        const double distToCam = std::sqrt(dcx * dcx + dcy * dcy + dcz * dcz);
        // Skip close cockpit/ship records near the camera.
        if (distToCam < 12.0) continue;

        uint32_t matchedPrev = ~0u;
        // 1. Fast O(1) direct-indexed same-slot check.
        if (cur.slot < slotCap && scratch.slotStamp[cur.slot] == stamp) {
            const uint32_t pi = scratch.slotToPrev[cur.slot];
            const InstancePose& p = prevPoses[pi];
            if (p.signature == cur.signature) {
                const double dx = static_cast<double>(cur.pos[0]) - p.pos[0];
                const double dy = static_cast<double>(cur.pos[1]) - p.pos[1];
                const double dz = static_cast<double>(cur.pos[2]) - p.pos[2];
                const double d2 = dx * dx + dy * dy + dz * dz;
                if (d2 <= 900.0) { // <= 30 m/frame
                    matchedPrev = pi;
                }
            }
        }
        // 2. Sorted signature + spatial nearest-neighbor fallback for repacked pools.
        if (matchedPrev == ~0u) {
            auto it = std::lower_bound(scratch.prevBySig.begin(), scratch.prevBySig.end(), cur.signature,
                [](const StationMotionScratch::SigEntry& e, uint64_t sig) { return e.signature < sig; });
            if (it != scratch.prevBySig.end() && it->signature == cur.signature) {
                double bestD2 = 225.0; // <= 15 m/frame
                double secondD2 = 1e30;
                uint32_t bestIdx = ~0u;
                uint32_t checked = 0u;
                for (; it != scratch.prevBySig.end() && it->signature == cur.signature && checked < 16u; ++it, ++checked) {
                    const uint32_t pi = it->prevIdx;
                    const InstancePose& p = prevPoses[pi];
                    const double dx = static_cast<double>(cur.pos[0]) - p.pos[0];
                    const double dy = static_cast<double>(cur.pos[1]) - p.pos[1];
                    const double dz = static_cast<double>(cur.pos[2]) - p.pos[2];
                    const double d2 = dx * dx + dy * dy + dz * dz;
                    if (d2 < bestD2) {
                        secondD2 = bestD2;
                        bestD2 = d2;
                        bestIdx = pi;
                    } else if (d2 < secondD2) {
                        secondD2 = d2;
                    }
                }
                if (bestIdx != ~0u && (secondD2 > bestD2 * 4.0 || secondD2 > 4.0)) {
                    matchedPrev = bestIdx;
                }
            }
        }
        if (matchedPrev == ~0u) continue;

        const InstancePose& prev = prevPoses[matchedPrev];
        // deltaQ = q_prev * conj(q_cur) maps current orientation to previous orientation.
        const Quat4 dq = canonicalizeQuat(quatMul(prev.q, quatConjugate(cur.q)));
        const double rotDeg = quatAngleDeg(dq);
        if (rotDeg < kMinStationRotDegPerFrame || rotDeg > kMaxStationRotDegPerFrame) continue;

        MatchedPair mp{};
        mp.prevIdx = matchedPrev;
        mp.curIdx = ci;
        mp.deltaQ = dq;
        mp.rotDeg = rotDeg;
        mp.distToCam = distToCam;
        quatToMat3(dq, mp.deltaR);
        mp.deltaT[0] = prev.pos[0] - (mp.deltaR[0] * cur.pos[0] + mp.deltaR[1] * cur.pos[1] + mp.deltaR[2] * cur.pos[2]);
        mp.deltaT[1] = prev.pos[1] - (mp.deltaR[3] * cur.pos[0] + mp.deltaR[4] * cur.pos[1] + mp.deltaR[5] * cur.pos[2]);
        mp.deltaT[2] = prev.pos[2] - (mp.deltaR[6] * cur.pos[0] + mp.deltaR[7] * cur.pos[1] + mp.deltaR[8] * cur.pos[2]);
        pairs.push_back(mp);
    }

    if (pairs.size() < kMinStationClusterInliers) {
        return sol;
    }

    // Consensus search over bounded evenly-spaced seeds (O(K * N), K <= 24).
    const size_t nPairs = pairs.size();
    const size_t step = (std::max<size_t>)(1u, nPairs / 24u);
    size_t bestSeed = 0;
    uint32_t bestCount = 0;

    for (size_t s = 0; s < nPairs; s += step) {
        const MatchedPair& seed = pairs[s];
        uint32_t count = 0;
        for (size_t j = 0; j < nPairs; ++j) {
            const MatchedPair& cand = pairs[j];
            const Quat4 qDiff = canonicalizeQuat(quatMul(seed.deltaQ, quatConjugate(cand.deltaQ)));
            if (quatAngleDeg(qDiff) > 0.08) continue;

            const InstancePose& cur = curPoses[cand.curIdx];
            const InstancePose& prev = prevPoses[cand.prevIdx];
            const double px = seed.deltaR[0] * cur.pos[0] + seed.deltaR[1] * cur.pos[1] + seed.deltaR[2] * cur.pos[2] + seed.deltaT[0];
            const double py = seed.deltaR[3] * cur.pos[0] + seed.deltaR[4] * cur.pos[1] + seed.deltaR[5] * cur.pos[2] + seed.deltaT[1];
            const double pz = seed.deltaR[6] * cur.pos[0] + seed.deltaR[7] * cur.pos[1] + seed.deltaR[8] * cur.pos[2] + seed.deltaT[2];
            const double ex = px - prev.pos[0];
            const double ey = py - prev.pos[1];
            const double ez = pz - prev.pos[2];
            const double tol = (std::max)(0.25, 0.002 * cand.distToCam);
            if (ex * ex + ey * ey + ez * ez <= tol * tol) {
                ++count;
            }
        }
        if (count > bestCount) {
            bestCount = count;
            bestSeed = s;
        }
    }

    if (bestCount < kMinStationClusterInliers) {
        return sol;
    }

    // Collect inliers, refine mean quaternion & centroid translation, and compute spatial span.
    const MatchedPair& seed = pairs[bestSeed];
    Quat4 qSum{0.0, 0.0, 0.0, 0.0};
    double curMean[3]{0.0, 0.0, 0.0};
    double prevMean[3]{0.0, 0.0, 0.0};
    float bMin[3]{1e30f, 1e30f, 1e30f};
    float bMax[3]{-1e30f, -1e30f, -1e30f};
    auto& inliers = scratch.inliers;
    inliers.clear();
    inliers.reserve(bestCount);

    for (size_t j = 0; j < nPairs; ++j) {
        const MatchedPair& cand = pairs[j];
        const Quat4 qDiff = canonicalizeQuat(quatMul(seed.deltaQ, quatConjugate(cand.deltaQ)));
        if (quatAngleDeg(qDiff) > 0.08) continue;

        const InstancePose& cur = curPoses[cand.curIdx];
        const InstancePose& prev = prevPoses[cand.prevIdx];
        const double px = seed.deltaR[0] * cur.pos[0] + seed.deltaR[1] * cur.pos[1] + seed.deltaR[2] * cur.pos[2] + seed.deltaT[0];
        const double py = seed.deltaR[3] * cur.pos[0] + seed.deltaR[4] * cur.pos[1] + seed.deltaR[5] * cur.pos[2] + seed.deltaT[1];
        const double pz = seed.deltaR[6] * cur.pos[0] + seed.deltaR[7] * cur.pos[1] + seed.deltaR[8] * cur.pos[2] + seed.deltaT[2];
        const double ex = px - prev.pos[0];
        const double ey = py - prev.pos[1];
        const double ez = pz - prev.pos[2];
        const double tol = (std::max)(0.25, 0.002 * cand.distToCam);
        if (ex * ex + ey * ey + ez * ez > tol * tol) continue;

        inliers.push_back(j);
        const double sign = (cand.deltaQ.x * seed.deltaQ.x + cand.deltaQ.y * seed.deltaQ.y +
                             cand.deltaQ.z * seed.deltaQ.z + cand.deltaQ.w * seed.deltaQ.w) < 0.0 ? -1.0 : 1.0;
        qSum.x += sign * cand.deltaQ.x;
        qSum.y += sign * cand.deltaQ.y;
        qSum.z += sign * cand.deltaQ.z;
        qSum.w += sign * cand.deltaQ.w;

        for (unsigned a = 0; a < 3; ++a) {
            curMean[a] += cur.pos[a];
            prevMean[a] += prev.pos[a];
            bMin[a] = (std::min)(bMin[a], cur.pos[a]);
            bMax[a] = (std::max)(bMax[a], cur.pos[a]);
        }
    }

    if (inliers.size() < kMinStationClusterInliers) {
        return sol;
    }

    const float spanX = bMax[0] - bMin[0];
    const float spanY = bMax[1] - bMin[1];
    const float spanZ = bMax[2] - bMin[2];
    const float spatialSpan = std::sqrt(spanX * spanX + spanY * spanY + spanZ * spanZ);
    if (spatialSpan < kMinStationSpatialSpanM) {
        return sol; // Too small to be a rotating station (e.g. a single ship).
    }
    double finalSpan = static_cast<double>(spatialSpan);

    const double invN = 1.0 / static_cast<double>(inliers.size());
    for (unsigned a = 0; a < 3; ++a) {
        curMean[a] *= invN;
        prevMean[a] *= invN;
    }

    const Quat4 qMean = canonicalizeQuat(qSum);
    double refR[9]{};
    quatToMat3(qMean, refR);
    auto computeTrans = [&](const double (&R)[9], double (&T)[3]) {
        T[0] = prevMean[0] - (R[0] * curMean[0] + R[1] * curMean[1] + R[2] * curMean[2]);
        T[1] = prevMean[1] - (R[3] * curMean[0] + R[4] * curMean[1] + R[5] * curMean[2]);
        T[2] = prevMean[2] - (R[6] * curMean[0] + R[7] * curMean[1] + R[8] * curMean[2]);
    };
    double refT[3]{};
    computeTrans(refR, refT);

    auto computeRmsAndDist = [&](const double (&R)[9], const double (&T)[3],
                                 double& outMeanDist, double& outMaxDist) -> double {
        double sumErrSq = 0.0;
        double mDist = 0.0;
        double xDist = 0.0;
        for (size_t idx : inliers) {
            const MatchedPair& mp = pairs[idx];
            const InstancePose& cur = curPoses[mp.curIdx];
            const InstancePose& prev = prevPoses[mp.prevIdx];
            const double px = R[0] * cur.pos[0] + R[1] * cur.pos[1] + R[2] * cur.pos[2] + T[0];
            const double py = R[3] * cur.pos[0] + R[4] * cur.pos[1] + R[5] * cur.pos[2] + T[1];
            const double pz = R[6] * cur.pos[0] + R[7] * cur.pos[1] + R[8] * cur.pos[2] + T[2];
            const double ex = px - prev.pos[0];
            const double ey = py - prev.pos[1];
            const double ez = pz - prev.pos[2];
            sumErrSq += ex * ex + ey * ey + ez * ez;
            mDist += mp.distToCam;
            if (mp.distToCam > xDist) xDist = mp.distToCam;
        }
        outMeanDist = mDist * invN;
        outMaxDist = xDist;
        return std::sqrt(sumErrSq * invN);
    };

    double meanDist = 0.0;
    double maxDist = 0.0;
    double rmsErr = computeRmsAndDist(refR, refT, meanDist, maxDist);

    // Refine rotation from float32 3D inlier positions (eliminates coherent unorm16
    // quaternion quantization steps on large structures like Fleet Carriers).
    bool usedKabsch = false;
    double kabschR[9]{};
    if (refineRigidRotationKabsch(prevPoses, curPoses, pairs, inliers, curMean, prevMean, kabschR)) {
        double kabschT[3]{};
        computeTrans(kabschR, kabschT);
        double kMeanDist = 0.0;
        double kMaxDist = 0.0;
        const double kabschRms = computeRmsAndDist(kabschR, kabschT, kMeanDist, kMaxDist);
        if (std::isfinite(kabschRms) && kabschRms <= rmsErr + 1e-6) {
            for (int i = 0; i < 9; ++i) refR[i] = kabschR[i];
            for (int i = 0; i < 3; ++i) refT[i] = kabschT[i];
            rmsErr = kabschRms;
            usedKabsch = true;
        }
    }

    // One-step robust outlier trimming: if noisy/drifting instances inflated RMS, trim
    // residuals above max(0.15m, 2.5 * medianErr) and refit Kabsch on the clean core.
    if (rmsErr > 0.05 && inliers.size() >= kMinStationClusterInliers + 4u) {
        std::vector<double> errs;
        errs.reserve(inliers.size());
        for (size_t idx : inliers) {
            const MatchedPair& mp = pairs[idx];
            const InstancePose& cur = curPoses[mp.curIdx];
            const InstancePose& prev = prevPoses[mp.prevIdx];
            const double px = refR[0] * cur.pos[0] + refR[1] * cur.pos[1] + refR[2] * cur.pos[2] + refT[0];
            const double py = refR[3] * cur.pos[0] + refR[4] * cur.pos[1] + refR[5] * cur.pos[2] + refT[1];
            const double pz = refR[6] * cur.pos[0] + refR[7] * cur.pos[1] + refR[8] * cur.pos[2] + refT[2];
            errs.push_back(std::sqrt((px - prev.pos[0]) * (px - prev.pos[0]) +
                                     (py - prev.pos[1]) * (py - prev.pos[1]) +
                                     (pz - prev.pos[2]) * (pz - prev.pos[2])));
        }
        std::vector<double> sortedErrs = errs;
        const size_t mid = sortedErrs.size() / 2u;
        std::nth_element(sortedErrs.begin(), sortedErrs.begin() + mid, sortedErrs.end());
        const double trimThresh = (std::max)(0.15, 2.5 * sortedErrs[mid]);

        std::vector<size_t> trimmed;
        trimmed.reserve(inliers.size());
        double tCurMean[3]{0.0, 0.0, 0.0};
        double tPrevMean[3]{0.0, 0.0, 0.0};
        float tMin[3]{1e30f, 1e30f, 1e30f};
        float tMax[3]{-1e30f, -1e30f, -1e30f};
        for (size_t k = 0; k < inliers.size(); ++k) {
            if (errs[k] <= trimThresh) {
                const size_t idx = inliers[k];
                trimmed.push_back(idx);
                const MatchedPair& mp = pairs[idx];
                const InstancePose& cur = curPoses[mp.curIdx];
                const InstancePose& prev = prevPoses[mp.prevIdx];
                for (unsigned a = 0; a < 3; ++a) {
                    tCurMean[a] += cur.pos[a];
                    tPrevMean[a] += prev.pos[a];
                    tMin[a] = (std::min)(tMin[a], cur.pos[a]);
                    tMax[a] = (std::max)(tMax[a], cur.pos[a]);
                }
            }
        }
        if (trimmed.size() < inliers.size() && trimmed.size() >= kMinStationClusterInliers) {
            const float tSpan = std::sqrt(
                (tMax[0] - tMin[0]) * (tMax[0] - tMin[0]) +
                (tMax[1] - tMin[1]) * (tMax[1] - tMin[1]) +
                (tMax[2] - tMin[2]) * (tMax[2] - tMin[2]));
            if (tSpan >= kMinStationSpatialSpanM) {
                const double tInvN = 1.0 / static_cast<double>(trimmed.size());
                for (unsigned a = 0; a < 3; ++a) {
                    tCurMean[a] *= tInvN;
                    tPrevMean[a] *= tInvN;
                }
                double trimR[9]{};
                if (refineRigidRotationKabsch(prevPoses, curPoses, pairs, trimmed, tCurMean, tPrevMean, trimR)) {
                    double trimT[3]{
                        tPrevMean[0] - (trimR[0] * tCurMean[0] + trimR[1] * tCurMean[1] + trimR[2] * tCurMean[2]),
                        tPrevMean[1] - (trimR[3] * tCurMean[0] + trimR[4] * tCurMean[1] + trimR[5] * tCurMean[2]),
                        tPrevMean[2] - (trimR[6] * tCurMean[0] + trimR[7] * tCurMean[1] + trimR[8] * tCurMean[2])
                    };
                    double tSumErrSq = 0.0, tMeanDist = 0.0, tMaxDist = 0.0;
                    for (size_t idx : trimmed) {
                        const MatchedPair& mp = pairs[idx];
                        const InstancePose& cur = curPoses[mp.curIdx];
                        const InstancePose& prev = prevPoses[mp.prevIdx];
                        const double px = trimR[0] * cur.pos[0] + trimR[1] * cur.pos[1] + trimR[2] * cur.pos[2] + trimT[0];
                        const double py = trimR[3] * cur.pos[0] + trimR[4] * cur.pos[1] + trimR[5] * cur.pos[2] + trimT[1];
                        const double pz = trimR[6] * cur.pos[0] + trimR[7] * cur.pos[1] + trimR[8] * cur.pos[2] + trimT[2];
                        tSumErrSq += (px - prev.pos[0]) * (px - prev.pos[0]) +
                                     (py - prev.pos[1]) * (py - prev.pos[1]) +
                                     (pz - prev.pos[2]) * (pz - prev.pos[2]);
                        tMeanDist += mp.distToCam;
                        if (mp.distToCam > tMaxDist) tMaxDist = mp.distToCam;
                    }
                    const double trimRms = std::sqrt(tSumErrSq * tInvN);
                    if (std::isfinite(trimRms) && trimRms < rmsErr) {
                        inliers.swap(trimmed);
                        for (int i = 0; i < 9; ++i) refR[i] = trimR[i];
                        for (int i = 0; i < 3; ++i) {
                            refT[i] = trimT[i];
                            curMean[i] = tCurMean[i];
                            prevMean[i] = tPrevMean[i];
                            bMin[i] = tMin[i];
                            bMax[i] = tMax[i];
                        }
                        rmsErr = trimRms;
                        meanDist = tMeanDist * tInvN;
                        maxDist = tMaxDist;
                        finalSpan = static_cast<double>(tSpan);
                        usedKabsch = true;
                    }
                }
            }
        }
    }

    const double maxRmsM = (std::min)(0.35, (std::max)(0.12, 0.0005 * meanDist));
    if (rmsErr > maxRmsM || (!usedKabsch && rmsErr > 0.20)) {
        return sol;
    }

    // Recompute rotation angle from the refined refR and re-verify thresholds.
    // This rejects false triggers where only quantized unorm16 quaternions crossed the
    // threshold while float32 positions remained stationary.
    const double traceRef = refR[0] + refR[4] + refR[8];
    const double refinedRotDeg =
        std::acos(std::clamp((traceRef - 1.0) * 0.5, -1.0, 1.0)) * 57.29577951308232;
    if (!std::isfinite(refinedRotDeg) ||
        refinedRotDeg < kMinStationRotDegPerFrame ||
        refinedRotDeg > kMaxStationRotDegPerFrame) {
        return sol;
    }

    CelestialRecord record{};
    if (!buildStationMotionRecord(refR, refT, bMin, bMax, camNow, camPrev, width, height, &record)) {
        return sol;
    }

    const double viewTrace = static_cast<double>(record.relRow0[0]) +
                             static_cast<double>(record.relRow1[1]) +
                             static_cast<double>(record.relRow2[2]);
    const double viewRotDeg = std::acos(std::clamp((viewTrace - 1.0) * 0.5, -1.0, 1.0)) * 57.29577951308232;
    const double viewTransM = std::sqrt(
        static_cast<double>(record.relRow0[3]) * record.relRow0[3] +
        static_cast<double>(record.relRow1[3]) * record.relRow1[3] +
        static_cast<double>(record.relRow2[3]) * record.relRow2[3]);

    // Reject near-camera rigid clusters that co-rotate with the player's own camera
    // (e.g. exterior hull/attachments on a large player ship during pitch/roll/yaw,
    // allowing modest cockpit head-lag and 1-frame t33 lever-arm lag).
    const double camDx = static_cast<double>(camNow.worldFromView[3]) - camPrev.worldFromView[3];
    const double camDy = static_cast<double>(camNow.worldFromView[7]) - camPrev.worldFromView[7];
    const double camDz = static_cast<double>(camNow.worldFromView[11]) - camPrev.worldFromView[11];
    const double camStepM = std::sqrt(camDx * camDx + camDy * camDy + camDz * camDz);
    const bool isPlayerShipScale =
        (maxDist < 280.0 && meanDist < 180.0) ||
        (finalSpan < 260.0 && maxDist < 320.0);
    if (isPlayerShipScale &&
        viewRotDeg < (std::max)(0.035, 0.35 * refinedRotDeg) &&
        viewTransM < (std::max)(0.50, 0.45 * camStepM)) {
        return sol;
    }

    // Suppress subpixel/no-op or fully off-screen overrides regardless of cluster distance:
    // if no station sample falls inside the visible frustum (sampledCount == 0) or
    // StationMotion differs from static-world camera reprojection by < 0.15 px, keep worldMv.
    uint32_t sampledCount = 0u;
    const double maxPxDelta = computeMaxStationWorldPxDelta(
        record, bMin, bMax, curMean, camNow, camPrev, width, height, &sampledCount,
        &curPoses, &pairs, &inliers);
    if (sampledCount == 0u || maxPxDelta < 0.15) {
        return sol;
    }

    sol.valid = true;
    sol.usedKabsch = usedKabsch;
    sol.inlierCount = static_cast<uint32_t>(inliers.size());
    sol.rotationDeg = refinedRotDeg;
    sol.rmsErrorM = rmsErr;
    sol.maxPxDelta = maxPxDelta;
    sol.spatialSpanM = finalSpan;
    sol.meanDistM = meanDist;
    sol.maxDistM = maxDist;
    sol.viewRotDeg = viewRotDeg;
    sol.viewTransM = viewTransM;
    for (int i = 0; i < 9; ++i) sol.deltaR[i] = refR[i];
    for (int i = 0; i < 3; ++i) {
        sol.deltaT[i] = refT[i];
        sol.bboxMin[i] = bMin[i];
        sol.bboxMax[i] = bMax[i];
    }
    sol.record = record;
    return sol;
}

#ifdef _WIN32
// Pure-D3D11 rotating station motion tracker.
// Bounces dynamic 336-byte-stride t33 instance pool WRITE_DISCARD maps through cached RAM
// to avoid WC BAR reads, tracks per-frame rigid pose consensus, and uploads a single
// CelestialRecord into MotionPass's t4 slot in normal space.
class StationMotionTracker {
public:
    bool initialize(ID3D11Device* device);
    bool isInitialized() const { return device_ != nullptr; }
    void shutdown();
    void resetHistory();

    // Called from observedMap for dynamic 336-byte structured buffers mapped WRITE_DISCARD.
    // Returns cached RAM bounce pointer (or realPtr unchanged if declined).
    void* onMapDiscard(ID3D11Resource* resource, ID3D11DeviceContext* context,
                       void* realPtr, uint32_t byteWidth);

    // Called from observedUnmap BEFORE forwarding to real Unmap.
    // Flushes sequential memcpy into real WC pointer if this resource had an active lease,
    // and schedules pose extraction from cached RAM after real Unmap completes.
    bool flushBeforeUnmap(ID3D11Resource* resource, ID3D11DeviceContext* context,
                          uint64_t* outLeaseToken);

    // Called from observedUnmap AFTER forwarding to real Unmap when flushBeforeUnmap returned true.
    void extractAfterUnmap(uint64_t leaseToken, uint64_t frame,
                           bool extractStationPoses = true,
                           void (*onRawSnapshot)(void* user, ID3D11Resource* res,
                                                 const uint8_t* data, size_t bytes) = nullptr,
                           void* user = nullptr);

    // Solves rotating station rigid motion for the current frame and uploads to GPU SRV.
    // Always promotes current snapshot -> previous snapshot for the next frame.
    bool solveAndUpload(ID3D11DeviceContext* context,
                        ID3D11Device* device,
                        const CameraProjection& camNow,
                        const CameraProjection& camPrev,
                        uint32_t width,
                        uint32_t height,
                        bool reset);

    // Advances frame snapshots without solving (e.g., on foot or in Supercruise).
    void commitFrameWithoutSolve(bool reset);

    ID3D11ShaderResourceView* recordsSrv() const { return active_ ? srv_.Get() : nullptr; }
    uint32_t recordCount() const { return active_ ? 1u : 0u; }
    uint32_t lastInlierCount() const { return lastInlierCount_; }
    double lastRotationDeg() const { return lastRotationDeg_; }

private:
    struct BounceLease {
        ID3D11Resource* resource = nullptr;
        ID3D11DeviceContext* context = nullptr;
        void* realPtr = nullptr;
        uint32_t byteWidth = 0;
        uint64_t token = 0;
        bool active = false;
        std::vector<uint8_t> ramBuffer;
    };

    static constexpr size_t kMaxLeases = 4;
    static constexpr size_t kMaxTrackedPools = 4;

    struct PoolSlot {
        ID3D11Resource* resource = nullptr;
        uint64_t curFrame = ~0ull;
        uint64_t lastSeenFrame = 0;
        std::vector<InstancePose> prevPoses;
        std::vector<InstancePose> curPoses;
    };

    std::mutex mutex_;
    std::atomic<uint32_t> activeLeaseCount_{0};
    std::array<BounceLease, kMaxLeases> leases_{};
    uint64_t nextToken_ = 1;

    std::array<PoolSlot, kMaxTrackedPools> pools_{};
    ID3D11Resource* lockedPoolRes_ = nullptr;
    uint64_t solveSeq_ = 0;
    std::vector<InstancePose> scratchPoses_;
    StationMotionScratch solverScratch_;

    Microsoft::WRL::ComPtr<ID3D11Device> device_;
    Microsoft::WRL::ComPtr<ID3D11Buffer> buffer_;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> srv_;
    bool active_ = false;
    bool loggedActive_ = false;
    StationMotionTemporalGate temporalGate_{};
    StationMotionCoastState coast_{};
    uint32_t lastInlierCount_ = 0;
    double lastRotationDeg_ = 0.0;
    uint64_t diagFrameCounter_ = 0;
};
#endif

} // namespace edpe
