#include "camera_delta.h"
#include "temporal_math.h"
#include "trace_fixture.h"

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

namespace {

int g_checks = 0;
int g_failures = 0;

#define CHECK(cond)                                                               \
    do {                                                                          \
        ++g_checks;                                                               \
        if (!(cond)) {                                                            \
            ++g_failures;                                                         \
            std::fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, #cond); \
        }                                                                         \
    } while (0)

struct ManifestEntry {
    std::string filename;
    uint32_t expectedFrames = 0u;
    uint32_t expectedResets = 0u;
    double maxResidualPx = 0.0;
};

std::filesystem::path tracesDir() {
#ifdef EDPE_SOURCE_DIR
    return std::filesystem::path(EDPE_SOURCE_DIR) / "tests" / "traces";
#else
    return std::filesystem::path("tests") / "traces";
#endif
}

bool loadManifest(const std::filesystem::path& path, std::vector<ManifestEntry>& out) {
    std::ifstream in(path);
    if (!in) return false;
    std::string line;
    while (std::getline(in, line)) {
        const size_t first = line.find_first_not_of(" \t\r\n");
        if (first == std::string::npos || line[first] == '#') continue;
        std::istringstream iss(line);
        ManifestEntry e{};
        if (!(iss >> e.filename >> e.expectedFrames >> e.expectedResets >> e.maxResidualPx)) {
            return false;
        }
        out.push_back(e);
    }
    return !out.empty();
}

// Verifies viewProj * invViewProj ~= I to catch corrupted matrix pairs.
double maxMatrixProductIdentityError(
    const std::array<float, 16>& a,
    const std::array<float, 16>& b) {
    double maxErr = 0.0;
    for (int r = 0; r < 4; ++r) {
        for (int c = 0; c < 4; ++c) {
            double sum = 0.0;
            for (int k = 0; k < 4; ++k) {
                sum += static_cast<double>(a[r * 4 + k]) * static_cast<double>(b[k * 4 + c]);
            }
            const double target = (r == c) ? 1.0 : 0.0;
            const double err = std::fabs(sum - target);
            if (err > maxErr) maxErr = err;
        }
    }
    return maxErr;
}

void testManifestReplay() {
    const auto dir = tracesDir();
    std::vector<ManifestEntry> entries;
    CHECK(loadManifest(dir / "manifest.txt", entries));
    CHECK(entries.size() == 4u);

    for (const auto& entry : entries) {
        edpe::trace::TraceData trace{};
        std::string err;
        const bool loaded = edpe::trace::loadTraceFile(dir / entry.filename, trace, &err);
        CHECK(loaded);
        if (!loaded) {
            std::fprintf(stderr, "  loadTraceFile(%s): %s\n", entry.filename.c_str(), err.c_str());
            continue;
        }

        CHECK(trace.header.version == edpe::trace::kTraceVersion);
        CHECK(trace.frames.size() == entry.expectedFrames);

        uint32_t resetCount = 0u;
        double maxResidualPx = 0.0;
        edpe::CameraProjection prevCam{};
        bool hasPrev = false;

        const unsigned W = trace.header.renderWidth;
        const unsigned H = trace.header.renderHeight;
        const float probeX = 0.5f * static_cast<float>(W);
        const float probeY = 0.5f * static_cast<float>(H);

        for (size_t i = 0; i < trace.frames.size(); ++i) {
            const auto& f = trace.frames[i];
            CHECK(std::isfinite(f.jitterX) && std::isfinite(f.jitterY));
            CHECK(std::fabs(f.jitterX) <= 0.501f && std::fabs(f.jitterY) <= 0.501f);

            const double invErr = maxMatrixProductIdentityError(f.viewProj, f.invViewProj);
            CHECK(std::isfinite(invErr) && invErr < 1e-3);

            edpe::CameraProjection cam{};
            CHECK(edpe::trace::matricesToCamera(f.invViewProj, cam));

            if (hasPrev) {
                const bool isReset = edpe::isCommittedCameraDiscontinuity(cam, prevCam);
                const auto delta = edpe::cameraDelta(prevCam, cam);
                CHECK(std::isfinite(delta.translation));
                CHECK(std::isfinite(delta.rotationDeg));
                CHECK(std::isfinite(delta.projection));
                CHECK(std::isfinite(delta.depthB));

                if (isReset) {
                    ++resetCount;
                    CHECK((f.flags & edpe::trace::kTraceFlagReset) != 0u);
                } else {
                    CHECK((f.flags & edpe::trace::kTraceFlagReset) == 0u);

                    // Verify forward + backward reprojection round-trip residual on a 25 m world point.
                    constexpr float testViewZ = 25.0f;
                    const float curRawDepth = cam.depthB / testViewZ;
                    float mvX = 0.0f, mvY = 0.0f;
                    const bool okFwd = edpe::cameraDepthMotion(
                        cam, prevCam, W, H, probeX, probeY, curRawDepth, &mvX, &mvY);
                    CHECK(okFwd);
                    CHECK(std::isfinite(mvX) && std::isfinite(mvY));

                    if ((f.flags & edpe::trace::kTraceFlagStationary) != 0u) {
                        const double mag = std::hypot(static_cast<double>(mvX), static_cast<double>(mvY));
                        if (mag > maxResidualPx) maxResidualPx = mag;
                    } else if (okFwd) {
                        // Compute exact prev viewZ for the same 3D world point and reproject back.
                        const double curX = (2.0 * (probeX + 0.5) / W - 1.0) * testViewZ / cam.scaleX;
                        const double curY = (1.0 - 2.0 * (probeY + 0.5) / H) * testViewZ / cam.scaleY;
                        const float* n = cam.worldFromView;
                        const double wx = n[0] * curX + n[1] * curY + n[2] * testViewZ + n[3] - prevCam.worldFromView[3];
                        const double wy = n[4] * curX + n[5] * curY + n[6] * testViewZ + n[7] - prevCam.worldFromView[7];
                        const double wz = n[8] * curX + n[9] * curY + n[10] * testViewZ + n[11] - prevCam.worldFromView[11];
                        const float* p = prevCam.worldFromView;
                        const double prevZ = p[2] * wx + p[6] * wy + p[10] * wz;
                        CHECK(prevZ > 0.1);
                        const float prevRawDepth = static_cast<float>(prevCam.depthB / prevZ);

                        float revX = 0.0f, revY = 0.0f;
                        const bool okRev = edpe::cameraDepthMotion(
                            prevCam, cam, W, H, probeX + mvX, probeY + mvY, prevRawDepth, &revX, &revY);
                        CHECK(okRev);
                        const double resPx = std::hypot(
                            static_cast<double>(mvX + revX),
                            static_cast<double>(mvY + revY));
                        CHECK(std::isfinite(resPx));
                        if (resPx > maxResidualPx) maxResidualPx = resPx;
                    }
                }
            }
            prevCam = cam;
            hasPrev = true;
        }

        CHECK(resetCount == entry.expectedResets);
        CHECK(maxResidualPx <= entry.maxResidualPx);
        std::printf("  fixture %-24s frames=%zu resets=%u maxResidualPx=%.6f\n",
                    entry.filename.c_str(), trace.frames.size(), resetCount, maxResidualPx);
    }
}

void testNegativeCorruptBuffers() {
    using namespace edpe::trace;

    // Build a valid 1-frame buffer first.
    TraceData valid{};
    valid.header = {kTraceVersion, 1u, 1920u, 1080u, 0u};
    TraceFrame frame{};
    frame.frameId = 1u;
    edpe::CameraProjection id{{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0}, 1.0f, 1.0f, 0.025f};
    cameraToMatrices(id, frame.viewProj, frame.invViewProj);
    valid.frames.push_back(frame);
    const std::vector<uint8_t> goodBuf = serializeTrace(valid);

    TraceData parsed{};
    std::string err;
    CHECK(parseTraceBuffer(goodBuf.data(), goodBuf.size(), parsed, &err));

    // 1. Bad magic
    {
        auto bad = goodBuf;
        bad[0] = 'X';
        CHECK(!parseTraceBuffer(bad.data(), bad.size(), parsed, &err));
    }

    // 2. Unsupported version (99 and 0)
    for (uint32_t badVer : {0u, 2u, 99u}) {
        auto bad = goodBuf;
        std::memcpy(bad.data() + 4u, &badVer, sizeof(badVer));
        CHECK(!parseTraceBuffer(bad.data(), bad.size(), parsed, &err));
    }

    // 3. Truncated header
    {
        CHECK(!parseTraceBuffer(goodBuf.data(), kTraceHeaderBytes - 1u, parsed, &err));
        CHECK(!parseTraceBuffer(nullptr, 0u, parsed, &err));
    }

    // 4. Truncated payload (1 byte short, half-frame short)
    {
        CHECK(!parseTraceBuffer(goodBuf.data(), goodBuf.size() - 1u, parsed, &err));
        CHECK(!parseTraceBuffer(goodBuf.data(), kTraceHeaderBytes + kTraceFrameBytes / 2u, parsed, &err));
    }

    // 5. Overflow / absurd frameCount (0xFFFFFFFF)
    {
        auto bad = goodBuf;
        const uint32_t hugeCount = 0xFFFFFFFFu;
        std::memcpy(bad.data() + 8u, &hugeCount, sizeof(hugeCount));
        CHECK(!parseTraceBuffer(bad.data(), bad.size(), parsed, &err));
    }
}

} // namespace

int main() {
    testManifestReplay();
    testNegativeCorruptBuffers();

    if (g_failures != 0) {
        std::fprintf(stderr, "binary_trace_replay_test: %d/%d checks FAILED\n", g_failures, g_checks);
        return 1;
    }
    std::printf("binary_trace_replay_test: all %d checks PASSED\n", g_checks);
    return 0;
}
