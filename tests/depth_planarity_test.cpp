#include <algorithm>
#include <cmath>
#include <cstdio>
#include <limits>

namespace {

struct Int2 {
    int x = 0;
    int y = 0;
};

struct Float2 {
    float x = 0.0f;
    float y = 0.0f;
};

struct DepthQuad {
    float d00 = 0.0f;
    float d10 = 0.0f;
    float d01 = 0.0f;
    float d11 = 0.0f;
};

bool hlslIsFinite(float x) {
    return std::fabs(x) <= 3.402823e38f;
}

float hlslLerp(float a, float b, float t) {
    return a + (b - a) * t;
}

bool tryPrevDepthTriangle(
    bool vAnchor, bool v1, bool v2, bool vOut,
    float dAnchor, float d1, float d2, float eOut,
    float u, float v, float expectedDepth, float tol, float maxGrad,
    float& bestErr) {
    if (!vAnchor || !v1 || !v2) return false;
    if (u + v > 1.0f) return false;
    if (vOut && eOut <= 4.0f * tol) return false;
    if (std::fabs(d1 - dAnchor) > maxGrad || std::fabs(d2 - dAnchor) > maxGrad) return false;
    const float plane = dAnchor + (d1 - dAnchor) * u + (d2 - dAnchor) * v;
    const float err = std::fabs(plane - expectedDepth);
    if (err <= tol) {
        bestErr = std::min(bestErr, err);
        return true;
    }
    return false;
}

// Mirror C++ reference of prevDepthMatchesEx() in src/motion_shader.h.
bool prevDepthMatchesExRef(
    Float2 prevRasterPx, float expectedDepth, Int2 maxCoord,
    const DepthQuad& quad, float& outBestErr, float& outMaxPrevD) {
    outBestErr = 1e30f;
    outMaxPrevD = 0.0f;
    if (!(expectedDepth > 0.0f) || !hlslIsFinite(expectedDepth)) return false;

    const Float2 raster{prevRasterPx.x - 0.5f, prevRasterPx.y - 0.5f};
    const Int2 base{
        static_cast<int>(std::floor(raster.x)),
        static_cast<int>(std::floor(raster.y)),
    };
    const float tol = std::max(1e-7f, 0.01f * expectedDepth);

    const float d00 = quad.d00;
    const float d10 = quad.d10;
    const float d01 = quad.d01;
    const float d11 = quad.d11;

    const bool v00 = (d00 > 0.0f && d00 <= 1.0f && hlslIsFinite(d00));
    const bool v10 = (d10 > 0.0f && d10 <= 1.0f && hlslIsFinite(d10));
    const bool v01 = (d01 > 0.0f && d01 <= 1.0f && hlslIsFinite(d01));
    const bool v11 = (d11 > 0.0f && d11 <= 1.0f && hlslIsFinite(d11));

    const float s00 = v00 ? d00 : 0.0f;
    const float s10 = v10 ? d10 : 0.0f;
    const float s01 = v01 ? d01 : 0.0f;
    const float s11 = v11 ? d11 : 0.0f;
    outMaxPrevD = std::max(std::max(s00, s10), std::max(s01, s11));

    const float e00 = v00 ? std::fabs(d00 - expectedDepth) : 1e30f;
    const float e10 = v10 ? std::fabs(d10 - expectedDepth) : 1e30f;
    const float e01 = v01 ? std::fabs(d01 - expectedDepth) : 1e30f;
    const float e11 = v11 ? std::fabs(d11 - expectedDepth) : 1e30f;
    const float best = std::min(std::min(e00, e10), std::min(e01, e11));
    outBestErr = best;
    if (best <= tol) return true;

    if (base.x < 0 || base.y < 0 || base.x >= maxCoord.x || base.y >= maxCoord.y) return false;
    const Float2 f{
        raster.x - static_cast<float>(base.x),
        raster.y - static_cast<float>(base.y),
    };
    if (v00 && v10 && v01 && v11) {
        const float bilinear = hlslLerp(hlslLerp(d00, d10, f.x), hlslLerp(d01, d11, f.x), f.y);
        const float biErr = std::fabs(bilinear - expectedDepth);
        if (biErr <= tol && std::fabs(d00 + d11 - d10 - d01) <= tol) {
            outBestErr = std::min(outBestErr, biErr);
            return true;
        }
    }

    const float maxGrad = 25.0f * tol;
    if (tryPrevDepthTriangle(v00, v10, v01, v11, s00, s10, s01, e11, f.x, f.y, expectedDepth, tol, maxGrad, outBestErr)) return true;
    if (tryPrevDepthTriangle(v10, v00, v11, v01, s10, s00, s11, e01, 1.0f - f.x, f.y, expectedDepth, tol, maxGrad, outBestErr)) return true;
    if (tryPrevDepthTriangle(v01, v11, v00, v10, s01, s11, s00, e10, f.x, 1.0f - f.y, expectedDepth, tol, maxGrad, outBestErr)) return true;
    if (tryPrevDepthTriangle(v11, v01, v10, v00, s11, s01, s10, e00, 1.0f - f.x, 1.0f - f.y, expectedDepth, tol, maxGrad, outBestErr)) return true;
    return false;
}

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

void testSmoothPlane4of4() {
    // Slanted plane d(x, y) = 0.20 + 0.02 * x + 0.01 * y
    // At f = (0.4, 0.3): expected = 0.211, nearest corner is 0.21 (err 0.001 < tol 0.00211)
    // Use steeper slope so nearest corner fails best <= tol and 4-of-4 bilinear handles it:
    // d00 = 0.20, d10 = 0.22, d01 = 0.22, d11 = 0.24 -> at f = (0.5, 0.5), plane = 0.22
    // Wait: d10 == 0.22 matches directly! Use d00 = 0.20, d10 = 0.22, d01 = 0.21, d11 = 0.23,
    // f = (0.45, 0.45): plane = 0.20 + 0.009 + 0.0045 = 0.2135, tol = 0.002135.
    // Corner diffs: |0.20-0.2135|=0.0135, |0.22-0.2135|=0.0065, |0.21-0.2135|=0.0035, |0.23-0.2135|=0.0165 -> all > tol.
    const DepthQuad q{0.20f, 0.22f, 0.21f, 0.23f};
    const Float2 px{10.5f + 0.45f, 20.5f + 0.45f};
    const float expected = 0.2135f;
    float bestErr = 0.0f;
    float maxPrevD = 0.0f;
    CHECK(prevDepthMatchesExRef(px, expected, {1919, 1079}, q, bestErr, maxPrevD));
    CHECK(bestErr <= 1e-5f);
    CHECK(std::fabs(maxPrevD - 0.23f) <= 1e-6f);
}

void testSilhouette3of4InvalidCorner() {
    const float qnan = std::numeric_limits<float>::quiet_NaN();
    const Int2 maxCoord{1919, 1079};

    // Plane: d(x, y) = 0.20 + 0.02 * x + 0.015 * y
    // d00 = 0.200, d10 = 0.220, d01 = 0.215, d11 = 0.235
    // Case A: missing d11 (0.0), f = (0.35, 0.35) -> f.x + f.y = 0.70 <= 1.0
    {
        const DepthQuad q{0.200f, 0.220f, 0.215f, 0.0f};
        const float expected = 0.200f + 0.020f * 0.35f + 0.015f * 0.35f; // 0.21225
        float bestErr = 0.0f, maxD = 0.0f;
        CHECK(prevDepthMatchesExRef({10.5f + 0.35f, 10.5f + 0.35f}, expected, maxCoord, q, bestErr, maxD));
        CHECK(bestErr <= 1e-5f);
    }

    // Case B: missing d01 (NaN), f = (0.70, 0.35) -> f.y <= f.x
    {
        const DepthQuad q{0.200f, 0.220f, qnan, 0.235f};
        const float expected = 0.200f + 0.020f * 0.70f + 0.015f * 0.35f; // 0.21925 -> use f=(0.65, 0.35): 0.21825? Check corner diffs:
        // At f = (0.60, 0.35): plane = 0.200 + 0.012 + 0.00525 = 0.21725, tol = 0.0021725
        // diffs: |0.20-0.21725|=0.01725, |0.22-0.21725|=0.00275 > tol, |0.235-0.21725|=0.01775
        (void)expected;
        const float expB = 0.200f + 0.020f * 0.60f + 0.015f * 0.35f;
        float bestErr = 0.0f, maxD = 0.0f;
        CHECK(prevDepthMatchesExRef({10.5f + 0.60f, 10.5f + 0.35f}, expB, maxCoord, q, bestErr, maxD));
        CHECK(bestErr <= 1e-5f);
    }

    // Case C: missing d10 (0.0), f = (0.35, 0.65) -> f.x <= f.y
    {
        const DepthQuad q{0.200f, 0.0f, 0.215f, 0.235f};
        const float expC = 0.200f + 0.020f * 0.35f + 0.015f * 0.65f; // 0.21675 -> wait |0.215-0.21675|=0.00175 < tol!
        // Use slightly steeper plane: d00=0.20, d01=0.22, d11=0.24, f=(0.35, 0.65):
        // plane = 0.20 + 0.02*0.35 + 0.02*0.65 = 0.22 -> hits d01!
        // Use d00=0.20, d01=0.225, d11=0.255, f=(0.40, 0.60):
        // plane = 0.225 + (0.255 - 0.225)*0.40 + (0.200 - 0.225)*0.40 = 0.225 + 0.012 - 0.010 = 0.227? Still close to 0.225!
        // Use f=(0.45, 0.70): plane = 0.225 + 0.030*0.45 - 0.025*0.30 = 0.231, tol=0.00231.
        // diffs: |0.20-0.231|=0.031, |0.225-0.231|=0.006 > tol, |0.255-0.231|=0.024.
        (void)q;
        (void)expC;
        const DepthQuad qC{0.200f, 0.0f, 0.225f, 0.255f};
        const float expectedC = 0.225f + (0.255f - 0.225f) * 0.45f + (0.200f - 0.225f) * (1.0f - 0.70f);
        float bestErr = 0.0f, maxD = 0.0f;
        CHECK(prevDepthMatchesExRef({10.5f + 0.45f, 10.5f + 0.70f}, expectedC, maxCoord, qC, bestErr, maxD));
        CHECK(bestErr <= 1e-5f);
    }

    // Case D: missing d00 (0.0), f = (0.65, 0.65) -> f.x + f.y = 1.30 >= 1.0
    {
        // d10=0.220, d01=0.215, d11=0.245
        // plane = 0.245 + (0.215 - 0.245)*0.35 + (0.220 - 0.245)*0.35 = 0.245 - 0.0105 - 0.00875 = 0.22575, tol=0.0022575
        // diffs: |0.220-0.22575|=0.00575 > tol, |0.215-0.22575|=0.01075, |0.245-0.22575|=0.01925
        const DepthQuad qD{0.0f, 0.220f, 0.215f, 0.245f};
        const float expectedD = 0.245f + (0.215f - 0.245f) * 0.35f + (0.220f - 0.245f) * 0.35f;
        float bestErr = 0.0f, maxD = 0.0f;
        CHECK(prevDepthMatchesExRef({10.5f + 0.65f, 10.5f + 0.65f}, expectedD, maxCoord, qD, bestErr, maxD));
        CHECK(bestErr <= 1e-5f);
    }
}

void testSilhouette3of4DistantOutlierCorner() {
    const Int2 maxCoord{1919, 1079};
    // All 4 texels valid in (0, 1], but d11 = 0.005 is distant background (|0.005 - 0.21225| > 4*tol).
    // (f.x, f.y) = (0.35, 0.35) lies inside valid triangle (d00, d10, d01).
    const DepthQuad q{0.200f, 0.220f, 0.215f, 0.005f};
    const float expected = 0.200f + 0.020f * 0.35f + 0.015f * 0.35f; // 0.21225
    float bestErr = 0.0f, maxD = 0.0f;
    CHECK(prevDepthMatchesExRef({10.5f + 0.35f, 10.5f + 0.35f}, expected, maxCoord, q, bestErr, maxD));
    CHECK(bestErr <= 1e-5f);
}

void testDisocclusionOnMissingCornerSide() {
    const Int2 maxCoord{1919, 1079};
    // Same silhouette edge as above (d11 = 0.0 or distant 0.005),
    // but f = (0.75, 0.75) lies on the d11 side of the diagonal (f.x + f.y = 1.5 > 1.0).
    // Must NOT extrapolate onto the foreign object -> false!
    {
        const DepthQuad qZero{0.200f, 0.220f, 0.215f, 0.0f};
        const float expected = 0.200f + 0.020f * 0.75f + 0.015f * 0.75f; // 0.22625
        float bestErr = 0.0f, maxD = 0.0f;
        CHECK(!prevDepthMatchesExRef({10.5f + 0.75f, 10.5f + 0.75f}, expected, maxCoord, qZero, bestErr, maxD));
    }
    {
        const DepthQuad qFar{0.200f, 0.220f, 0.215f, 0.005f};
        const float expected = 0.200f + 0.020f * 0.75f + 0.015f * 0.75f; // 0.22625
        float bestErr = 0.0f, maxD = 0.0f;
        CHECK(!prevDepthMatchesExRef({10.5f + 0.75f, 10.5f + 0.75f}, expected, maxCoord, qFar, bestErr, maxD));
    }
    // Missing d00, sample on d00 side (f = (0.2, 0.2), f.x + f.y = 0.4 < 1.0) -> false!
    {
        const DepthQuad qD{0.0f, 0.220f, 0.215f, 0.245f};
        const float expected = 0.245f + (0.215f - 0.245f) * 0.80f + (0.220f - 0.245f) * 0.80f; // 0.201
        float bestErr = 0.0f, maxD = 0.0f;
        CHECK(!prevDepthMatchesExRef({10.5f + 0.20f, 10.5f + 0.20f}, expected, maxCoord, qD, bestErr, maxD));
    }
}

void testRejectsSteepFalsePlaneAndNonOutlierQuad() {
    const Int2 maxCoord{1919, 1079};
    // Huge depth cliff between d00=0.80 and d10=0.10, d01=0.10 -> exceeds maxGrad (25 * tol).
    {
        const DepthQuad qCliff{0.80f, 0.10f, 0.10f, 0.0f};
        const float expected = 0.80f + (0.10f - 0.80f) * 0.40f + (0.10f - 0.80f) * 0.40f; // 0.24
        float bestErr = 0.0f, maxD = 0.0f;
        CHECK(!prevDepthMatchesExRef({10.5f + 0.40f, 10.5f + 0.40f}, expected, maxCoord, qCliff, bestErr, maxD));
    }
    // Only 2 valid texels -> false.
    {
        const DepthQuad qTwo{0.20f, 0.22f, 0.0f, 0.0f};
        float bestErr = 0.0f, maxD = 0.0f;
        CHECK(!prevDepthMatchesExRef({10.5f + 0.50f, 10.5f + 0.10f}, 0.21f, maxCoord, qTwo, bestErr, maxD));
    }
    // All 4 texels valid, non-planar quad, but 4th corner is NOT an outlier (|d11 - expected| <= 4 * tol) -> false.
    {
        // d00=0.200, d10=0.210, d01=0.210, plane at (0.35, 0.35) = 0.207, tol = 0.00207, 4*tol = 0.00828
        // Pick d11 = 0.214 -> |d00+d11-d10-d01| = |0.414 - 0.420| = 0.006 > tol (4-of-4 fails),
        // and |d11 - 0.207| = 0.007 <= 4*tol (not an outlier -> 3-of-4 also rejects).
        const DepthQuad qNoisy{0.200f, 0.210f, 0.210f, 0.214f};
        float bestErr = 0.0f, maxD = 0.0f;
        CHECK(!prevDepthMatchesExRef({10.5f + 0.35f, 10.5f + 0.35f}, 0.207f, maxCoord, qNoisy, bestErr, maxD));
    }
}

void testInvalidExpectedDepthAndNaNInf() {
    const float qnan = std::numeric_limits<float>::quiet_NaN();
    const float pinf = std::numeric_limits<float>::infinity();
    const float ninf = -std::numeric_limits<float>::infinity();
    const DepthQuad q{0.20f, 0.20f, 0.20f, 0.20f};
    const Int2 maxCoord{1919, 1079};
    float bestErr = 0.0f, maxD = 0.0f;

    CHECK(!prevDepthMatchesExRef({10.5f, 10.5f}, 0.0f, maxCoord, q, bestErr, maxD));
    CHECK(!prevDepthMatchesExRef({10.5f, 10.5f}, -0.1f, maxCoord, q, bestErr, maxD));
    CHECK(!prevDepthMatchesExRef({10.5f, 10.5f}, qnan, maxCoord, q, bestErr, maxD));
    CHECK(!prevDepthMatchesExRef({10.5f, 10.5f}, pinf, maxCoord, q, bestErr, maxD));
    CHECK(!prevDepthMatchesExRef({10.5f, 10.5f}, ninf, maxCoord, q, bestErr, maxD));

    const DepthQuad qAllNan{qnan, qnan, pinf, ninf};
    CHECK(!prevDepthMatchesExRef({10.5f, 10.5f}, 0.20f, maxCoord, qAllNan, bestErr, maxD));
    CHECK(maxD == 0.0f);
}

} // namespace

int main() {
    testSmoothPlane4of4();
    testSilhouette3of4InvalidCorner();
    testSilhouette3of4DistantOutlierCorner();
    testDisocclusionOnMissingCornerSide();
    testRejectsSteepFalsePlaneAndNonOutlierQuad();
    testInvalidExpectedDepthAndNaNInf();

    if (g_failures != 0) {
        std::fprintf(stderr, "depth_planarity_test: %d/%d checks FAILED\n", g_failures, g_checks);
        return 1;
    }
    std::printf("depth_planarity_test: all %d checks PASSED\n", g_checks);
    return 0;
}
