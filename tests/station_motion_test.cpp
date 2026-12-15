#include "station_motion.h"

#include <cmath>
#include <cstdio>
#include <vector>

namespace {

using namespace edpe;

void packQuat(const Quat4& qIn, uint32_t& outLo, uint32_t& outHi) {
    const Quat4 q = canonicalizeQuat(qIn);
    auto enc = [](double v) -> uint32_t {
        const double clamped = std::clamp((v + 1.0) * 0.5, 0.0, 1.0);
        return static_cast<uint32_t>(std::lround(clamped * 65535.0)) & 0xFFFFu;
    };
    outLo = enc(q.x) | (enc(q.y) << 16u);
    outHi = enc(q.z) | (enc(q.w) << 16u);
}

Quat4 axisAngleQuat(double ax, double ay, double az, double deg) {
    const double len = std::sqrt(ax * ax + ay * ay + az * az);
    const double rad = deg * 3.14159265358979323846 / 180.0;
    const double s = std::sin(0.5 * rad) / len;
    return canonicalizeQuat({ax * s, ay * s, az * s, std::cos(0.5 * rad)});
}

void rotateVec(const double (&R)[9], const double (&v)[3], double (&out)[3]) {
    out[0] = R[0] * v[0] + R[1] * v[1] + R[2] * v[2];
    out[1] = R[3] * v[0] + R[4] * v[1] + R[5] * v[2];
    out[2] = R[6] * v[0] + R[7] * v[1] + R[8] * v[2];
}

void projectViewPoint(const CameraProjection& cam, uint32_t w, uint32_t h,
                      const double (&v)[3], double& outPx, double& outPy) {
    outPx = (cam.scaleX * (v[0] / v[2]) + 1.0) * 0.5 * static_cast<double>(w);
    outPy = (1.0 - cam.scaleY * (v[1] / v[2])) * 0.5 * static_cast<double>(h);
}

bool applyRecordMotion(const CelestialRecord& rec, const CameraProjection& camNow,
                       const CameraProjection& camPrev, uint32_t w, uint32_t h,
                       const double (&viewNow)[3], double& outMvX, double& outMvY) {
    double curPx = 0.0, curPy = 0.0;
    projectViewPoint(camNow, w, h, viewNow, curPx, curPy);
    const float depth = static_cast<float>(camNow.depthB / viewNow[2]);
    if (curPx < rec.box[0] || curPx > rec.box[2] || curPy < rec.box[1] || curPy > rec.box[3]) {
        return false;
    }
    if (depth < rec.span[0] || depth > rec.span[1]) {
        return false;
    }
    const double prevV[3] = {
        rec.relRow0[0] * viewNow[0] + rec.relRow0[1] * viewNow[1] + rec.relRow0[2] * viewNow[2] + rec.relRow0[3],
        rec.relRow1[0] * viewNow[0] + rec.relRow1[1] * viewNow[1] + rec.relRow1[2] * viewNow[2] + rec.relRow1[3],
        rec.relRow2[0] * viewNow[0] + rec.relRow2[1] * viewNow[1] + rec.relRow2[2] * viewNow[2] + rec.relRow2[3]
    };
    if (prevV[2] <= 0.0) return false;
    double prevPx = 0.0, prevPy = 0.0;
    projectViewPoint(camPrev, w, h, prevV, prevPx, prevPy);
    outMvX = prevPx - curPx;
    outMvY = prevPy - curPy;
    return true;
}

CameraProjection makeIdentityCamera(double cx, double cy, double cz) {
    CameraProjection c{};
    c.worldFromView[0] = 1.0f;
    c.worldFromView[5] = 1.0f;
    c.worldFromView[10] = 1.0f;
    c.worldFromView[3] = static_cast<float>(cx);
    c.worldFromView[7] = static_cast<float>(cy);
    c.worldFromView[11] = static_cast<float>(cz);
    c.scaleX = 1.0f;
    c.scaleY = 1.7777778f;
    c.depthB = 0.025f;
    return c;
}

} // namespace

