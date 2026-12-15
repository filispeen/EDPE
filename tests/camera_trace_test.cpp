#include "camera_trace.h"
#include "config.h"

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <limits>
#include <string>
#include <windows.h>

namespace {

constexpr float kPi = 3.14159265358979323846f;

edpe::CameraProjection makeCamera(float scaleX = 0.9627f, float scaleY = 2.2998f, float depthB = 0.025f) {
    return {{1.0f, 0.0f, 0.0f, 0.0f,
             0.0f, 1.0f, 0.0f, 0.0f,
             0.0f, 0.0f, 1.0f, 0.0f},
            scaleX, scaleY, depthB};
}

edpe::CameraProjection makeYawedCamera(float degrees, float scaleX = 0.9627f, float scaleY = 2.2998f) {
    auto cam = makeCamera(scaleX, scaleY);
    const float rad = degrees * kPi / 180.0f;
    const float c = std::cos(rad);
    const float s = std::sin(rad);
    // Rotate around +Y so cameraForward = (+sin, 0, +cos)
    cam.worldFromView[0] = c;
    cam.worldFromView[2] = s;
    cam.worldFromView[8] = -s;
    cam.worldFromView[10] = c;
    return cam;
}

edpe::CameraProjection makePitchedCamera(float degrees, float scaleX = 0.9627f, float scaleY = 2.2998f) {
    auto cam = makeCamera(scaleX, scaleY);
    const float rad = degrees * kPi / 180.0f;
    const float c = std::cos(rad);
    const float s = std::sin(rad);
    // Rotate around +X so cameraForward = (0, +sin, +cos), cameraUp = (0, +cos, -sin)
    cam.worldFromView[5] = c;
    cam.worldFromView[6] = s;
    cam.worldFromView[9] = -s;
    cam.worldFromView[10] = c;
    return cam;
}

struct ScopedEnvVar {
    std::wstring name;
    bool hadOld = false;
    std::wstring oldVal;

    ScopedEnvVar(const wchar_t* varName, const wchar_t* newVal) : name(varName) {
        wchar_t buf[256]{};
        const DWORD len = GetEnvironmentVariableW(varName, buf, 256);
        if (len > 0 && len < 256) {
            hadOld = true;
            oldVal.assign(buf, len);
        }
        SetEnvironmentVariableW(varName, newVal);
    }

    ~ScopedEnvVar() {
        SetEnvironmentVariableW(name.c_str(), hadOld ? oldVal.c_str() : nullptr);
    }
};

struct ScopedTempIni {
    std::filesystem::path path;

    explicit ScopedTempIni(const std::string& content) {
        wchar_t tempDir[MAX_PATH]{};
        GetTempPathW(MAX_PATH, tempDir);
        static unsigned s_counter = 0;
        wchar_t fileName[128]{};
        swprintf_s(fileName, L"edpe_camtrace_test_%lu_%u.ini",
                   static_cast<unsigned long>(GetCurrentProcessId()), ++s_counter);
        path = std::filesystem::path(tempDir) / fileName;
        std::ofstream out(path, std::ios::binary | std::ios::trunc);
        out.write(content.data(), static_cast<std::streamsize>(content.size()));
    }

