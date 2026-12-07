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
inline constexpr uint32_t kMinStationConsecutiveFrames = 3u;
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
    uint32_t inlierCount = 0;
    double rotationDeg = 0.0;
    double rmsErrorM = 0.0;
    double deltaR[9]{1.0, 0.0, 0.0, 0.0, 1.0, 0.0, 0.0, 0.0, 1.0}; // X_prev = deltaR * X_cur + deltaT
    double deltaT[3]{0.0, 0.0, 0.0};
    float bboxMin[3]{0.0f, 0.0f, 0.0f};
    float bboxMax[3]{0.0f, 0.0f, 0.0f};
    CelestialRecord record{};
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
    rec.center[3] = 0.0f;

    *outRecord = rec;
    return true;
}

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

    const double invN = 1.0 / static_cast<double>(inliers.size());
    for (unsigned a = 0; a < 3; ++a) {
        curMean[a] *= invN;
        prevMean[a] *= invN;
    }

    const Quat4 qMean = canonicalizeQuat(qSum);
    double refR[9]{};
    quatToMat3(qMean, refR);
    double refT[3]{
        prevMean[0] - (refR[0] * curMean[0] + refR[1] * curMean[1] + refR[2] * curMean[2]),
        prevMean[1] - (refR[3] * curMean[0] + refR[4] * curMean[1] + refR[5] * curMean[2]),
        prevMean[2] - (refR[6] * curMean[0] + refR[7] * curMean[1] + refR[8] * curMean[2])
    };

    // Verify refined RMS residual across all inliers.
    double sumErrSq = 0.0;
    double meanDist = 0.0;
    double maxDist = 0.0;
    for (size_t idx : inliers) {
        const MatchedPair& mp = pairs[idx];
        const InstancePose& cur = curPoses[mp.curIdx];
        const InstancePose& prev = prevPoses[mp.prevIdx];
        const double px = refR[0] * cur.pos[0] + refR[1] * cur.pos[1] + refR[2] * cur.pos[2] + refT[0];
        const double py = refR[3] * cur.pos[0] + refR[4] * cur.pos[1] + refR[5] * cur.pos[2] + refT[1];
        const double pz = refR[6] * cur.pos[0] + refR[7] * cur.pos[1] + refR[8] * cur.pos[2] + refT[2];
        const double ex = px - prev.pos[0];
        const double ey = py - prev.pos[1];
        const double ez = pz - prev.pos[2];
        sumErrSq += ex * ex + ey * ey + ez * ez;
        meanDist += mp.distToCam;
        if (mp.distToCam > maxDist) maxDist = mp.distToCam;
    }
    const double rmsErr = std::sqrt(sumErrSq * invN);
    meanDist *= invN;
    if (rmsErr > (std::max)(0.35, 0.003 * meanDist)) {
        return sol;
    }

    CelestialRecord record{};
    if (!buildStationMotionRecord(refR, refT, bMin, bMax, camNow, camPrev, width, height, &record)) {
        return sol;
    }

    // Reject near-camera rigid clusters that co-rotate with the player's own camera
    // (e.g. exterior hull/attachments on a large player ship during pitch/roll/yaw).
    if (maxDist < 220.0) {
        const double viewTrace = static_cast<double>(record.relRow0[0]) +
                                 static_cast<double>(record.relRow1[1]) +
                                 static_cast<double>(record.relRow2[2]);
        const double viewRotDeg = std::acos(std::clamp((viewTrace - 1.0) * 0.5, -1.0, 1.0)) * 57.29577951308232;
        const double viewTransM = std::sqrt(
            static_cast<double>(record.relRow0[3]) * record.relRow0[3] +
            static_cast<double>(record.relRow1[3]) * record.relRow1[3] +
            static_cast<double>(record.relRow2[3]) * record.relRow2[3]);
        if (viewRotDeg < 0.02 && viewTransM < 0.25) {
            return sol;
        }
    }

    sol.valid = true;
    sol.inlierCount = static_cast<uint32_t>(inliers.size());
    sol.rotationDeg = quatAngleDeg(qMean);
    sol.rmsErrorM = rmsErr;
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

    std::mutex mutex_;
    std::atomic<uint32_t> activeLeaseCount_{0};
    std::array<BounceLease, kMaxLeases> leases_{};
    uint64_t nextToken_ = 1;

    ID3D11Resource* activePoolRes_ = nullptr;
    uint64_t curSnapshotFrame_ = ~0ull;
    std::vector<InstancePose> curPoses_;
    std::vector<InstancePose> prevPoses_;
    std::vector<InstancePose> scratchPoses_;
    StationMotionScratch solverScratch_;

    Microsoft::WRL::ComPtr<ID3D11Device> device_;
    Microsoft::WRL::ComPtr<ID3D11Buffer> buffer_;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> srv_;
    bool active_ = false;
    bool loggedActive_ = false;
    uint32_t consecutiveValidFrames_ = 0;
    uint32_t lastInlierCount_ = 0;
    double lastRotationDeg_ = 0.0;
};
#endif

} // namespace edpe