int main() {
    // 1. Quaternion pack/unpack round-trip accuracy (< 0.005 deg).
    {
        const Quat4 orig = axisAngleQuat(0.3, -0.7, 0.6, 37.5);
        uint32_t lo = 0, hi = 0;
        packQuat(orig, lo, hi);
        const Quat4 unpacked = unpackInstanceQuat(lo, hi);
        const Quat4 diff = canonicalizeQuat(quatMul(orig, quatConjugate(unpacked)));
        const double errDeg = quatAngleDeg(diff);
        if (errDeg > 0.005) {
            std::printf("FAIL: quat roundtrip errDeg=%.6f\n", errDeg);
            return 1;
        }
    }

    // 2. Synthetic rotating Coriolis station (32 rigid sub-meshes + repacked slots + moving camera).
    {
        constexpr uint32_t kW = 1920, kH = 1080;
        const double pivot[3] = {0.0, 0.0, 1200.0};
        // Station rotates +0.18 deg around Z from prev -> cur, so cur -> prev is -0.18 deg.
        const Quat4 qPrevToCur = axisAngleQuat(0.1, 0.2, 0.97, 0.18);
        double rPrevToCur[9]{};
        quatToMat3(qPrevToCur, rPrevToCur);

        std::vector<InstancePose> prevPoses, curPoses;
        for (uint32_t i = 0; i < 32u; ++i) {
            const double ang = static_cast<double>(i) * (6.28318530718 / 32.0);
            const double radius = 250.0 + (i % 4) * 80.0;
            const double localP[3] = {
                radius * std::cos(ang),
                radius * std::sin(ang),
                -150.0 + (i % 5) * 75.0
            };
            const Quat4 baseQ = axisAngleQuat(1.0, 0.0, 0.0, static_cast<double>(i) * 11.0);
            const Quat4 curQ = canonicalizeQuat(quatMul(qPrevToCur, baseQ));

            double rotLocal[3]{};
            rotateVec(rPrevToCur, localP, rotLocal);

            uint32_t loP = 0, hiP = 0, loC = 0, hiC = 0;
            packQuat(baseQ, loP, hiP);
            packQuat(curQ, loC, hiC);

            InstancePose pPrev{};
            pPrev.slot = 100u + i;
            pPrev.signature = 0x100000ull + i;
            pPrev.scale = 1.0f;
            pPrev.pos[0] = static_cast<float>(pivot[0] + localP[0]);
            pPrev.pos[1] = static_cast<float>(pivot[1] + localP[1]);
            pPrev.pos[2] = static_cast<float>(pivot[2] + localP[2]);
            pPrev.q = unpackInstanceQuat(loP, hiP);

            InstancePose pCur{};
            // Shift slots by +7 to verify repacked-pool signature/spatial matching.
            pCur.slot = 107u + i;
            pCur.signature = pPrev.signature;
            pCur.scale = 1.0f;
            pCur.pos[0] = static_cast<float>(pivot[0] + rotLocal[0]);
            pCur.pos[1] = static_cast<float>(pivot[1] + rotLocal[1]);
            pCur.pos[2] = static_cast<float>(pivot[2] + rotLocal[2]);
            pCur.q = unpackInstanceQuat(loC, hiC);

            prevPoses.push_back(pPrev);
            curPoses.push_back(pCur);
        }

        const CameraProjection camPrev = makeIdentityCamera(0.0, 0.0, 0.0);
        const CameraProjection camNow = makeIdentityCamera(1.5, -0.5, 4.0);

        const StationMotionSolution sol = solveRotatingStation(prevPoses, curPoses, camNow, camPrev, kW, kH);
        if (!sol.valid || sol.inlierCount != 32u) {
            std::printf("FAIL: rotating station not solved (valid=%d inliers=%u)\n",
                sol.valid ? 1 : 0, sol.inlierCount);
            return 2;
        }
        if (std::fabs(sol.rotationDeg - 0.18) > 0.005) {
            std::printf("FAIL: recovered rotDeg=%.5f expected 0.18\n", sol.rotationDeg);
            return 3;
        }

        // Verify exact pixel MV on a rim point of the rotating station (< 0.05 px error).
        const double rimLocal[3] = {300.0, 120.0, -50.0};
        double rimCurLocal[3]{};
        rotateVec(rPrevToCur, rimLocal, rimCurLocal);
        const double worldPrev[3] = {pivot[0] + rimLocal[0], pivot[1] + rimLocal[1], pivot[2] + rimLocal[2]};
        const double worldCur[3] = {pivot[0] + rimCurLocal[0], pivot[1] + rimCurLocal[1], pivot[2] + rimCurLocal[2]};
        const double viewNow[3] = {
            worldCur[0] - camNow.worldFromView[3],
            worldCur[1] - camNow.worldFromView[7],
            worldCur[2] - camNow.worldFromView[11]
        };
        const double viewPrevGT[3] = {
            worldPrev[0] - camPrev.worldFromView[3],
            worldPrev[1] - camPrev.worldFromView[7],
            worldPrev[2] - camPrev.worldFromView[11]
        };
        double gtCurPx = 0.0, gtCurPy = 0.0, gtPrevPx = 0.0, gtPrevPy = 0.0;
        projectViewPoint(camNow, kW, kH, viewNow, gtCurPx, gtCurPy);
        projectViewPoint(camPrev, kW, kH, viewPrevGT, gtPrevPx, gtPrevPy);
        const double gtMvX = gtPrevPx - gtCurPx;
        const double gtMvY = gtPrevPy - gtCurPy;

        double predMvX = 0.0, predMvY = 0.0;
        if (!applyRecordMotion(sol.record, camNow, camPrev, kW, kH, viewNow, predMvX, predMvY)) {
            std::printf("FAIL: station rim point rejected by record bounds\n");
            return 4;
        }
        const double mvErr = std::hypot(predMvX - gtMvX, predMvY - gtMvY);
        if (mvErr > 0.05) {
            std::printf("FAIL: rim MV error=%.4f px (pred=(%.3f,%.3f) gt=(%.3f,%.3f))\n",
                mvErr, predMvX, predMvY, gtMvX, gtMvY);
            return 5;
        }

        // 3. Rotational Correction ON inside docking bay: camera rotates rigidly with station -> MV == (0, 0).
        CameraProjection camBayPrev = makeIdentityCamera(0.0, 0.0, 1180.0);
        CameraProjection camBayNow = camBayPrev;
        for (unsigned r = 0; r < 3; ++r) {
            for (unsigned c = 0; c < 3; ++c) {
                camBayNow.worldFromView[r * 4 + c] = static_cast<float>(rPrevToCur[r * 3 + c]);
            }
        }
        const double camOffPrev[3] = {0.0, 0.0, -20.0};
        double camOffCur[3]{};
        rotateVec(rPrevToCur, camOffPrev, camOffCur);
        camBayNow.worldFromView[3] = static_cast<float>(pivot[0] + camOffCur[0]);
        camBayNow.worldFromView[7] = static_cast<float>(pivot[1] + camOffCur[1]);
        camBayNow.worldFromView[11] = static_cast<float>(pivot[2] + camOffCur[2]);

        const StationMotionSolution baySol = solveRotatingStation(prevPoses, curPoses, camBayNow, camBayPrev, kW, kH);
        if (!baySol.valid) {
            std::printf("FAIL: docking bay solution invalid\n");
            return 6;
        }
        const double wallView[3] = {15.0, -5.0, 60.0};
        double bayMvX = 999.0, bayMvY = 999.0;
        if (!applyRecordMotion(baySol.record, camBayNow, camBayPrev, kW, kH, wallView, bayMvX, bayMvY)) {
            std::printf("FAIL: docking bay wall rejected by record bounds\n");
            return 7;
        }
        if (std::hypot(bayMvX, bayMvY) > 0.02) {
            std::printf("FAIL: rotational-correction-on bay wall MV=(%.4f,%.4f) expected ~(0,0)\n",
                bayMvX, bayMvY);
            return 8;
        }
    }

    // 4. Static world (no rotating station) must NOT trigger a false positive.
    {
        std::vector<InstancePose> staticPoses;
        for (uint32_t i = 0; i < 40u; ++i) {
            InstancePose p{};
            p.slot = i;
            p.signature = 0x2000ull + i;
            p.scale = 1.0f;
            p.pos[0] = static_cast<float>(i * 25.0);
            p.pos[1] = 10.0f;
            p.pos[2] = 500.0f;
            p.q = {0.0, 0.0, 0.0, 1.0};
            staticPoses.push_back(p);
        }
        const CameraProjection cam = makeIdentityCamera(0.0, 0.0, 0.0);
        const StationMotionSolution sol = solveRotatingStation(staticPoses, staticPoses, cam, cam, 1920, 1080);
        if (sol.valid) {
            std::printf("FAIL: static world falsely triggered station motion\n");
            return 9;
        }
    }

    // 5. Raw 336-byte t33 buffer extraction skips skinned (boneBase != 0) and zero-pos records.
    {
        std::vector<uint8_t> raw(3 * kInstancePoolStrideBytes, 0u);
        // Record 0: valid rigid record.
        {
            uint8_t* r = raw.data();
            const uint32_t boneBase = 0u;
            const float scale = 1.0f;
            uint32_t qLo = 0, qHi = 0;
            packQuat(axisAngleQuat(0.0, 1.0, 0.0, 15.0), qLo, qHi);
            const float pos[3] = {100.0f, 200.0f, 300.0f};
            std::memcpy(r + 0, &boneBase, 4);
            std::memcpy(r + 4, &scale, 4);
            std::memcpy(r + 8, &qLo, 4);
            std::memcpy(r + 12, &qHi, 4);
            std::memcpy(r + 16, pos, 12);
        }
        // Record 1: skinned record (boneBase = 42) -> must be skipped.
        {
            uint8_t* r = raw.data() + kInstancePoolStrideBytes;
            const uint32_t boneBase = 42u;
            const float scale = 1.0f;
            const float pos[3] = {10.0f, 20.0f, 30.0f};
            std::memcpy(r + 0, &boneBase, 4);
            std::memcpy(r + 4, &scale, 4);
            std::memcpy(r + 16, pos, 12);
        }
        // Record 2: zeroed/unwritten slot -> must be skipped.
        std::vector<InstancePose> poses;
        extractRigidInstancePoses(raw.data(), raw.size(), poses);
        if (poses.size() != 1u || poses[0].slot != 0u || std::fabs(poses[0].pos[2] - 300.0f) > 1e-4f) {
            std::printf("FAIL: extractRigidInstancePoses returned %zu records\n", poses.size());
            return 10;
        }
    }

    // 6. Rotating large player ship (14 sub-parts, 120m span, 0.215 deg/frame co-rotating with camera)
    //    must NOT trigger StationMotion.
    {
        const Quat4 qShip = axisAngleQuat(0.0, 1.0, 0.0, 0.215);
        double rShip[9]{};
        quatToMat3(qShip, rShip);

        CameraProjection camPrev = makeIdentityCamera(0.0, 0.0, 0.0);
        CameraProjection camNow = camPrev;
        for (unsigned r = 0; r < 3; ++r) {
            for (unsigned c = 0; c < 3; ++c) {
                camNow.worldFromView[r * 4 + c] = static_cast<float>(rShip[r * 3 + c]);
            }
        }

        std::vector<InstancePose> prevPoses, curPoses;
        for (uint32_t i = 0; i < 18u; ++i) {
            const double localP[3] = {
                -30.0 + (i % 3) * 30.0,
                -8.0 + (i % 2) * 16.0,
                18.0 + static_cast<double>(i) * 6.5
            };
            double rotP[3]{};
            rotateVec(rShip, localP, rotP);

            const Quat4 baseQ = axisAngleQuat(0.0, 0.0, 1.0, static_cast<double>(i) * 7.0);
            const Quat4 curQ = canonicalizeQuat(quatMul(qShip, baseQ));
            uint32_t loP = 0, hiP = 0, loC = 0, hiC = 0;
            packQuat(baseQ, loP, hiP);
            packQuat(curQ, loC, hiC);

            InstancePose pPrev{};
            pPrev.slot = 10u + i;
            pPrev.signature = 0x50000ull + i;
            pPrev.scale = 1.0f;
            pPrev.pos[0] = static_cast<float>(localP[0]);
            pPrev.pos[1] = static_cast<float>(localP[1]);
            pPrev.pos[2] = static_cast<float>(localP[2]);
            pPrev.q = unpackInstanceQuat(loP, hiP);

            InstancePose pCur = pPrev;
            pCur.pos[0] = static_cast<float>(rotP[0]);
            pCur.pos[1] = static_cast<float>(rotP[1]);
            pCur.pos[2] = static_cast<float>(rotP[2]);
            pCur.q = unpackInstanceQuat(loC, hiC);

            prevPoses.push_back(pPrev);
            curPoses.push_back(pCur);
        }

        const StationMotionSolution shipSol = solveRotatingStation(prevPoses, curPoses, camNow, camPrev, 3440, 1440);
        if (shipSol.valid) {
            std::printf("FAIL: rotating player ship falsely triggered StationMotion (inliers=%u rotDeg=%.4f)\n",
                shipSol.inlierCount, shipSol.rotationDeg);
            return 11;
        }
    }


    // 7. Coherent unorm16 quaternion quantization jump on a stationary Fleet Carrier (100 instances,
    //    50..1500m) must NOT trigger StationMotion once Kabsch refines rotation from float32 positions.
    {
        constexpr uint32_t kW = 1920, kH = 1080;
        const Quat4 baseQ = axisAngleQuat(0.2, 0.8, -0.5, 25.0);
        // Inject a coherent ~0.022 deg quaternion jump (just above kMinStationRotDegPerFrame)
        // while keeping all float32 3D positions completely stationary.
        const Quat4 noisyQ = canonicalizeQuat(quatMul(axisAngleQuat(0.0, 1.0, 0.0, 0.022), baseQ));
        uint32_t loP = 0, hiP = 0, loC = 0, hiC = 0;
        packQuat(baseQ, loP, hiP);
        packQuat(noisyQ, loC, hiC);
        const Quat4 unpackedPrev = unpackInstanceQuat(loP, hiP);
        const Quat4 unpackedCur = unpackInstanceQuat(loC, hiC);

        std::vector<InstancePose> prevPoses, curPoses;
        for (uint32_t i = 0; i < 100u; ++i) {
            InstancePose pPrev{};
            pPrev.slot = 500u + i;
            pPrev.signature = 0x700000ull + i;
            pPrev.scale = 1.0f;
            pPrev.pos[0] = -120.0f + static_cast<float>(i % 10u) * 26.0f;
            pPrev.pos[1] = -30.0f + static_cast<float>((i / 10u) % 2u) * 60.0f;
            pPrev.pos[2] = 50.0f + static_cast<float>(i) * 14.5f; // 50m..1485.5m
            pPrev.q = unpackedPrev;

            InstancePose pCur = pPrev;
            pCur.q = unpackedCur;

            prevPoses.push_back(pPrev);
            curPoses.push_back(pCur);
        }

        const CameraProjection cam = makeIdentityCamera(0.0, 0.0, 0.0);
        const StationMotionSolution sol = solveRotatingStation(prevPoses, curPoses, cam, cam, kW, kH);
        if (sol.valid) {
            std::printf("FAIL: stationary FC with coherent unorm16 jump triggered StationMotion (rotDeg=%.5f)\n",
                sol.rotationDeg);
            return 12;
        }
    }

    // 8. Real rotating station (100 instances, 1000m lever arm, 0.06 deg/frame) with coherent
    //    ~0.005 deg unorm16 quaternion quantization bias: Kabsch refinement recovers < 0.05 px MV
    //    on the deck at 50m from the camera (whereas raw qMean would err by > 1 px), and tags center[3]==1.
    {
        constexpr uint32_t kW = 1920, kH = 1080;
        const double pivot[3] = {0.0, 0.0, 1050.0};
        const Quat4 qTruePrevToCur = axisAngleQuat(0.0, 0.0, 1.0, 0.06);
        double rTruePrevToCur[9]{};
        quatToMat3(qTruePrevToCur, rTruePrevToCur);

        // Deliberate coherent +0.006 deg quantization bias shared across all 100 instances.
        const Quat4 qBiasedPrevToCur = axisAngleQuat(0.0, 0.0, 1.0, 0.066);
        const Quat4 baseQ = axisAngleQuat(0.4, -0.3, 0.85, 42.0);
        const Quat4 curBiasedQ = canonicalizeQuat(quatMul(qBiasedPrevToCur, baseQ));
        uint32_t loP = 0, hiP = 0, loC = 0, hiC = 0;
        packQuat(baseQ, loP, hiP);
        packQuat(curBiasedQ, loC, hiC);
        const Quat4 unpackedPrev = unpackInstanceQuat(loP, hiP);
        const Quat4 unpackedCur = unpackInstanceQuat(loC, hiC);

        std::vector<InstancePose> prevPoses, curPoses;
        for (uint32_t i = 0; i < 100u; ++i) {
            const double ang = static_cast<double>(i) * (6.28318530718 / 100.0);
            const double radius = 200.0 + static_cast<double>(i % 5u) * 200.0; // up to 1000m
            const double localP[3] = {
                radius * std::cos(ang),
                radius * std::sin(ang),
                -400.0 + static_cast<double>(i % 9u) * 100.0
            };
            double rotLocal[3]{};
            rotateVec(rTruePrevToCur, localP, rotLocal);

            InstancePose pPrev{};
            pPrev.slot = 800u + i;
            pPrev.signature = 0x800000ull + i;
            pPrev.scale = 1.0f;
            pPrev.pos[0] = static_cast<float>(pivot[0] + localP[0]);
            pPrev.pos[1] = static_cast<float>(pivot[1] + localP[1]);
            pPrev.pos[2] = static_cast<float>(pivot[2] + localP[2]);
            pPrev.q = unpackedPrev;

            InstancePose pCur = pPrev;
            pCur.pos[0] = static_cast<float>(pivot[0] + rotLocal[0]);
            pCur.pos[1] = static_cast<float>(pivot[1] + rotLocal[1]);
            pCur.pos[2] = static_cast<float>(pivot[2] + rotLocal[2]);
            pCur.q = unpackedCur;

            prevPoses.push_back(pPrev);
            curPoses.push_back(pCur);
        }

        // Camera positioned near deck rim (50m from a deck point at y=1000m from pivot).
        const CameraProjection cam = makeIdentityCamera(0.0, 1000.0, 1000.0);
        const StationMotionSolution sol = solveRotatingStation(prevPoses, curPoses, cam, cam, kW, kH);
        if (!sol.valid || !sol.usedKabsch || sol.inlierCount != 100u) {
            std::printf("FAIL: Kabsch rotating station failed (valid=%d kabsch=%d inliers=%u)\n",
                sol.valid ? 1 : 0, sol.usedKabsch ? 1 : 0, sol.inlierCount);
            return 13;
        }
        if (std::fabs(sol.record.center[3] - 1.0f) > 1e-5f) {
            std::printf("FAIL: StationMotion record center[3]=%.3f expected 1.0\n", sol.record.center[3]);
            return 14;
        }
        const double detR =
            sol.deltaR[0] * (sol.deltaR[4] * sol.deltaR[8] - sol.deltaR[5] * sol.deltaR[7]) -
            sol.deltaR[1] * (sol.deltaR[3] * sol.deltaR[8] - sol.deltaR[5] * sol.deltaR[6]) +
            sol.deltaR[2] * (sol.deltaR[3] * sol.deltaR[7] - sol.deltaR[4] * sol.deltaR[6]);
        if (std::fabs(detR - 1.0) > 1e-6) {
            std::printf("FAIL: Kabsch det(R)=%.9f expected +1\n", detR);
            return 15;
        }

        // Deck point at 1000m lever arm from pivot, 50m in front of camera.
        const double deckLocal[3] = {0.0, 1000.0, 0.0};
        double deckCurLocal[3]{};
        rotateVec(rTruePrevToCur, deckLocal, deckCurLocal);
        const double viewNow[3] = {
            pivot[0] + deckCurLocal[0] - cam.worldFromView[3],
            pivot[1] + deckCurLocal[1] - cam.worldFromView[7],
            pivot[2] + deckCurLocal[2] - cam.worldFromView[11]
        };
        const double viewPrevGT[3] = {
            pivot[0] + deckLocal[0] - cam.worldFromView[3],
            pivot[1] + deckLocal[1] - cam.worldFromView[7],
            pivot[2] + deckLocal[2] - cam.worldFromView[11]
        };
        double gtCurPx = 0.0, gtCurPy = 0.0, gtPrevPx = 0.0, gtPrevPy = 0.0;
        projectViewPoint(cam, kW, kH, viewNow, gtCurPx, gtCurPy);
        projectViewPoint(cam, kW, kH, viewPrevGT, gtPrevPx, gtPrevPy);
        const double gtMvX = gtPrevPx - gtCurPx;
        const double gtMvY = gtPrevPy - gtCurPy;

        double predMvX = 0.0, predMvY = 0.0;
        if (!applyRecordMotion(sol.record, cam, cam, kW, kH, viewNow, predMvX, predMvY)) {
            std::printf("FAIL: Kabsch deck point rejected by record bounds\n");
            return 16;
        }
        const double mvErr = std::hypot(predMvX - gtMvX, predMvY - gtMvY);
        if (mvErr > 0.05) {
            std::printf("FAIL: Kabsch deck MV err=%.4f px (pred=(%.3f,%.3f) gt=(%.3f,%.3f))\n",
                mvErr, predMvX, predMvY, gtMvX, gtMvY);
            return 17;
        }
    }

    // 9. Degenerate collinear cluster: all instances lie on a single line -> clean fallback
    //    to qMean (usedKabsch == false), no NaN/Inf, proper rotation det(R) == +1.
    {
        constexpr uint32_t kW = 1920, kH = 1080;
        const double pivot[3] = {0.0, 0.0, 600.0};
        const Quat4 qPrevToCur = axisAngleQuat(0.0, 0.0, 1.0, 0.12);
        double rPrevToCur[9]{};
        quatToMat3(qPrevToCur, rPrevToCur);

        std::vector<InstancePose> prevPoses, curPoses;
        for (uint32_t i = 0; i < 24u; ++i) {
            // Strictly collinear along X axis (span = 23 * 15 = 345m >= 180m).
            const double localP[3] = {-172.5 + static_cast<double>(i) * 15.0, 0.0, 0.0};
            double rotLocal[3]{};
            rotateVec(rPrevToCur, localP, rotLocal);

            const Quat4 baseQ = axisAngleQuat(0.0, 1.0, 0.0, static_cast<double>(i) * 5.0);
            const Quat4 curQ = canonicalizeQuat(quatMul(qPrevToCur, baseQ));
            uint32_t loP = 0, hiP = 0, loC = 0, hiC = 0;
            packQuat(baseQ, loP, hiP);
            packQuat(curQ, loC, hiC);

            InstancePose pPrev{};
            pPrev.slot = 1200u + i;
            pPrev.signature = 0x900000ull + i;
            pPrev.scale = 1.0f;
            pPrev.pos[0] = static_cast<float>(pivot[0] + localP[0]);
            pPrev.pos[1] = static_cast<float>(pivot[1] + localP[1]);
            pPrev.pos[2] = static_cast<float>(pivot[2] + localP[2]);
            pPrev.q = unpackInstanceQuat(loP, hiP);

            InstancePose pCur = pPrev;
            pCur.pos[0] = static_cast<float>(pivot[0] + rotLocal[0]);
            pCur.pos[1] = static_cast<float>(pivot[1] + rotLocal[1]);
            pCur.pos[2] = static_cast<float>(pivot[2] + rotLocal[2]);
            pCur.q = unpackInstanceQuat(loC, hiC);

            prevPoses.push_back(pPrev);
            curPoses.push_back(pCur);
        }

        const CameraProjection cam = makeIdentityCamera(0.0, 0.0, 0.0);
        const StationMotionSolution sol = solveRotatingStation(prevPoses, curPoses, cam, cam, kW, kH);
        if (!sol.valid || sol.usedKabsch) {
            std::printf("FAIL: collinear fallback failed (valid=%d usedKabsch=%d)\n",
                sol.valid ? 1 : 0, sol.usedKabsch ? 1 : 0);
            return 18;
        }
        for (int i = 0; i < 9; ++i) {
            if (!std::isfinite(sol.deltaR[i])) {
                std::printf("FAIL: collinear fallback produced non-finite deltaR[%d]\n", i);
                return 19;
            }
        }
        const double detR =
            sol.deltaR[0] * (sol.deltaR[4] * sol.deltaR[8] - sol.deltaR[5] * sol.deltaR[7]) -
            sol.deltaR[1] * (sol.deltaR[3] * sol.deltaR[8] - sol.deltaR[5] * sol.deltaR[6]) +
            sol.deltaR[2] * (sol.deltaR[3] * sol.deltaR[7] - sol.deltaR[4] * sol.deltaR[6]);
        if (std::fabs(detR - 1.0) > 1e-6) {
            std::printf("FAIL: collinear fallback det(R)=%.9f\n", detR);
            return 20;
        }
    }

    // 10. Co-moving Fleet Carrier at maxDist ~ 1800m: camera rotates synchronously with a
    //     slowly drifting cluster (M_view == I, subpixel screen delta vs worldMv < 0.15 px) -> valid == false.
    {
        constexpr uint32_t kW = 1920, kH = 1080;
        const double pivot[3] = {0.0, 0.0, 1600.0};
        const Quat4 qDrift = axisAngleQuat(0.0, 0.0, 1.0, 0.016);
        double rDrift[9]{};
        quatToMat3(qDrift, rDrift);

        CameraProjection camPrev = makeIdentityCamera(0.0, 0.0, 0.0);
        CameraProjection camNow = camPrev;
        for (unsigned r = 0; r < 3; ++r) {
            for (unsigned c = 0; c < 3; ++c) {
                camNow.worldFromView[r * 4 + c] = static_cast<float>(rDrift[r * 3 + c]);
            }
        }
        const double camOffPrev[3] = {0.0, 0.0, -1600.0};
        double camOffCur[3]{};
        rotateVec(rDrift, camOffPrev, camOffCur);
        camNow.worldFromView[3] = static_cast<float>(pivot[0] + camOffCur[0]);
        camNow.worldFromView[7] = static_cast<float>(pivot[1] + camOffCur[1]);
        camNow.worldFromView[11] = static_cast<float>(pivot[2] + camOffCur[2]);

        std::vector<InstancePose> prevPoses, curPoses;
        for (uint32_t i = 0; i < 40u; ++i) {
            const double localP[3] = {
                -120.0 + static_cast<double>(i % 5u) * 60.0,
                -60.0 + static_cast<double>((i / 5u) % 2u) * 120.0,
                -200.0 + static_cast<double>(i / 10u) * 133.3333
            };
            double rotLocal[3]{};
            rotateVec(rDrift, localP, rotLocal);

            const Quat4 baseQ = axisAngleQuat(1.0, 0.0, 0.0, static_cast<double>(i) * 9.0);
            const Quat4 curQ = canonicalizeQuat(quatMul(qDrift, baseQ));
            uint32_t loP = 0, hiP = 0, loC = 0, hiC = 0;
            packQuat(baseQ, loP, hiP);
            packQuat(curQ, loC, hiC);

            InstancePose pPrev{};
            pPrev.slot = 1500u + i;
            pPrev.signature = 0xA00000ull + i;
            pPrev.scale = 1.0f;
            pPrev.pos[0] = static_cast<float>(pivot[0] + localP[0]);
            pPrev.pos[1] = static_cast<float>(pivot[1] + localP[1]);
            pPrev.pos[2] = static_cast<float>(pivot[2] + localP[2]);
            pPrev.q = unpackInstanceQuat(loP, hiP);

            InstancePose pCur = pPrev;
            pCur.pos[0] = static_cast<float>(pivot[0] + rotLocal[0]);
            pCur.pos[1] = static_cast<float>(pivot[1] + rotLocal[1]);
            pCur.pos[2] = static_cast<float>(pivot[2] + rotLocal[2]);
            pCur.q = unpackInstanceQuat(loC, hiC);

            prevPoses.push_back(pPrev);
            curPoses.push_back(pCur);
        }

        const StationMotionSolution fcSol = solveRotatingStation(prevPoses, curPoses, camNow, camPrev, kW, kH);
        if (fcSol.valid) {
            std::printf("FAIL: co-moving Fleet Carrier at 1800m triggered StationMotion (maxPxDelta=%.4f)\n",
                fcSol.maxPxDelta);
            return 21;
        }
    }

    // 11. Near-plane / far off-screen AABB corner must NOT trigger projective singularity
    //     in computeMaxStationWorldPxDelta: a rotating deck with a corner near vz ~ 1.2m
    //     off-screen must yield a bounded visible maxPxDelta (< 5 px, never > 1000 px),
    //     and a subpixel co-moving deck with an off-screen near corner stays rejected.
    {
        constexpr uint32_t kW = 3440, kH = 1440;
        const double pivot[3] = {0.0, 0.0, 400.0};
        const Quat4 qDrift = axisAngleQuat(0.0, 0.0, 1.0, 0.025);
        double rDrift[9]{};
        quatToMat3(qDrift, rDrift);

        CameraProjection camPrev = makeIdentityCamera(0.0, 0.0, 0.0);
        CameraProjection camNow = camPrev;
        for (unsigned r = 0; r < 3; ++r) {
            for (unsigned c = 0; c < 3; ++c) {
                camNow.worldFromView[r * 4 + c] = static_cast<float>(rDrift[r * 3 + c]);
            }
        }
        const double camOffPrev[3] = {0.0, 0.0, -400.0};
        double camOffCur[3]{};
        rotateVec(rDrift, camOffPrev, camOffCur);
        camNow.worldFromView[3] = static_cast<float>(pivot[0] + camOffCur[0]);
        camNow.worldFromView[7] = static_cast<float>(pivot[1] + camOffCur[1]);
        camNow.worldFromView[11] = static_cast<float>(pivot[2] + camOffCur[2]);

        std::vector<InstancePose> prevPoses, curPoses;
        for (uint32_t i = 0; i < 32u; ++i) {
            // Span X in [-500, +500], Z in [1.2, 600] so an AABB corner sits off-screen at vz=1.2m.
            const double x = -500.0 + static_cast<double>(i % 8u) * (1000.0 / 7.0);
            const double y = -40.0 + static_cast<double>((i / 8u) % 2u) * 80.0;
            const double z = (i == 0u) ? 1.2 : (60.0 + static_cast<double>(i / 16u) * 540.0);
            const double localP[3] = {x - pivot[0], y - pivot[1], z - pivot[2]};
            double rotLocal[3]{};
            rotateVec(rDrift, localP, rotLocal);

            const Quat4 baseQ = axisAngleQuat(1.0, 0.0, 0.0, static_cast<double>(i) * 7.0);
            const Quat4 curQ = canonicalizeQuat(quatMul(qDrift, baseQ));
            uint32_t loP = 0, hiP = 0, loC = 0, hiC = 0;
            packQuat(baseQ, loP, hiP);
            packQuat(curQ, loC, hiC);

            InstancePose pPrev{};
            pPrev.slot = 2000u + i;
            pPrev.signature = 0xB00000ull + i;
            pPrev.scale = 1.0f;
            pPrev.pos[0] = static_cast<float>(pivot[0] + localP[0]);
            pPrev.pos[1] = static_cast<float>(pivot[1] + localP[1]);
            pPrev.pos[2] = static_cast<float>(pivot[2] + localP[2]);
            pPrev.q = unpackInstanceQuat(loP, hiP);

            InstancePose pCur = pPrev;
            pCur.pos[0] = static_cast<float>(pivot[0] + rotLocal[0]);
            pCur.pos[1] = static_cast<float>(pivot[1] + rotLocal[1]);
            pCur.pos[2] = static_cast<float>(pivot[2] + rotLocal[2]);
            pCur.q = unpackInstanceQuat(loC, hiC);

            prevPoses.push_back(pPrev);
            curPoses.push_back(pCur);
        }

        const StationMotionSolution sol = solveRotatingStation(prevPoses, curPoses, camNow, camPrev, kW, kH);
        if (sol.valid && sol.maxPxDelta > 5.0) {
            std::printf("FAIL: near-plane off-screen corner exploded maxPxDelta=%.3f\n",
                sol.maxPxDelta);
            return 22;
        }
        // Also verify direct computeMaxStationWorldPxDelta rejects the off-screen vz=1.2m corner:
        CelestialRecord rec{};
        rec.relRow0[0] = 1.0f; rec.relRow1[1] = 1.0f; rec.relRow2[2] = 1.0f;
        rec.relRow0[3] = 0.05f; // tiny 5cm shift
        const float bMinTest[3] = {-500.0f, -40.0f, 1.2f};
        const float bMaxTest[3] = { 500.0f,  40.0f, 600.0f};
        const double meanTest[3] = {0.0, 0.0, 300.0};
        uint32_t sampledTest = 0u;
        const double deltaTest = computeMaxStationWorldPxDelta(
            rec, bMinTest, bMaxTest, meanTest, camPrev, camPrev, kW, kH, &sampledTest);
        if (sampledTest == 0u || deltaTest > 1.0) {
            std::printf("FAIL: off-screen near corner leaked into computeMaxStationWorldPxDelta (sampled=%u delta=%.3f)\n",
                sampledTest, deltaTest);
            return 22;
        }
    }

    // 12. Fully off-screen / behind-camera rotating cluster (sampledCount == 0) must be rejected.
    {
        constexpr uint32_t kW = 1920, kH = 1080;
        const double pivot[3] = {0.0, 0.0, -800.0}; // Behind camera looking along +Z.
        const Quat4 qPrevToCur = axisAngleQuat(0.0, 0.0, 1.0, 0.15);
        double rPrevToCur[9]{};
        quatToMat3(qPrevToCur, rPrevToCur);

        std::vector<InstancePose> prevPoses, curPoses;
        for (uint32_t i = 0; i < 24u; ++i) {
            const double ang = static_cast<double>(i) * (6.28318530718 / 24.0);
            const double localP[3] = {220.0 * std::cos(ang), 220.0 * std::sin(ang), 0.0};
            double rotLocal[3]{};
            rotateVec(rPrevToCur, localP, rotLocal);

            const Quat4 baseQ = axisAngleQuat(0.0, 1.0, 0.0, static_cast<double>(i) * 10.0);
            const Quat4 curQ = canonicalizeQuat(quatMul(qPrevToCur, baseQ));
            uint32_t loP = 0, hiP = 0, loC = 0, hiC = 0;
            packQuat(baseQ, loP, hiP);
            packQuat(curQ, loC, hiC);

            InstancePose pPrev{};
            pPrev.slot = 2200u + i;
            pPrev.signature = 0xC00000ull + i;
            pPrev.scale = 1.0f;
            pPrev.pos[0] = static_cast<float>(pivot[0] + localP[0]);
            pPrev.pos[1] = static_cast<float>(pivot[1] + localP[1]);
            pPrev.pos[2] = static_cast<float>(pivot[2] + localP[2]);
            pPrev.q = unpackInstanceQuat(loP, hiP);

            InstancePose pCur = pPrev;
            pCur.pos[0] = static_cast<float>(pivot[0] + rotLocal[0]);
            pCur.pos[1] = static_cast<float>(pivot[1] + rotLocal[1]);
            pCur.pos[2] = static_cast<float>(pivot[2] + rotLocal[2]);
            pCur.q = unpackInstanceQuat(loC, hiC);

            prevPoses.push_back(pPrev);
            curPoses.push_back(pCur);
        }

        const CameraProjection cam = makeIdentityCamera(0.0, 0.0, 0.0);
        const StationMotionSolution sol = solveRotatingStation(prevPoses, curPoses, cam, cam, kW, kH);
        if (sol.valid) {
            std::printf("FAIL: behind-camera rotating cluster should be rejected\n");
            return 23;
        }
    }

    // 13. Outlier trimming: 28 clean rotating station instances + 6 corrupted 1.2m outliers
    //     -> trimmed Kabsch removes outliers, recovers rmsErrorM < 0.05m and accurate rotDeg.
    {
        constexpr uint32_t kW = 1920, kH = 1080;
        const double pivot[3] = {0.0, 0.0, 900.0};
        const Quat4 qPrevToCur = axisAngleQuat(0.0, 0.0, 1.0, 0.14);
        double rPrevToCur[9]{};
        quatToMat3(qPrevToCur, rPrevToCur);

        std::vector<InstancePose> prevPoses, curPoses;
        for (uint32_t i = 0; i < 34u; ++i) {
            const double ang = static_cast<double>(i) * (6.28318530718 / 34.0);
            const double radius = 200.0 + (i % 3u) * 70.0;
            const double localP[3] = {
                radius * std::cos(ang),
                radius * std::sin(ang),
                -80.0 + static_cast<double>(i % 4u) * 55.0
            };
            double rotLocal[3]{};
            rotateVec(rPrevToCur, localP, rotLocal);

            const Quat4 baseQ = axisAngleQuat(1.0, 0.0, 0.0, static_cast<double>(i) * 8.0);
            const Quat4 curQ = canonicalizeQuat(quatMul(qPrevToCur, baseQ));
            uint32_t loP = 0, hiP = 0, loC = 0, hiC = 0;
            packQuat(baseQ, loP, hiP);
            packQuat(curQ, loC, hiC);

            InstancePose pPrev{};
            pPrev.slot = 2400u + i;
            pPrev.signature = 0xD00000ull + i;
            pPrev.scale = 1.0f;
            pPrev.pos[0] = static_cast<float>(pivot[0] + localP[0]);
            pPrev.pos[1] = static_cast<float>(pivot[1] + localP[1]);
            pPrev.pos[2] = static_cast<float>(pivot[2] + localP[2]);
            pPrev.q = unpackInstanceQuat(loP, hiP);

            InstancePose pCur = pPrev;
            const double outlierShift = (i >= 28u) ? 1.2 : 0.0;
            pCur.pos[0] = static_cast<float>(pivot[0] + rotLocal[0] + outlierShift);
            pCur.pos[1] = static_cast<float>(pivot[1] + rotLocal[1] - 0.5 * outlierShift);
            pCur.pos[2] = static_cast<float>(pivot[2] + rotLocal[2]);
            pCur.q = unpackInstanceQuat(loC, hiC);

            prevPoses.push_back(pPrev);
            curPoses.push_back(pCur);
        }

        const CameraProjection cam = makeIdentityCamera(0.0, 0.0, 0.0);
        const StationMotionSolution sol = solveRotatingStation(prevPoses, curPoses, cam, cam, kW, kH);
        if (!sol.valid || !sol.usedKabsch || sol.rmsErrorM > 0.05 || std::fabs(sol.rotationDeg - 0.14) > 0.005) {
            std::printf("FAIL: outlier trimming failed (valid=%d kabsch=%d rmsM=%.4f rotDeg=%.4f)\n",
                sol.valid ? 1 : 0, sol.usedKabsch ? 1 : 0, sol.rmsErrorM, sol.rotationDeg);
            return 24;
        }
    }

    // 14. Degraded collinear/non-Kabsch fit with large RMS (> 0.25m) must be rejected.
    {
        constexpr uint32_t kW = 1920, kH = 1080;
        const double pivot[3] = {0.0, 0.0, 900.0};
        const Quat4 qPrevToCur = axisAngleQuat(0.0, 0.0, 1.0, 0.08);
        double rPrevToCur[9]{};
        quatToMat3(qPrevToCur, rPrevToCur);

        std::vector<InstancePose> prevPoses, curPoses;
        for (uint32_t i = 0; i < 24u; ++i) {
            const double localP[3] = {-172.5 + static_cast<double>(i) * 15.0, 0.0, 0.0};
            double rotLocal[3]{};
            rotateVec(rPrevToCur, localP, rotLocal);

            const Quat4 baseQ = axisAngleQuat(0.0, 1.0, 0.0, static_cast<double>(i) * 5.0);
            const Quat4 curQ = canonicalizeQuat(quatMul(qPrevToCur, baseQ));
            uint32_t loP = 0, hiP = 0, loC = 0, hiC = 0;
            packQuat(baseQ, loP, hiP);
            packQuat(curQ, loC, hiC);

            InstancePose pPrev{};
            pPrev.slot = 2600u + i;
            pPrev.signature = 0xE00000ull + i;
            pPrev.scale = 1.0f;
            pPrev.pos[0] = static_cast<float>(pivot[0] + localP[0]);
            pPrev.pos[1] = static_cast<float>(pivot[1] + localP[1]);
            pPrev.pos[2] = static_cast<float>(pivot[2] + localP[2]);
            pPrev.q = unpackInstanceQuat(loP, hiP);

            InstancePose pCur = pPrev;
            const double jitter = (i % 2u == 0u) ? 0.9 : -0.9;
            pCur.pos[0] = static_cast<float>(pivot[0] + rotLocal[0]);
            pCur.pos[1] = static_cast<float>(pivot[1] + rotLocal[1] + jitter);
            pCur.pos[2] = static_cast<float>(pivot[2] + rotLocal[2]);
            pCur.q = unpackInstanceQuat(loC, hiC);

            prevPoses.push_back(pPrev);
            curPoses.push_back(pCur);
        }

        const CameraProjection cam = makeIdentityCamera(0.0, 0.0, 0.0);
        const StationMotionSolution sol = solveRotatingStation(prevPoses, curPoses, cam, cam, kW, kH);
        if (sol.valid) {
            std::printf("FAIL: high-RMS degraded non-Kabsch cluster should be rejected (rmsM=%.4f)\n",
                sol.rmsErrorM);
            return 25;
        }
    }

    // 15. Large rotating/maneuvering player ship with cockpit head-lag & t33 lever-arm lag
    // (spatialSpan ~ 193m, maxDist ~ 190m, meanDist ~ 112m, viewRot ~ 0.05 deg, viewTrans ~ 0.35m
    // during 1.8m camera step) must be rejected so Fleet Carrier / ship maneuvers never flicker StationMotion.
    {
        constexpr uint32_t kW = 3440, kH = 1440;
        const Quat4 qShip = axisAngleQuat(0.0, 1.0, 0.0, 0.30);
        const Quat4 qCamLag = axisAngleQuat(0.0, 1.0, 0.0, 0.25);
        double rShip[9]{};
        double rCamLag[9]{};
        quatToMat3(qShip, rShip);
        quatToMat3(qCamLag, rCamLag);

        CameraProjection camPrev = makeIdentityCamera(0.0, 0.0, 0.0);
        CameraProjection camNow = camPrev;
        for (unsigned r = 0; r < 3; ++r) {
            for (unsigned c = 0; c < 3; ++c) {
                camNow.worldFromView[r * 4 + c] = static_cast<float>(rCamLag[r * 3 + c]);
            }
        }
        camNow.worldFromView[11] = 1.8f;

        std::vector<InstancePose> prevPoses, curPoses;
        for (uint32_t i = 0; i < 24u; ++i) {
            const double localP[3] = {
                -60.0 + static_cast<double>(i % 3u) * 60.0,
                -10.0 + static_cast<double>((i / 3u) % 2u) * 20.0,
                30.0 + static_cast<double>(i / 6u) * 50.0
            };
            double rotP[3]{};
            rotateVec(rShip, localP, rotP);

            const Quat4 baseQ = axisAngleQuat(0.0, 0.0, 1.0, static_cast<double>(i) * 9.0);
            const Quat4 curQ = canonicalizeQuat(quatMul(qShip, baseQ));
            uint32_t loP = 0, hiP = 0, loC = 0, hiC = 0;
            packQuat(baseQ, loP, hiP);
            packQuat(curQ, loC, hiC);

            InstancePose pPrev{};
            pPrev.slot = 2800u + i;
            pPrev.signature = 0xF00000ull + i;
            pPrev.scale = 1.0f;
            pPrev.pos[0] = static_cast<float>(localP[0]);
            pPrev.pos[1] = static_cast<float>(localP[1]);
            pPrev.pos[2] = static_cast<float>(localP[2]);
            pPrev.q = unpackInstanceQuat(loP, hiP);

            InstancePose pCur = pPrev;
            pCur.pos[0] = static_cast<float>(rotP[0]);
            pCur.pos[1] = static_cast<float>(rotP[1]);
            pCur.pos[2] = static_cast<float>(rotP[2] + 1.45);
            pCur.q = unpackInstanceQuat(loC, hiC);

            prevPoses.push_back(pPrev);
            curPoses.push_back(pCur);
        }

        const StationMotionSolution sol = solveRotatingStation(prevPoses, curPoses, camNow, camPrev, kW, kH);
        if (sol.valid) {
            std::printf("FAIL: maneuvering large ship with head/lever lag triggered StationMotion (span=%.1f viewRot=%.3f viewTrans=%.2f)\n",
                sol.spatialSpanM, sol.viewRotDeg, sol.viewTransM);
            return 26;
        }
    }

    // 16. StationMotionTemporalGate: blocks 1-on/1-off flickering, requires 5 consistent frames
    // to arm, tolerates 1 isolated miss only after >= 8 steady frames, and resets on axis/rate jumps.
    {
        auto makeSol = [](double ax, double ay, double az, double deg) -> StationMotionSolution {
            StationMotionSolution s{};
            s.valid = true;
            s.rotationDeg = deg;
            const Quat4 q = axisAngleQuat(ax, ay, az, deg);
            quatToMat3(q, s.deltaR);
            return s;
        };
        const StationMotionSolution invalidSol{};
        const StationMotionSolution steadyZ = makeSol(0.0, 0.0, 1.0, 0.08);
        const StationMotionSolution shiftedX = makeSol(1.0, 0.0, 0.0, 0.08);
        const StationMotionSolution fastZ = makeSol(0.0, 0.0, 1.0, 0.35);

        StationMotionTemporalGate gate{};
        for (int i = 0; i < 20; ++i) {
            const bool active = gate.update((i % 2 == 0) ? steadyZ : invalidSol, true);
            if (active) {
                std::printf("FAIL: 1-on/1-off flicker armed StationMotionTemporalGate at frame %d\n", i);
                return 27;
            }
        }

        gate.reset();
        for (int f = 1; f <= 4; ++f) {
            if (gate.update(steadyZ, true)) {
                std::printf("FAIL: gate armed too early at frame %d\n", f);
                return 28;
            }
        }
        for (int f = 5; f <= 8; ++f) {
            if (!gate.update(steadyZ, true)) {
                std::printf("FAIL: gate failed to stay active at frame %d\n", f);
                return 29;
            }
        }
        // One isolated miss after >= 8 steady frames suspends for 1 frame, then recovers immediately.
        if (gate.update(invalidSol, true)) {
            std::printf("FAIL: gate remained active during missed frame\n");
            return 30;
        }
        if (!gate.update(steadyZ, true)) {
            std::printf("FAIL: gate failed to recover after single isolated miss post-steady-lock\n");
            return 31;
        }
        // A second miss before rebuilding 8 steady frames resets the gate completely.
        if (gate.update(invalidSol, true)) {
            std::printf("FAIL: gate remained active on second miss\n");
            return 32;
        }
        for (int f = 1; f <= 4; ++f) {
            if (gate.update(steadyZ, true)) {
                std::printf("FAIL: gate failed to require full 5-frame warmup after reset\n");
                return 33;
            }
        }
        if (!gate.update(steadyZ, true)) {
            std::printf("FAIL: gate failed to re-arm on 5th consecutive frame\n");
            return 34;
        }
        // Axis jump resets warmup.
        if (gate.update(shiftedX, true)) {
            std::printf("FAIL: gate did not reset on rotation axis change\n");
            return 35;
        }
        for (int f = 2; f <= 4; ++f) {
            if (gate.update(shiftedX, true)) return 36;
        }
        if (!gate.update(shiftedX, true)) return 37;
        // Rate jump resets warmup.
        const StationMotionSolution slowX = makeSol(1.0, 0.0, 0.0, 0.08);
        const StationMotionSolution fastX = makeSol(1.0, 0.0, 0.0, 0.35);
        (void)slowX;
        (void)fastZ;
        if (gate.update(fastX, true)) {
            std::printf("FAIL: gate did not reset on angular rate jump\n");
            return 38;
        }
    }

    // 17. StationMotionTemporalGate tolerates 2.2x single-frame dt jitter + StationMotionCoastState
    //     coasts up to kMaxStationCoastFrames only after kMinStationSteadyLockFrames.
    {
        auto makeSolFull = [](double ax, double ay, double az, double deg) -> StationMotionSolution {
            StationMotionSolution s{};
            s.valid = true;
            s.inlierCount = 120u;
            s.rotationDeg = deg;
            const Quat4 q = axisAngleQuat(ax, ay, az, deg);
            quatToMat3(q, s.deltaR);
            s.deltaT[0] = 0.0;
            s.deltaT[1] = 0.0;
            s.deltaT[2] = 0.0;
            s.bboxMin[0] = -400.0f; s.bboxMin[1] = -400.0f; s.bboxMin[2] = 400.0f;
            s.bboxMax[0] = 400.0f;  s.bboxMax[1] = 400.0f;  s.bboxMax[2] = 1200.0f;
            return s;
        };

        const StationMotionSolution nominal = makeSolFull(0.0, 0.0, 1.0, 0.031);
        const StationMotionSolution spikeDt = makeSolFull(0.0, 0.0, 1.0, 0.068);
        StationMotionTemporalGate dtGate{};
        for (int f = 1; f <= 8; ++f) dtGate.update(nominal, true);
        if (!dtGate.update(spikeDt, true) || !dtGate.update(nominal, true)) {
            std::printf("FAIL: gate reset on 2.2x single-frame dt jitter\n");
            return 39;
        }

        const CameraProjection camNow = makeIdentityCamera(0.0, 0.0, 0.0);
        const CameraProjection camPrev = makeIdentityCamera(0.5, 0.0, 0.0);
        StationMotionCoastState coast{};
        CelestialRecord rec{};

        // Before steady lock (< kMinStationSteadyLockFrames): coasting must be refused.
        for (uint32_t i = 0; i < kMinStationSteadyLockFrames - 1u; ++i) {
            coast.onLockedSolution(nominal);
        }
        if (coast.tryCoast(camNow, camPrev, 2560, 1440, &rec)) {
            std::printf("FAIL: coast armed before kMinStationSteadyLockFrames\n");
            return 40;
        }

        // After steady lock: coast succeeds for kMaxStationCoastFrames, then stops.
        for (uint32_t i = 0; i < kMinStationSteadyLockFrames; ++i) {
            coast.onLockedSolution(nominal);
        }
        for (uint32_t c = 0; c < kMaxStationCoastFrames; ++c) {
            if (!coast.tryCoast(camNow, camPrev, 2560, 1440, &rec)) {
                std::printf("FAIL: coast failed prematurely at step %u\n", c);
                return 41;
            }
        }
        if (coast.tryCoast(camNow, camPrev, 2560, 1440, &rec)) {
            std::printf("FAIL: coast exceeded kMaxStationCoastFrames\n");
            return 42;
        }
    }

    std::printf("PASS: station_motion_test\n");
    return 0;
}