    ~ScopedTempIni() {
        std::error_code ec;
        std::filesystem::remove(path, ec);
    }
};

int testShouldCheckStereoProbeVsCommitted() {
    if (!edpe::shouldCheckStereoProbeVsCommitted(false, false)) return 10;
    if (edpe::shouldCheckStereoProbeVsCommitted(true, false)) return 11;
    if (edpe::shouldCheckStereoProbeVsCommitted(false, true)) return 12;
    if (edpe::shouldCheckStereoProbeVsCommitted(true, true)) return 13;
    return 0;
}

int testComputeCameraAngularStep() {
    const auto base = makeCamera(0.9627f, 2.2998f);

    // +2.0 deg yaw at 3440x1440 -> yawDeg ~= +2.0, predMvX ~= +57.82 px, predMvY ~= 0.0
    {
        const auto yaw2 = makeYawedCamera(2.0f, 0.9627f, 2.2998f);
        const auto s = edpe::computeCameraAngularStep(base, yaw2, 3440, 1440);
        if (std::fabs(s.yawDeg - 2.0f) > 1e-3f) return 20;
        if (std::fabs(s.pitchDeg) > 1e-3f) return 21;
        if (std::fabs(s.predMvX - 57.82f) > 0.05f) return 22;
        if (std::fabs(s.predMvY) > 1e-3f) return 23;
    }

    // +2.0 deg pitch -> pitchDeg ~= +2.0, predMvY < 0
    {
        const auto pitch2 = makePitchedCamera(2.0f, 0.9627f, 2.2998f);
        const auto s = edpe::computeCameraAngularStep(base, pitch2, 3440, 1440);
        if (std::fabs(s.yawDeg) > 1e-3f) return 24;
        if (std::fabs(s.pitchDeg - 2.0f) > 1e-3f) return 25;
        if (std::fabs(s.predMvX) > 1e-3f) return 26;
        if (!(s.predMvY < -50.0f)) return 27;
    }

    // 0 deg -> all zeros
    {
        const auto s = edpe::computeCameraAngularStep(base, base, 3440, 1440);
        if (std::fabs(s.yawDeg) > 1e-5f || std::fabs(s.pitchDeg) > 1e-5f ||
            std::fabs(s.predMvX) > 1e-5f || std::fabs(s.predMvY) > 1e-5f) {
            return 28;
        }
    }

    // 90 deg yaw -> yawDeg ~= +90, predMvX == 0, predMvY == 0 (priorRay.z <= 0.1f)
    {
        const auto yaw90 = makeYawedCamera(90.0f, 0.9627f, 2.2998f);
        const auto s = edpe::computeCameraAngularStep(base, yaw90, 3440, 1440);
        if (std::fabs(s.yawDeg - 90.0f) > 1e-3f) return 29;
        if (s.predMvX != 0.0f || s.predMvY != 0.0f) return 30;
    }

    // Zero render dimensions or scaleX <= 0 -> yawDeg/pitchDeg preserved, predMv == 0
    {
        const auto yaw2 = makeYawedCamera(2.0f, 0.9627f, 2.2998f);
        const auto sZeroDim = edpe::computeCameraAngularStep(base, yaw2, 0, 1440);
        if (std::fabs(sZeroDim.yawDeg - 2.0f) > 1e-3f) return 31;
        if (sZeroDim.predMvX != 0.0f || sZeroDim.predMvY != 0.0f) return 32;

        auto badScale = base;
        badScale.scaleX = 0.0f;
        const auto sBadScale = edpe::computeCameraAngularStep(badScale, yaw2, 3440, 1440);
        if (std::fabs(sBadScale.yawDeg - 2.0f) > 1e-3f) return 33;
        if (sBadScale.predMvX != 0.0f || sBadScale.predMvY != 0.0f) return 34;
    }

    // Non-finite component -> all 4 fields == 0.0f
    {
        auto nanCam = base;
        nanCam.worldFromView[2] = std::numeric_limits<float>::quiet_NaN();
        const auto sNan = edpe::computeCameraAngularStep(base, nanCam, 3440, 1440);
        if (sNan.yawDeg != 0.0f || sNan.pitchDeg != 0.0f ||
            sNan.predMvX != 0.0f || sNan.predMvY != 0.0f) {
            return 35;
        }
    }

    return 0;
}

int testHalfToFloat() {
    // +0.0
    const float pz = edpe::halfToFloat(0x0000u);
    if (pz != 0.0f || std::signbit(pz)) return 40;

    // -0.0
    const float nz = edpe::halfToFloat(0x8000u);
    if (nz != 0.0f || !std::signbit(nz)) return 41;

    // +1.0
    if (edpe::halfToFloat(0x3C00u) != 1.0f) return 42;

    // -1.0
    if (edpe::halfToFloat(0xBC00u) != -1.0f) return 43;

    // 100.0 (exp=21 -> 6 -> 64, mant=0x240 -> 1 + 9/16 = 1.5625; 64 * 1.5625 = 100.0)
    if (edpe::halfToFloat(0x5640u) != 100.0f) return 44;

    // Smallest positive subnormal 0x0001 = 2^-24
    const float sub = edpe::halfToFloat(0x0001u);
    const float expectedSub = std::ldexp(1.0f, -24);
    if (std::fabs(sub - expectedSub) > 1e-12f) return 45;

    // +Inf
    const float pinf = edpe::halfToFloat(0x7C00u);
    if (!std::isinf(pinf) || std::signbit(pinf)) return 46;

    // -Inf
    const float ninf = edpe::halfToFloat(0xFC00u);
    if (!std::isinf(ninf) || !std::signbit(ninf)) return 47;

    // NaN
    const float nanv = edpe::halfToFloat(0x7E00u);
    if (!std::isnan(nanv)) return 48;

    return 0;
}

int testComputeMvSampleStats() {
    const float qnan = std::numeric_limits<float>::quiet_NaN();

    // 5 valid samples
    {
        const float vx[5] = {10.0f, -25.0f, 5.0f, 15.0f, 2.0f};
        const float vy[5] = {-1.0f, 4.0f, 0.0f, 2.0f, -3.0f};
        const auto st = edpe::computeMvSampleStats(vx, vy);
        if (st.validCount != 5u) return 50;
        if (std::fabs(st.medMvX - 5.0f) > 1e-5f) return 51;
        if (std::fabs(st.medMvY - 0.0f) > 1e-5f) return 52;
        if (std::fabs(st.maxAbsX - 25.0f) > 1e-5f) return 53;
    }

    // 4 valid + 1 NaN -> even median
    {
        const float vx[5] = {10.0f, qnan, 20.0f, 30.0f, 40.0f};
        const float vy[5] = {1.0f, qnan, 3.0f, 5.0f, 7.0f};
        const auto st = edpe::computeMvSampleStats(vx, vy);
        if (st.validCount != 4u) return 54;
        if (std::fabs(st.medMvX - 25.0f) > 1e-5f) return 55;
        if (std::fabs(st.medMvY - 4.0f) > 1e-5f) return 56;
        if (std::fabs(st.maxAbsX - 40.0f) > 1e-5f) return 57;
    }

    // Half-valid pair (vx finite, vy NaN) -> entire pair rejected
    {
        const float vx[5] = {1.0f, 999.0f, 3.0f, 5.0f, qnan};
        const float vy[5] = {2.0f, qnan,   4.0f, 6.0f, 8.0f};
        const auto st = edpe::computeMvSampleStats(vx, vy);
        if (st.validCount != 3u) return 58;
        if (std::fabs(st.medMvX - 3.0f) > 1e-5f) return 59;
        if (std::fabs(st.medMvY - 4.0f) > 1e-5f) return 60;
        if (std::fabs(st.maxAbsX - 5.0f) > 1e-5f) return 61;
    }

    // 0 valid -> validCount == 0, all 3 float fields NaN
    {
        const float vx[5] = {qnan, qnan, 1.0f, qnan, std::numeric_limits<float>::infinity()};
        const float vy[5] = {qnan, 2.0f, qnan, qnan, 0.0f};
        const auto st = edpe::computeMvSampleStats(vx, vy);
        if (st.validCount != 0u) return 62;
        if (!std::isnan(st.medMvX) || !std::isnan(st.medMvY) || !std::isnan(st.maxAbsX)) return 63;
    }

    return 0;
}

int testFrameCameraTraceStats() {
    edpe::FrameCameraTraceStats st{};
    st.recordCandidate(100);
    st.recordFltHit();
    st.recordCandidate(100);
    st.recordStageWrite(0x1234u, 0.15f, true, true, false);
    st.recordCandidate(100);
    st.recordStageWrite(0x5678u, std::numeric_limits<float>::quiet_NaN(), false, true, true);

    if (st.frame != 100ull) return 70;
    if (st.candidateCount != 3u) return 71;
    if (st.fltHits != 1u) return 72;
    if (st.stageWrites != 2u) return 73;
    if (st.winnerUnmapIdx != 3u) return 74;
    if (st.winnerCbPtr != 0x5678u) return 75;
    if (std::fabs(st.maxOverwriteRotDeg - 0.15f) > 1e-6f) return 76;
    if (st.winnerInScene != false || st.winnerParseOk != true || st.winnerSkipOnFootIpd != true) return 77;

    // Auto-reset on frame change
    st.recordCandidate(101);
    if (st.frame != 101ull || st.candidateCount != 1u || st.stageWrites != 0u ||
        st.fltHits != 0u || st.winnerUnmapIdx != 0u || st.winnerCbPtr != 0u ||
        st.maxOverwriteRotDeg != 0.0f || st.winnerInScene || st.winnerParseOk || st.winnerSkipOnFootIpd) {
        return 78;
    }

    return 0;
}

int testConfigDiagnostics() {
    // Ensure env vars are cleared before starting
    ScopedEnvVar clearTrace(L"EDPE_CAMERA_TRACE", nullptr);
    ScopedEnvVar clearMv(L"EDPE_CAMERA_TRACE_MV", nullptr);
    ScopedEnvVar clearFoot(L"EDPE_CAMERA_TRACE_ON_FOOT_ONLY", nullptr);

    // 1. Defaults when [Diagnostics] is absent -> section omitted in serializeIni()
    {
        ScopedTempIni ini("[Upscaler]\r\nBackend=0\r\n");
        edpe::Config cfg{};
        cfg.loadFrom(ini.path.wstring());
        if (cfg.cameraTraceEnabled != false || cfg.cameraTraceMaxFrames != 300u ||
            cfg.cameraTraceMvReadback != false || cfg.cameraTraceOnFootOnly != true) {
            return 80;
        }
        if (cfg.iniCameraTraceEnabled != false || cfg.iniCameraTraceMaxFrames != 300u ||
            cfg.iniCameraTraceMvReadback != false || cfg.iniCameraTraceOnFootOnly != true) {
            return 81;
        }
        const std::string serialized = cfg.serializeIni();
        if (serialized.find("[Diagnostics]") != std::string::npos) return 82;
    }

    // 2. Clamp tests: -1 -> 10, 5 -> 10, 5000 -> 1000, "abc" -> 10
    {
        const struct { const char* raw; unsigned expected; } cases[] = {
            {"-1", 10u},
            {"5", 10u},
            {"5000", 1000u},
            {"abc", 10u},
        };
        for (const auto& c : cases) {
            ScopedTempIni ini(std::string("[Diagnostics]\r\nCameraTraceMaxFrames=") + c.raw + "\r\n");
            edpe::Config cfg{};
            cfg.loadFrom(ini.path.wstring());
            if (cfg.iniCameraTraceMaxFrames != c.expected || cfg.cameraTraceMaxFrames != c.expected) {
                return 83;
            }
        }
    }

    // 3. Env overrides "1"/"0" override runtime fields but do NOT leak into serializeIni()
    {
        ScopedTempIni ini("[Upscaler]\r\nBackend=0\r\n");
        ScopedEnvVar envTrace(L"EDPE_CAMERA_TRACE", L"1");
        ScopedEnvVar envMv(L"EDPE_CAMERA_TRACE_MV", L"1");
        ScopedEnvVar envFoot(L"EDPE_CAMERA_TRACE_ON_FOOT_ONLY", L"0");

        edpe::Config cfg{};
        cfg.loadFrom(ini.path.wstring());
        if (!cfg.cameraTraceEnabled || !cfg.cameraTraceMvReadback || cfg.cameraTraceOnFootOnly) {
            return 84;
        }
        if (cfg.iniCameraTraceEnabled || cfg.iniCameraTraceMvReadback || !cfg.iniCameraTraceOnFootOnly) {
            return 85;
        }
        const std::string serialized = cfg.serializeIni();
        if (serialized.find("[Diagnostics]") != std::string::npos) return 86;
    }

    // 4. Invalid env ("", "true") are ignored (keep INI values)
    {
        ScopedTempIni ini(
            "[Diagnostics]\r\n"
            "CameraTrace=1\r\n"
            "CameraTraceMaxFrames=250\r\n"
            "CameraTraceMvReadback=0\r\n"
            "CameraTraceOnFootOnly=0\r\n");
        ScopedEnvVar envTrace(L"EDPE_CAMERA_TRACE", L"");
        ScopedEnvVar envMv(L"EDPE_CAMERA_TRACE_MV", L"true");
        ScopedEnvVar envFoot(L"EDPE_CAMERA_TRACE_ON_FOOT_ONLY", L"true");

        edpe::Config cfg{};
        cfg.loadFrom(ini.path.wstring());
        if (!cfg.cameraTraceEnabled || cfg.cameraTraceMaxFrames != 250u ||
            cfg.cameraTraceMvReadback || cfg.cameraTraceOnFootOnly) {
            return 87;
        }
    }

    // 5. Single non-default INI field -> serializeIni() emits [Diagnostics] with all 4 keys
    {
        ScopedTempIni ini("[Diagnostics]\r\nCameraTraceMvReadback=1\r\n");
        edpe::Config cfg{};
        cfg.loadFrom(ini.path.wstring());
        const std::string serialized = cfg.serializeIni();
        if (serialized.find("[Diagnostics]\r\n") == std::string::npos) return 88;
        if (serialized.find("CameraTrace=0\r\n") == std::string::npos) return 89;
        if (serialized.find("CameraTraceMaxFrames=300\r\n") == std::string::npos) return 90;
        if (serialized.find("CameraTraceMvReadback=1\r\n") == std::string::npos) return 91;
        if (serialized.find("CameraTraceOnFootOnly=1\r\n") == std::string::npos) return 92;
    }

    return 0;
}

} // namespace

int main() {
    if (int r = testShouldCheckStereoProbeVsCommitted()) return r;
    if (int r = testComputeCameraAngularStep()) return r;
    if (int r = testHalfToFloat()) return r;
    if (int r = testComputeMvSampleStats()) return r;
    if (int r = testFrameCameraTraceStats()) return r;
    if (int r = testConfigDiagnostics()) return r;
    return 0;
}
