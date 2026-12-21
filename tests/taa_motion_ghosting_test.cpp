#include "motion_pass.h"
#include "taa_pass.h"
#include "temporal_math.h"
#include "upscaler_backend.h"

#include <d3d11.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <utility>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace {

uint32_t gWidth = 3840;
uint32_t gHeight = 2160;
bool gFastMode = false;

bool isFastTestEnv() {
    wchar_t buf[16]{};
    return GetEnvironmentVariableW(L"EDPE_FAST_TESTS", buf, 16) > 0 ||
           GetEnvironmentVariableW(L"CI", buf, 16) > 0 ||
           GetEnvironmentVariableW(L"GITHUB_ACTIONS", buf, 16) > 0;
}
constexpr float kScaleX = 0.9f;
constexpr float kScaleY = 1.6f;
constexpr float kDepthB = 0.025f;
constexpr float kFloorY = -2.0f;
constexpr float kBackWallZ = 24.0f;
constexpr float kPillarZ = 6.0f;
constexpr float kPillarHalfW = 0.65f;
constexpr float kPillarMinY = -2.0f;
constexpr float kPillarMaxY = 2.5f;
// Distant thin vertical railing bars at z = 21.5m (~2.5 px wide at 3840x2160)
constexpr float kRailZ = 21.5f;
float gRailHalfW = 0.015f; // ~2.4 px wide on 4K screen at z=21.5m (scaled with gWidth)
constexpr float kRailMinY = -2.0f;
constexpr float kRailMaxY = 1.6f;

struct MotionProfile {
    const char* name;
    float vx, vy, vz;       // world translation per frame (meters)
    float yaw, pitch, roll; // rotation per frame (radians)
};

edpe::CameraProjection buildCamera(float px, float py, float pz, float yaw, float pitch, float roll) {
    const float cy = std::cos(yaw), sy = std::sin(yaw);
    const float cp = std::cos(pitch), sp = std::sin(pitch);
    const float cr = std::cos(roll), sr = std::sin(roll);

    // R = Ry(yaw) * Rx(pitch) * Rz(roll)
    const float r00 = cy * cr + sy * sp * sr;
    const float r01 = -cy * sr + sy * sp * cr;
    const float r02 = sy * cp;

    const float r10 = cp * sr;
    const float r11 = cp * cr;
    const float r12 = -sp;

    const float r20 = -sy * cr + cy * sp * sr;
    const float r21 = sy * sr + cy * sp * cr;
    const float r22 = cy * cp;

    edpe::CameraProjection cam{};
    cam.worldFromView[0] = r00; cam.worldFromView[1] = r01; cam.worldFromView[2]  = r02; cam.worldFromView[3]  = px;
    cam.worldFromView[4] = r10; cam.worldFromView[5] = r11; cam.worldFromView[6]  = r12; cam.worldFromView[7]  = py;
    cam.worldFromView[8] = r20; cam.worldFromView[9] = r21; cam.worldFromView[10] = r22; cam.worldFromView[11] = pz;
    cam.scaleX = kScaleX;
    cam.scaleY = kScaleY;
    cam.depthB = kDepthB;
    return cam;
}

enum class SurfaceKind : uint8_t {
    BackWall = 0,
    Floor = 1,
    Pillar = 2,
    DistantRail = 3,
};

struct RenderedScene {
    std::vector<uint32_t> color;       // RGBA8_UNORM
    std::vector<float> depth;          // Reversed-Z depthB / viewZ
    std::vector<SurfaceKind> surface;  // Ground-truth surface ID per pixel
    std::vector<float> luma;           // Ground-truth luma per pixel
};

uint8_t toU8(float v) {
    return static_cast<uint8_t>(std::lround(std::clamp(v, 0.0f, 1.0f) * 255.0f));
}

uint32_t packRgba(float r, float g, float b) {
    return static_cast<uint32_t>(toU8(r)) |
           (static_cast<uint32_t>(toU8(g)) << 8) |
           (static_cast<uint32_t>(toU8(b)) << 16) |
           (0xFFu << 24);
}

float unpackLuma(uint32_t rgba) {
    const float r = static_cast<float>(rgba & 0xFFu) / 255.0f;
    const float g = static_cast<float>((rgba >> 8) & 0xFFu) / 255.0f;
    const float b = static_cast<float>((rgba >> 16) & 0xFFu) / 255.0f;
    return 0.2126f * r + 0.7152f * g + 0.0722f * b;
}

// Ray-casts a synthetic hangar scene (contrasty floor grating + bright foreground pillar + dark back wall)
// with exact subpixel Halton jitter offset applied in screen space.
RenderedScene renderScene(const edpe::CameraProjection& cam, float jitterX, float jitterY) {
    RenderedScene out;
    const size_t n = static_cast<size_t>(gWidth) * gHeight;
    out.color.assign(n, packRgba(0.06f, 0.06f, 0.07f));
    out.depth.assign(n, 0.0f);
    out.surface.assign(n, SurfaceKind::BackWall);
    out.luma.assign(n, 0.06f);

    const float cx = cam.worldFromView[3];
    const float cy = cam.worldFromView[7];
    const float cz = cam.worldFromView[11];

    for (uint32_t iy = 0; iy < gHeight; ++iy) {
        for (uint32_t ix = 0; ix < gWidth; ++ix) {
            // Unjittered pixel center corresponding to rasterized sample (ix + 0.5, iy + 0.5)
            const float ux = (static_cast<float>(ix) + 0.5f) - jitterX;
            const float uy = (static_cast<float>(iy) + 0.5f) - jitterY;
            const float ndcX = 2.0f * ux / static_cast<float>(gWidth) - 1.0f;
            const float ndcY = 1.0f - 2.0f * uy / static_cast<float>(gHeight);

            const float vx = ndcX / cam.scaleX;
            const float vy = ndcY / cam.scaleY;
            const float vz = 1.0f;

            // World ray direction = R * viewRay (t parameter == viewZ!)
            const float dx = cam.worldFromView[0] * vx + cam.worldFromView[1] * vy + cam.worldFromView[2] * vz;
            const float dy = cam.worldFromView[4] * vx + cam.worldFromView[5] * vy + cam.worldFromView[6] * vz;
            const float dz = cam.worldFromView[8] * vx + cam.worldFromView[9] * vy + cam.worldFromView[10] * vz;

            float bestZ = 1e9f;
            SurfaceKind kind = SurfaceKind::BackWall;
            float r = 0.06f, g = 0.06f, b = 0.07f;

            // 1. Back wall plane z = kBackWallZ
            if (std::fabs(dz) > 1e-6f) {
                const float t = (kBackWallZ - cz) / dz;
                if (t > 0.25f && t < bestZ) {
                    bestZ = t;
                    kind = SurfaceKind::BackWall;
                    r = 0.06f; g = 0.06f; b = 0.07f;
                }
            }

            // 2. Hangar floor plane y = kFloorY with high-contrast grating stripes
            if (dy < -1e-6f) {
                const float t = (kFloorY - cy) / dy;
                if (t > 0.25f && t < bestZ) {
                    const float wx = cx + dx * t;
                    const float wz = cz + dz * t;
                    bestZ = t;
                    kind = SurfaceKind::Floor;
                    const int gx = static_cast<int>(std::floor(wx * 2.0f));
                    const int gz = static_cast<int>(std::floor(wz * 1.5f));
                    const bool stripe = ((gx ^ gz) & 1) != 0;
                    const float v = stripe ? 0.58f : 0.08f;
                    r = v; g = v * 0.95f; b = v * 0.85f;
                }
            }

            // 2b. Distant thin 2-3px vertical railing bars at z = kRailZ (x = -4.5..-2.0m, 0.45m spacing)
            if (std::fabs(dz) > 1e-6f) {
                const float t = (kRailZ - cz) / dz;
                if (t > 0.25f && t < bestZ) {
                    const float wx = cx + dx * t;
                    const float wy = cy + dy * t;
                    if (wx >= -4.8f && wx <= -1.8f && wy >= kRailMinY && wy <= kRailMaxY) {
                        const float cell = std::fmod(std::fabs(wx + 10.0f), 0.45f);
                        const float distToBar = (std::min)(cell, 0.45f - cell);
                        if (distToBar <= gRailHalfW) {
                            bestZ = t;
                            kind = SurfaceKind::DistantRail;
                            r = 0.88f; g = 0.82f; b = 0.45f;
                        }
                    }
                }
            }

            // 3. Bright foreground pillar/hull slab at z = kPillarZ
            if (std::fabs(dz) > 1e-6f) {
                const float t = (kPillarZ - cz) / dz;
                if (t > 0.25f && t < bestZ) {
                    const float wx = cx + dx * t;
                    const float wy = cy + dy * t;
                    if (std::fabs(wx) <= kPillarHalfW && wy >= kPillarMinY && wy <= kPillarMaxY) {
                        bestZ = t;
                        kind = SurfaceKind::Pillar;
                        r = 0.94f; g = 0.92f; b = 0.88f;
                    }
                }
            }

            const size_t idx = static_cast<size_t>(iy) * gWidth + ix;
            out.color[idx] = packRgba(r, g, b);
            out.depth[idx] = (bestZ < 1e8f) ? std::clamp(cam.depthB / bestZ, 0.0f, 1.0f) : 0.0f;
            out.surface[idx] = kind;
            out.luma[idx] = 0.2126f * r + 0.7152f * g + 0.0722f * b;
        }
    }
    return out;
}

bool uploadDepth32G8(ID3D11DeviceContext* ctx, ID3D11Texture2D* dst, ID3D11Texture2D* staging,
                     const std::vector<float>& depth) {
    D3D11_MAPPED_SUBRESOURCE m{};
    if (FAILED(ctx->Map(staging, 0, D3D11_MAP_WRITE, 0, &m))) return false;
    struct D32S32 { float d; uint32_t s; };
    auto* bytes = static_cast<uint8_t*>(m.pData);
    for (uint32_t y = 0; y < gHeight; ++y) {
        auto* row = reinterpret_cast<D32S32*>(bytes + static_cast<size_t>(y) * m.RowPitch);
        const float* src = depth.data() + static_cast<size_t>(y) * gWidth;
        for (uint32_t x = 0; x < gWidth; ++x) {
            row[x].d = src[x];
            row[x].s = 0u;
        }
    }
    ctx->Unmap(staging, 0);
    ctx->CopyResource(dst, staging);
    return true;
}

bool runMotionProfile(ID3D11Device* device, ID3D11DeviceContext* ctx,
                      edpe::MotionPass& motionPass, edpe::TaaPass& taaPass,
                      ID3D11Texture2D* colorTex, ID3D11ShaderResourceView* colorSrv,
                      ID3D11Texture2D* depthTex[2], ID3D11ShaderResourceView* depthSrv[2],
                      ID3D11Texture2D* depthStaging,
                      ID3D11Texture2D* outTex, ID3D11RenderTargetView* outRtv,
                      ID3D11Texture2D* readbackStaging,
                      const MotionProfile& prof) {
    constexpr int kFrames = 8;
    constexpr int kEvalStart = 6;

    taaPass.resetHistory();

    float px = 0.0f, py = 0.0f, pz = 0.0f;
    float yaw = 0.0f, pitch = -0.10f, roll = 0.0f;

    edpe::CameraProjection prevCam{};
    edpe::ProjectionJitter prevJ{};
    RenderedScene prevScene{};

    float worstDisocclGhost = 0.0f;
    double floorErrSum = 0.0;
    uint64_t floorPixelCount = 0;
    uint64_t disocclPixelCount = 0;
    double railPeakSum = 0.0;
    uint64_t railRowCount = 0;
    std::vector<float> railPrevRowPeaks;
    double railDeltaSqSum = 0.0;
    uint64_t railDeltaCount = 0;
    int curIdx = 0;

    for (int t = 0; t < kFrames; ++t) {
        if (t > 0) {
            px += prof.vx;
            py += prof.vy;
            pz += prof.vz;
            yaw += prof.yaw;
            pitch += prof.pitch;
            roll += prof.roll;
        }

        const auto camNow = buildCamera(px, py, pz, yaw, pitch, roll);
        const auto jit = edpe::projectionJitter(static_cast<uint64_t>(t), gWidth, gHeight, 8u);
        const auto scene = renderScene(camNow, jit.pixelX, jit.pixelY);
        RenderedScene refUnjittered;
        if (t >= kEvalStart - 1) {
            refUnjittered = renderScene(camNow, 0.0f, 0.0f);
        }

        ctx->UpdateSubresource(colorTex, 0, nullptr, scene.color.data(), gWidth * sizeof(uint32_t), 0);
        if (!uploadDepth32G8(ctx, depthTex[curIdx], depthStaging, scene.depth)) {
            return false;
        }

        const bool isReset = (t == 0);
        const auto& camPrev = isReset ? camNow : prevCam;
        ID3D11ShaderResourceView* prevDepthSrv = isReset ? nullptr : depthSrv[curIdx ^ 1];

        // Enable clampCockpit=true + enableReactiveOutput=true to validate both hangar floor
        // world-motion preservation and MotionPass -> TaaPass disocclusion rejection.
        if (!motionPass.render(depthSrv[curIdx], camNow, camPrev, gWidth, gHeight,
                               jit.pixelX, jit.pixelY,
                               isReset ? 0.0f : prevJ.pixelX,
                               isReset ? 0.0f : prevJ.pixelY,
                               isReset, prevDepthSrv,
                               /*preserveContextState=*/true,
                               /*zeroTranslation=*/false,
                               /*enableClassOutput=*/false,
                               /*weaponMotion=*/nullptr,
                               /*sceneStencil=*/nullptr,
                               /*celestialRecords=*/nullptr,
                               /*celestialCount=*/0u,
                               /*clampCockpit=*/true,
                               /*enableReactiveOutput=*/true,
                               /*inSrv=*/false)) {
            std::printf("  [FAIL] %s: MotionPass::render failed at frame %d\n", prof.name, t);
            return false;
        }

        if (!taaPass.render(ctx, colorSrv, motionPass.output(), depthSrv[curIdx],
                            outRtv, outTex, gWidth, gHeight,
                            jit.pixelX, jit.pixelY, isReset, gWidth, gHeight,
                            isReset ? 0.0f : prevJ.pixelX,
                            isReset ? 0.0f : prevJ.pixelY,
                            kDepthB, prevDepthSrv, DXGI_FORMAT_UNKNOWN,
                            motionPass.reactiveMask(), nullptr, nullptr, false,
                            &camNow, &camPrev)) {
            std::printf("  [FAIL] %s: TaaPass::render failed at frame %d\n", prof.name, t);
            return false;
        }

        if (t >= kEvalStart) {
            ctx->CopyResource(readbackStaging, outTex);
            D3D11_MAPPED_SUBRESOURCE mapped{};
            if (FAILED(ctx->Map(readbackStaging, 0, D3D11_MAP_READ, 0, &mapped))) return false;
            const auto* base = static_cast<const uint8_t*>(mapped.pData);

            for (uint32_t y = 4; y < gHeight - 4; ++y) {
                const auto* row = reinterpret_cast<const uint32_t*>(base + static_cast<size_t>(y) * mapped.RowPitch);
                for (uint32_t x = 4; x < gWidth - 4; ++x) {
                    const size_t idx = static_cast<size_t>(y) * gWidth + x;
                    const float outL = unpackLuma(row[x]);

                    // 1. Newly disoccluded dark back-wall pixels that were covered by the bright pillar last frame
                    if (refUnjittered.surface[idx] == SurfaceKind::BackWall &&
                        prevScene.surface[idx] == SurfaceKind::Pillar) {
                        // Exclude 1px anti-aliased boundary right next to the pillar or bright floor horizon
                        bool nearOtherSurface = false;
                        for (int oy = -1; oy <= 1 && !nearOtherSurface; ++oy) {
                            for (int ox = -1; ox <= 1; ++ox) {
                                if (refUnjittered.surface[static_cast<size_t>(y + oy) * gWidth + (x + ox)] != SurfaceKind::BackWall) {
                                    nearOtherSurface = true;
                                    break;
                                }
                            }
                        }
                        if (!nearOtherSurface) {
                            const float ghost = std::fabs(outL - refUnjittered.luma[idx]);
                            worstDisocclGhost = std::max(worstDisocclGhost, ghost);
                            ++disocclPixelCount;
                        }
                    }

                    // 2. Interior hangar floor pixels (exclude 1px grating transitions to measure temporal smearing)
                    if (refUnjittered.surface[idx] == SurfaceKind::Floor) {
                        const float refL = refUnjittered.luma[idx];
                        bool uniformPatch = true;
                        for (int oy = -1; oy <= 1 && uniformPatch; ++oy) {
                            for (int ox = -1; ox <= 1; ++ox) {
                                if (std::fabs(refUnjittered.luma[static_cast<size_t>(y + oy) * gWidth + (x + ox)] - refL) >= 0.02f) {
                                    uniformPatch = false;
                                    break;
                                }
                            }
                        }
                        if (uniformPatch) {
                            floorErrSum += std::fabs(outL - refL);
                            ++floorPixelCount;
                        }
                    }
                }
            }
            // 3. Distant 2-3px thin railing visibility & temporal flicker stability
            std::vector<float> curRowPeaks;
            curRowPeaks.reserve(gHeight / 2);
            for (uint32_t y = gHeight / 4; y < (gHeight * 5) / 8; y += 2) {
                const auto* row = reinterpret_cast<const uint32_t*>(base + static_cast<size_t>(y) * mapped.RowPitch);
                float rowMaxRail = 0.0f;
                bool hasRail = false;
                for (uint32_t x = 4; x < gWidth / 2; ++x) {
                    if (refUnjittered.surface[static_cast<size_t>(y) * gWidth + x] == SurfaceKind::DistantRail) {
                        hasRail = true;
                        for (int ox = -1; ox <= 1; ++ox) {
                            rowMaxRail = (std::max)(rowMaxRail, unpackLuma(row[x + ox]));
                        }
                    }
                }
                if (hasRail) {
                    railPeakSum += rowMaxRail;
                    ++railRowCount;
                    curRowPeaks.push_back(rowMaxRail);
                }
            }
            if (!railPrevRowPeaks.empty() && railPrevRowPeaks.size() == curRowPeaks.size()) {
                for (size_t ri = 0; ri < curRowPeaks.size(); ++ri) {
                    const double d = static_cast<double>(curRowPeaks[ri] - railPrevRowPeaks[ri]);
                    railDeltaSqSum += d * d;
                    ++railDeltaCount;
                }
            }
            railPrevRowPeaks = std::move(curRowPeaks);

            ctx->Unmap(readbackStaging, 0);
        }

        prevCam = camNow;
        prevJ = jit;
        if (t >= kEvalStart - 1) prevScene = std::move(refUnjittered);
        curIdx ^= 1;
    }

    const float meanFloorSmear = (floorPixelCount > 0)
        ? static_cast<float>(floorErrSum / static_cast<double>(floorPixelCount))
        : 0.0f;

    const float railMeanPeak = (railRowCount > 0)
        ? static_cast<float>(railPeakSum / static_cast<double>(railRowCount))
        : 0.0f;
    const float railFlickerRms = (railDeltaCount > 0)
        ? static_cast<float>(std::sqrt(railDeltaSqSum / static_cast<double>(railDeltaCount)))
        : 0.0f;

    std::printf("  [%-14s] disocclMaxGhost=%.4f (n=%llu) | floorMeanSmear=%.4f (n=%llu) | distRail2px peak=%.4f flickerRms=%.4f\n",
        prof.name, worstDisocclGhost, static_cast<unsigned long long>(disocclPixelCount),
        meanFloorSmear, static_cast<unsigned long long>(floorPixelCount),
        railMeanPeak, railFlickerRms);

    bool ok = true;
    if (worstDisocclGhost > 0.12f) {
        std::printf("    -> FAIL: disocclusion ghosting exceeded 0.12 (got %.4f)\n", worstDisocclGhost);
        ok = false;
    }
    if (meanFloorSmear > 0.06f) {
        std::printf("    -> FAIL: hangar floor smearing exceeded 0.06 (got %.4f)\n", meanFloorSmear);
        ok = false;
    }
    if (railRowCount > 0 && railMeanPeak < 0.45f) {
        std::printf("    -> FAIL: distant 2-3px rail visibility too low (peak=%.4f < 0.45)\n", railMeanPeak);
        ok = false;
    }
    if (railDeltaCount > 0 && railFlickerRms > 0.06f) {
        std::printf("    -> FAIL: distant 2-3px rail flickered/jittered (rms=%.4f > 0.06)\n", railFlickerRms);
        ok = false;
    }
    return ok;
}

} // namespace

int main() {
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> ctx;
    const D3D_FEATURE_LEVEL levels[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0 };
    bool usedWarp = false;
    HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0,
        levels, 2, D3D11_SDK_VERSION, &device, nullptr, &ctx);
    if (FAILED(hr)) {
        usedWarp = true;
        hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0,
            levels, 2, D3D11_SDK_VERSION, &device, nullptr, &ctx);
    }
    gFastMode = usedWarp || isFastTestEnv();
    if (gFastMode) {
        gWidth = 1280;
        gHeight = 720;
        gRailHalfW = 0.015f * (3840.0f / static_cast<float>(gWidth));
    }
    if (FAILED(hr) || !device || !ctx) {
        std::printf("Failed to initialize D3D11 device\n");
        return 1;
    }

    edpe::MotionPass motionPass;
    edpe::TaaPass taaPass;
    if (!motionPass.initialize(device.Get(), ctx.Get()) ||
        !taaPass.initialize(device.Get(), ctx.Get())) {
        std::printf("Failed to initialize MotionPass or TaaPass\n");
        return 2;
    }

    auto makeTex = [&](DXGI_FORMAT fmt, UINT bind, D3D11_USAGE usage, UINT cpu, ComPtr<ID3D11Texture2D>& out) {
        D3D11_TEXTURE2D_DESC td{};
        td.Width = gWidth;
        td.Height = gHeight;
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = fmt;
        td.SampleDesc.Count = 1;
        td.Usage = usage;
        td.BindFlags = bind;
        td.CPUAccessFlags = cpu;
        return SUCCEEDED(device->CreateTexture2D(&td, nullptr, &out));
    };

    ComPtr<ID3D11Texture2D> colorTex, depthTex[2], depthStaging, outTex, readbackStaging;
    ComPtr<ID3D11ShaderResourceView> colorSrv, depthSrv[2];
    ComPtr<ID3D11RenderTargetView> outRtv;

    if (!makeTex(DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_SHADER_RESOURCE, D3D11_USAGE_DEFAULT, 0, colorTex) ||
        FAILED(device->CreateShaderResourceView(colorTex.Get(), nullptr, &colorSrv)) ||
        !makeTex(DXGI_FORMAT_R32G8X24_TYPELESS, 0, D3D11_USAGE_STAGING, D3D11_CPU_ACCESS_WRITE, depthStaging) ||
        !makeTex(DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, D3D11_USAGE_DEFAULT, 0, outTex) ||
        FAILED(device->CreateRenderTargetView(outTex.Get(), nullptr, &outRtv)) ||
        !makeTex(DXGI_FORMAT_R8G8B8A8_UNORM, 0, D3D11_USAGE_STAGING, D3D11_CPU_ACCESS_READ, readbackStaging)) {
        return 3;
    }
    for (int i = 0; i < 2; ++i) {
        if (!makeTex(DXGI_FORMAT_R32G8X24_TYPELESS, D3D11_BIND_SHADER_RESOURCE, D3D11_USAGE_DEFAULT, 0, depthTex[i])) {
            return 4;
        }
        D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
        sd.Format = DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
        sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        sd.Texture2D.MipLevels = 1;
        if (FAILED(device->CreateShaderResourceView(depthTex[i].Get(), &sd, &depthSrv[i]))) {
            return 5;
        }
    }

    const MotionProfile profiles[] = {
        // Stationary distant thin-geometry AA stability baseline
        {"Stationary",    0.00f,  0.00f,  0.00f,  0.000f,  0.000f,  0.000f},
        // Individual translations
        {"TranslateX",    0.16f,  0.00f,  0.00f,  0.000f,  0.000f,  0.000f},
        {"TranslateY",    0.00f,  0.12f,  0.00f,  0.000f,  0.000f,  0.000f},
        {"TranslateZ",    0.00f,  0.00f,  0.22f,  0.000f,  0.000f,  0.000f},
        // Individual rotations
        {"RotateYaw",     0.00f,  0.00f,  0.00f,  0.032f,  0.000f,  0.000f},
        {"RotatePitch",   0.00f,  0.00f,  0.00f,  0.000f,  0.025f,  0.000f},
        {"RotateRoll",    0.00f,  0.00f,  0.00f,  0.000f,  0.000f,  0.035f},
        // Simultaneous 6-DOF translation + rotation
        {"Combined6DOF",  0.12f,  0.06f,  0.15f,  0.024f,  0.015f,  0.020f},
        // Fast forward Z flight (20% Z-change/frame at back wall, validates expectedPrevZ disocclusion)
        {"FastFlightZ",   0.00f,  0.00f,  2.00f,  0.000f,  0.000f,  0.000f},
    };

    auto runFarSilhouette150mTest = [&]() -> bool {
        const uint32_t kFw = gFastMode ? 640u : 1280u;
        const uint32_t kFh = gFastMode ? 360u : 720u;
        constexpr float kFarZ = 150.0f;
        constexpr float kSlabHalfW = 12.0f;

        ComPtr<ID3D11Texture2D> fColorTex, fDepthTex[2], fDepthStg, fOutTex, fReadback;
        ComPtr<ID3D11ShaderResourceView> fColorSrv, fDepthSrv[2];
        ComPtr<ID3D11RenderTargetView> fOutRtv;
        auto mk = [&](DXGI_FORMAT fmt, UINT bind, D3D11_USAGE usage, UINT cpu, ComPtr<ID3D11Texture2D>& out) {
            D3D11_TEXTURE2D_DESC td{};
            td.Width = kFw; td.Height = kFh; td.MipLevels = 1; td.ArraySize = 1;
            td.Format = fmt; td.SampleDesc.Count = 1; td.Usage = usage;
            td.BindFlags = bind; td.CPUAccessFlags = cpu;
            return SUCCEEDED(device->CreateTexture2D(&td, nullptr, &out));
        };
        if (!mk(DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_SHADER_RESOURCE, D3D11_USAGE_DEFAULT, 0, fColorTex) ||
            FAILED(device->CreateShaderResourceView(fColorTex.Get(), nullptr, &fColorSrv)) ||
            !mk(DXGI_FORMAT_R32G8X24_TYPELESS, 0, D3D11_USAGE_STAGING, D3D11_CPU_ACCESS_WRITE, fDepthStg) ||
            !mk(DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, D3D11_USAGE_DEFAULT, 0, fOutTex) ||
            FAILED(device->CreateRenderTargetView(fOutTex.Get(), nullptr, &fOutRtv)) ||
            !mk(DXGI_FORMAT_R8G8B8A8_UNORM, 0, D3D11_USAGE_STAGING, D3D11_CPU_ACCESS_READ, fReadback)) {
            return false;
        }
        for (int i = 0; i < 2; ++i) {
            if (!mk(DXGI_FORMAT_R32G8X24_TYPELESS, D3D11_BIND_SHADER_RESOURCE, D3D11_USAGE_DEFAULT, 0, fDepthTex[i])) return false;
            D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
            sd.Format = DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
            sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
            sd.Texture2D.MipLevels = 1;
            if (FAILED(device->CreateShaderResourceView(fDepthTex[i].Get(), &sd, &fDepthSrv[i]))) return false;
        }

        edpe::TaaPass farTaa;
        if (!farTaa.initialize(device.Get(), ctx.Get())) return false;

        constexpr int kFarFrames = 8;
        edpe::CameraProjection prevCam{};
        edpe::ProjectionJitter prevJ{};
        std::vector<uint8_t> prevIsSky;
        float worstFarGhost = 0.0f;
        uint64_t farDisocclCount = 0;
        int cur = 0;

        for (int t = 0; t < kFarFrames; ++t) {
            const float camX = 1.5f * static_cast<float>(t); // ~5.76 px/frame at z = 150m
            const auto camNow = buildCamera(camX, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f);
            const auto jit = edpe::projectionJitter(static_cast<uint64_t>(t), kFw, kFh, 16u);

            std::vector<uint32_t> col(static_cast<size_t>(kFw) * kFh, packRgba(0.04f, 0.05f, 0.07f));
            std::vector<float> dep(static_cast<size_t>(kFw) * kFh, 0.0f);
            std::vector<uint8_t> isSky(static_cast<size_t>(kFw) * kFh, 1u);
            for (uint32_t y = kFh / 4; y < (kFh * 3) / 4; ++y) {
                for (uint32_t x = 0; x < kFw; ++x) {
                    const float ux = (static_cast<float>(x) + 0.5f) - jit.pixelX;
                    const float ndcX = 2.0f * ux / static_cast<float>(kFw) - 1.0f;
                    const float wx = camX + (ndcX / kScaleX) * kFarZ;
                    if (std::fabs(wx) <= kSlabHalfW) {
                        const size_t idx = static_cast<size_t>(y) * kFw + x;
                        col[idx] = packRgba(0.92f, 0.90f, 0.85f);
                        dep[idx] = kDepthB / kFarZ;
                        isSky[idx] = 0u;
                    }
                }
            }

            ctx->UpdateSubresource(fColorTex.Get(), 0, nullptr, col.data(), kFw * sizeof(uint32_t), 0);
            D3D11_MAPPED_SUBRESOURCE dm{};
            if (FAILED(ctx->Map(fDepthStg.Get(), 0, D3D11_MAP_WRITE, 0, &dm))) return false;
            struct D32S32 { float d; uint32_t s; };
            for (uint32_t y = 0; y < kFh; ++y) {
                auto* row = reinterpret_cast<D32S32*>(static_cast<uint8_t*>(dm.pData) + static_cast<size_t>(y) * dm.RowPitch);
                for (uint32_t x = 0; x < kFw; ++x) {
                    row[x].d = dep[static_cast<size_t>(y) * kFw + x];
                    row[x].s = 0u;
                }
            }
            ctx->Unmap(fDepthStg.Get(), 0);
            ctx->CopyResource(fDepthTex[cur].Get(), fDepthStg.Get());

            const bool isReset = (t == 0);
            const auto& camPrev = isReset ? camNow : prevCam;
            ID3D11ShaderResourceView* pDepth = isReset ? nullptr : fDepthSrv[cur ^ 1].Get();
            if (!motionPass.render(fDepthSrv[cur].Get(), camNow, camPrev, kFw, kFh,
                                   jit.pixelX, jit.pixelY,
                                   isReset ? 0.0f : prevJ.pixelX,
                                   isReset ? 0.0f : prevJ.pixelY,
                                   isReset, pDepth, true, false, false,
                                   nullptr, nullptr, nullptr, 0u, true, true, false)) {
                return false;
            }
            if (!farTaa.render(ctx.Get(), fColorSrv.Get(), motionPass.output(), fDepthSrv[cur].Get(),
                               fOutRtv.Get(), fOutTex.Get(), kFw, kFh,
                               jit.pixelX, jit.pixelY, isReset, kFw, kFh,
                               isReset ? 0.0f : prevJ.pixelX,
                               isReset ? 0.0f : prevJ.pixelY,
                               kDepthB, pDepth, DXGI_FORMAT_UNKNOWN,
                               motionPass.reactiveMask(), nullptr, nullptr, false,
                               &camNow, &camPrev)) {
                return false;
            }

            if (t == kFarFrames - 1) {
                ctx->CopyResource(fReadback.Get(), fOutTex.Get());
                D3D11_MAPPED_SUBRESOURCE rm{};
                if (FAILED(ctx->Map(fReadback.Get(), 0, D3D11_MAP_READ, 0, &rm))) return false;
                const float skyLuma = 0.2126f * 0.04f + 0.7152f * 0.05f + 0.0722f * 0.07f;
                for (uint32_t y = kFh / 4 + 4; y < (kFh * 3) / 4 - 4; ++y) {
                    const auto* row = reinterpret_cast<const uint32_t*>(
                        static_cast<const uint8_t*>(rm.pData) + static_cast<size_t>(y) * rm.RowPitch);
                    for (uint32_t x = 4; x < kFw - 4; ++x) {
                        const size_t idx = static_cast<size_t>(y) * kFw + x;
                        if (isSky[idx] && !prevIsSky[idx] &&
                            isSky[idx - 1] && isSky[idx + 1] && isSky[idx - 2] && isSky[idx + 2]) {
                            const float g = std::fabs(unpackLuma(row[x]) - skyLuma);
                            worstFarGhost = std::max(worstFarGhost, g);
                            ++farDisocclCount;
                        }
                    }
                }
                ctx->Unmap(fReadback.Get(), 0);
            }

            prevCam = camNow;
            prevJ = jit;
            prevIsSky = std::move(isSky);
            cur ^= 1;
        }
        farTaa.shutdown();

        std::printf("  [FarSilh150m  ] disocclMaxGhost=%.4f (n=%llu)\n",
            worstFarGhost, static_cast<unsigned long long>(farDisocclCount));
        if (farDisocclCount == 0 || worstFarGhost > 0.12f) {
            std::printf("    -> FAIL: 150m silhouette over sky ghosted (max=%.4f, n=%llu)\n",
                worstFarGhost, static_cast<unsigned long long>(farDisocclCount));
            return false;
        }
        return true;
    };

    auto runSkyStarAndMovingHdrTest = [&]() -> bool {
        constexpr uint32_t kSw = 512;
        constexpr uint32_t kSh = 288;
        struct Rgba32f { float r, g, b, a; };
        auto luma32f = [](const Rgba32f& c) -> float {
            return 0.2126f * c.r + 0.7152f * c.g + 0.0722f * c.b;
        };

        ComPtr<ID3D11Texture2D> sColorTex, sDepthTex[2], sDepthStg, sOutTex, sReadback;
        ComPtr<ID3D11ShaderResourceView> sColorSrv, sDepthSrv[2];
        ComPtr<ID3D11RenderTargetView> sOutRtv;
        auto mk = [&](DXGI_FORMAT fmt, UINT bind, D3D11_USAGE usage, UINT cpu, ComPtr<ID3D11Texture2D>& out) {
            D3D11_TEXTURE2D_DESC td{};
            td.Width = kSw; td.Height = kSh; td.MipLevels = 1; td.ArraySize = 1;
            td.Format = fmt; td.SampleDesc.Count = 1; td.Usage = usage;
            td.BindFlags = bind; td.CPUAccessFlags = cpu;
            return SUCCEEDED(device->CreateTexture2D(&td, nullptr, &out));
        };
        if (!mk(DXGI_FORMAT_R32G32B32A32_FLOAT, D3D11_BIND_SHADER_RESOURCE, D3D11_USAGE_DEFAULT, 0, sColorTex) ||
            FAILED(device->CreateShaderResourceView(sColorTex.Get(), nullptr, &sColorSrv)) ||
            !mk(DXGI_FORMAT_R32G8X24_TYPELESS, 0, D3D11_USAGE_STAGING, D3D11_CPU_ACCESS_WRITE, sDepthStg) ||
            !mk(DXGI_FORMAT_R32G32B32A32_FLOAT, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, D3D11_USAGE_DEFAULT, 0, sOutTex) ||
            FAILED(device->CreateRenderTargetView(sOutTex.Get(), nullptr, &sOutRtv)) ||
            !mk(DXGI_FORMAT_R32G32B32A32_FLOAT, 0, D3D11_USAGE_STAGING, D3D11_CPU_ACCESS_READ, sReadback)) {
            return false;
        }
        for (int i = 0; i < 2; ++i) {
            if (!mk(DXGI_FORMAT_R32G8X24_TYPELESS, D3D11_BIND_SHADER_RESOURCE, D3D11_USAGE_DEFAULT, 0, sDepthTex[i])) return false;
            D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
            sd.Format = DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
            sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
            sd.Texture2D.MipLevels = 1;
            if (FAILED(device->CreateShaderResourceView(sDepthTex[i].Get(), &sd, &sDepthSrv[i]))) return false;
        }

        auto uploadDepth = [&](const std::vector<float>& dep, int slot) -> bool {
            D3D11_MAPPED_SUBRESOURCE dm{};
            if (FAILED(ctx->Map(sDepthStg.Get(), 0, D3D11_MAP_WRITE, 0, &dm))) return false;
            struct D32S32 { float d; uint32_t s; };
            for (uint32_t y = 0; y < kSh; ++y) {
                auto* row = reinterpret_cast<D32S32*>(static_cast<uint8_t*>(dm.pData) + static_cast<size_t>(y) * dm.RowPitch);
                for (uint32_t x = 0; x < kSw; ++x) {
                    row[x].d = dep[static_cast<size_t>(y) * kSw + x];
                    row[x].s = 0u;
                }
            }
            ctx->Unmap(sDepthStg.Get(), 0);
            ctx->CopyResource(sDepthTex[slot].Get(), sDepthStg.Get());
            return true;
        };

        edpe::TaaPass hdrTaa;
        if (!hdrTaa.initialize(device.Get(), ctx.Get())) return false;

        // (a) Isolated 1px HDR stars on dark sky during slow yaw (~0.41 px/frame)
        struct StarDir { float x, y, z; };
        std::vector<StarDir> stars;
        const float starNdcX[3] = { -0.45f, 0.0f, 0.45f };
        const float starNdcY[3] = { -0.40f, 0.0f, 0.40f };
        for (float sy : starNdcY) {
            for (float sx : starNdcX) {
                const float vx = sx / kScaleX;
                const float vy = sy / kScaleY;
                const float vz = 1.0f;
                const float invLen = 1.0f / std::sqrt(vx * vx + vy * vy + vz * vz);
                stars.push_back({ vx * invLen, vy * invLen, vz * invLen });
            }
        }

        constexpr int kStarFrames = 12;
        constexpr float kSlowYawStep = 0.0018f; // ~0.41 px/frame at center (< 0.75 px threshold)
        edpe::CameraProjection prevCam{};
        edpe::ProjectionJitter prevJ{};
        float minStarPeakY = 1e9f;
        bool starAllFinite = true;
        int cur = 0;

        for (int t = 0; t < kStarFrames; ++t) {
            const auto camNow = buildCamera(0.0f, 0.0f, 0.0f, kSlowYawStep * static_cast<float>(t), 0.0f, 0.0f);
            const auto jit = edpe::projectionJitter(static_cast<uint64_t>(t), kSw, kSh, 16u);

            std::vector<Rgba32f> col(static_cast<size_t>(kSw) * kSh, { 0.010f, 0.012f, 0.018f, 1.0f });
            std::vector<float> dep(static_cast<size_t>(kSw) * kSh, 0.0f);

            std::vector<std::pair<int, int>> unjitteredStarPx;
            for (const auto& s : stars) {
                const float vx = camNow.worldFromView[0] * s.x + camNow.worldFromView[4] * s.y + camNow.worldFromView[8]  * s.z;
                const float vy = camNow.worldFromView[1] * s.x + camNow.worldFromView[5] * s.y + camNow.worldFromView[9]  * s.z;
                const float vz = camNow.worldFromView[2] * s.x + camNow.worldFromView[6] * s.y + camNow.worldFromView[10] * s.z;
                if (vz <= 1e-4f) continue;
                const float ndcX = kScaleX * (vx / vz);
                const float ndcY = kScaleY * (vy / vz);
                const float ux = (ndcX * 0.5f + 0.5f) * static_cast<float>(kSw);
                const float uy = (0.5f - ndcY * 0.5f) * static_cast<float>(kSh);
                const int jx = static_cast<int>(std::floor(ux + jit.pixelX));
                const int jy = static_cast<int>(std::floor(uy + jit.pixelY));
                if (jx >= 2 && jx < static_cast<int>(kSw) - 2 && jy >= 2 && jy < static_cast<int>(kSh) - 2) {
                    col[static_cast<size_t>(jy) * kSw + static_cast<size_t>(jx)] = { 8.0f, 8.0f, 8.0f, 1.0f };
                    unjitteredStarPx.push_back({ static_cast<int>(std::floor(ux)), static_cast<int>(std::floor(uy)) });
                }
            }

            ctx->UpdateSubresource(sColorTex.Get(), 0, nullptr, col.data(), kSw * sizeof(Rgba32f), 0);
            if (!uploadDepth(dep, cur)) return false;

            const bool isReset = (t == 0);
            const auto& camPrev = isReset ? camNow : prevCam;
            ID3D11ShaderResourceView* pDepth = isReset ? nullptr : sDepthSrv[cur ^ 1].Get();
            if (!motionPass.render(sDepthSrv[cur].Get(), camNow, camPrev, kSw, kSh,
                                   jit.pixelX, jit.pixelY,
                                   isReset ? 0.0f : prevJ.pixelX,
                                   isReset ? 0.0f : prevJ.pixelY,
                                   isReset, pDepth, true, false, /*enableClassOutput=*/true,
                                   nullptr, nullptr, nullptr, 0u, true, /*enableReactiveOutput=*/true, false)) {
                return false;
            }
            if (!hdrTaa.render(ctx.Get(), sColorSrv.Get(), motionPass.output(), sDepthSrv[cur].Get(),
                               sOutRtv.Get(), sOutTex.Get(), kSw, kSh,
                               jit.pixelX, jit.pixelY, isReset, kSw, kSh,
                               isReset ? 0.0f : prevJ.pixelX,
                               isReset ? 0.0f : prevJ.pixelY,
                               kDepthB, pDepth, DXGI_FORMAT_UNKNOWN,
                               motionPass.reactiveMask(), motionPass.pixelClass(), nullptr, /*colorIsHdr=*/true,
                               &camNow, &camPrev, /*callerRestoresState=*/false)) {
                return false;
            }

            if (t >= 4) {
                ctx->CopyResource(sReadback.Get(), sOutTex.Get());
                D3D11_MAPPED_SUBRESOURCE rm{};
                if (FAILED(ctx->Map(sReadback.Get(), 0, D3D11_MAP_READ, 0, &rm))) return false;
                for (const auto& sp : unjitteredStarPx) {
                    float peakY = 0.0f;
                    for (int dy = -1; dy <= 1; ++dy) {
                        const auto* row = reinterpret_cast<const Rgba32f*>(
                            static_cast<const uint8_t*>(rm.pData) + static_cast<size_t>(sp.second + dy) * rm.RowPitch);
                        for (int dx = -1; dx <= 1; ++dx) {
                            const Rgba32f& px = row[sp.first + dx];
                            if (!std::isfinite(px.r) || !std::isfinite(px.g) || !std::isfinite(px.b) ||
                                px.r < 0.0f || px.g < 0.0f || px.b < 0.0f) {
                                starAllFinite = false;
                            }
                            peakY = std::max(peakY, luma32f(px));
                        }
                    }
                    minStarPeakY = std::min(minStarPeakY, peakY);
                }
                ctx->Unmap(sReadback.Get(), 0);
            }

            prevCam = camNow;
            prevJ = jit;
            cur ^= 1;
        }

        // (b) Moving bright HDR objects (Y > 5.0) over dark background:
        // upper half = depth-written HDR emitter (z=12m over z=24m wall),
        // lower half = un-depth-written sky HDR bolt (z=0 over dark sky).
        // Both must leave zero bright trails after vacating pixels.
        hdrTaa.resetHistory();
        constexpr int kHdrFrames = 10;
        constexpr int kBoltSize = 6;
        constexpr int kBoltStepX = 8;
        const auto staticCam = buildCamera(0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f);
        float maxGeoTrailY = 0.0f;
        float maxSkyTrailY = 0.0f;
        bool hdrAllFinite = true;

        for (int t = 0; t < kHdrFrames; ++t) {
            const auto jit = edpe::projectionJitter(static_cast<uint64_t>(t), kSw, kSh, 16u);
            std::vector<Rgba32f> col(static_cast<size_t>(kSw) * kSh, { 0.015f, 0.015f, 0.020f, 1.0f });
            std::vector<float> dep(static_cast<size_t>(kSw) * kSh, 0.0f);

            // Upper half: dark wall at z = 24m; lower half: dark sky (z = 0)
            for (uint32_t y = 0; y < kSh / 2; ++y) {
                for (uint32_t x = 0; x < kSw; ++x) {
                    dep[static_cast<size_t>(y) * kSw + x] = kDepthB / 24.0f;
                }
            }

            const int boltX = 80 + t * kBoltStepX;
            const int geoBoltY = static_cast<int>(kSh / 4);
            const int skyBoltY = static_cast<int>((kSh * 3) / 4);
            const Rgba32f hdrEmitter{ 10.0f, 9.0f, 8.0f, 1.0f }; // Y ~= 9.14 (> 5.0)
            for (int dy = 0; dy < kBoltSize; ++dy) {
                for (int dx = 0; dx < kBoltSize; ++dx) {
                    const size_t gIdx = static_cast<size_t>(geoBoltY + dy) * kSw + static_cast<size_t>(boltX + dx);
                    col[gIdx] = hdrEmitter;
                    dep[gIdx] = kDepthB / 12.0f;
                    const size_t sIdx = static_cast<size_t>(skyBoltY + dy) * kSw + static_cast<size_t>(boltX + dx);
                    col[sIdx] = hdrEmitter;
                }
            }

            ctx->UpdateSubresource(sColorTex.Get(), 0, nullptr, col.data(), kSw * sizeof(Rgba32f), 0);
            if (!uploadDepth(dep, cur)) return false;

            const bool isReset = (t == 0);
            ID3D11ShaderResourceView* pDepth = isReset ? nullptr : sDepthSrv[cur ^ 1].Get();
            if (!motionPass.render(sDepthSrv[cur].Get(), staticCam, staticCam, kSw, kSh,
                                   jit.pixelX, jit.pixelY,
                                   isReset ? 0.0f : prevJ.pixelX,
                                   isReset ? 0.0f : prevJ.pixelY,
                                   isReset, pDepth, true, false, /*enableClassOutput=*/true,
                                   nullptr, nullptr, nullptr, 0u, true, /*enableReactiveOutput=*/true, false)) {
                return false;
            }
            if (!hdrTaa.render(ctx.Get(), sColorSrv.Get(), motionPass.output(), sDepthSrv[cur].Get(),
                               sOutRtv.Get(), sOutTex.Get(), kSw, kSh,
                               jit.pixelX, jit.pixelY, isReset, kSw, kSh,
                               isReset ? 0.0f : prevJ.pixelX,
                               isReset ? 0.0f : prevJ.pixelY,
                               kDepthB, pDepth, DXGI_FORMAT_UNKNOWN,
                               motionPass.reactiveMask(), motionPass.pixelClass(), nullptr, /*colorIsHdr=*/true,
                               &staticCam, &staticCam, /*callerRestoresState=*/false)) {
                return false;
            }

            if (t == kHdrFrames - 1) {
                ctx->CopyResource(sReadback.Get(), sOutTex.Get());
                D3D11_MAPPED_SUBRESOURCE rm{};
                if (FAILED(ctx->Map(sReadback.Get(), 0, D3D11_MAP_READ, 0, &rm))) return false;
                // Sample vacated footprint from frame t-1 (2 px away from current bolt edge)
                const int prevBoltX = boltX - kBoltStepX;
                for (int dy = 1; dy < kBoltSize - 1; ++dy) {
                    const auto* geoRow = reinterpret_cast<const Rgba32f*>(
                        static_cast<const uint8_t*>(rm.pData) + static_cast<size_t>(geoBoltY + dy) * rm.RowPitch);
                    const auto* skyRow = reinterpret_cast<const Rgba32f*>(
                        static_cast<const uint8_t*>(rm.pData) + static_cast<size_t>(skyBoltY + dy) * rm.RowPitch);
                    for (int dx = 0; dx < kBoltSize - 2; ++dx) {
                        const Rgba32f& gp = geoRow[prevBoltX + dx];
                        const Rgba32f& sp = skyRow[prevBoltX + dx];
                        if (!std::isfinite(gp.r) || !std::isfinite(gp.g) || !std::isfinite(gp.b) ||
                            !std::isfinite(sp.r) || !std::isfinite(sp.g) || !std::isfinite(sp.b) ||
                            gp.r < 0.0f || gp.g < 0.0f || gp.b < 0.0f ||
                            sp.r < 0.0f || sp.g < 0.0f || sp.b < 0.0f) {
                            hdrAllFinite = false;
                        }
                        maxGeoTrailY = std::max(maxGeoTrailY, luma32f(gp));
                        maxSkyTrailY = std::max(maxSkyTrailY, luma32f(sp));
                    }
                }
                ctx->Unmap(sReadback.Get(), 0);
            }

            prevJ = jit;
            cur ^= 1;
        }

        hdrTaa.shutdown();

        std::printf("  [SkyStars+HDR ] minStarPeakY=%.3f maxGeoTrailY=%.4f maxSkyTrailY=%.4f finite=%d/%d\n",
            minStarPeakY, maxGeoTrailY, maxSkyTrailY, starAllFinite ? 1 : 0, hdrAllFinite ? 1 : 0);

        bool ok = true;
        if (!starAllFinite || minStarPeakY < 1.50f) {
            std::printf("    -> FAIL: isolated 1px HDR sky stars faded or non-finite (minPeakY=%.3f)\n", minStarPeakY);
            ok = false;
        }
        if (!hdrAllFinite || maxGeoTrailY > 0.15f || maxSkyTrailY > 0.15f) {
            std::printf("    -> FAIL: moving HDR object left ghosting trail (geo=%.4f sky=%.4f)\n",
                maxGeoTrailY, maxSkyTrailY);
            ok = false;
        }
        return ok;
    };

    auto runFormatAndNanHygieneTest = [&]() -> bool {
        constexpr uint32_t kTw = 128;
        constexpr uint32_t kTh = 128;
        struct Rgba32f { float r, g, b, a; };

        auto packUFloat = [](float v, uint32_t mantBits) -> uint32_t {
            if (std::isnan(v)) return (31u << mantBits) | 1u;
            if (v <= 0.0f) return 0u;
            if (std::isinf(v)) return (31u << mantBits);
            uint32_t u = 0;
            std::memcpy(&u, &v, sizeof(u));
            const int exp32 = static_cast<int>((u >> 23) & 0xFFu) - 127;
            const uint32_t mant32 = u & 0x7FFFFFu;
            const int exp5 = exp32 + 15;
            if (exp5 <= 0) return 0u;
            if (exp5 >= 31) return (30u << mantBits) | ((1u << mantBits) - 1u);
            const uint32_t mant = mant32 >> (23u - mantBits);
            return (static_cast<uint32_t>(exp5) << mantBits) | mant;
        };
        auto packR11G11B10 = [&](float r, float g, float b) -> uint32_t {
            return packUFloat(r, 6u) | (packUFloat(g, 6u) << 11u) | (packUFloat(b, 5u) << 22u);
        };
        auto unpackUFloat = [](uint32_t bits, uint32_t mantBits) -> float {
            const uint32_t exp = (bits >> mantBits) & 0x1Fu;
            const uint32_t mant = bits & ((1u << mantBits) - 1u);
            if (exp == 31u) {
                return (mant == 0u) ? std::numeric_limits<float>::infinity()
                                    : std::numeric_limits<float>::quiet_NaN();
            }
            if (exp == 0u) {
                return (mant == 0u) ? 0.0f : std::ldexp(static_cast<float>(mant), -14 - static_cast<int>(mantBits));
            }
            return std::ldexp(1.0f + static_cast<float>(mant) / static_cast<float>(1u << mantBits),
                              static_cast<int>(exp) - 15);
        };

        auto mk = [&](DXGI_FORMAT fmt, UINT bind, D3D11_USAGE usage, UINT cpu, ComPtr<ID3D11Texture2D>& out) {
            D3D11_TEXTURE2D_DESC td{};
            td.Width = kTw; td.Height = kTh; td.MipLevels = 1; td.ArraySize = 1;
            td.Format = fmt; td.SampleDesc.Count = 1; td.Usage = usage;
            td.BindFlags = bind; td.CPUAccessFlags = cpu;
            return SUCCEEDED(device->CreateTexture2D(&td, nullptr, &out));
        };

        ComPtr<ID3D11Texture2D> r11InTex, r11OutTex, r11Readback, rgba8OutTex, rgba8Readback;
        ComPtr<ID3D11Texture2D> f32InTex, f32OutTex, f32Readback;
        ComPtr<ID3D11ShaderResourceView> r11InSrv, f32InSrv;
        ComPtr<ID3D11RenderTargetView> r11OutRtv, rgba8OutRtv, f32OutRtv;
        if (!mk(DXGI_FORMAT_R11G11B10_FLOAT, D3D11_BIND_SHADER_RESOURCE, D3D11_USAGE_DEFAULT, 0, r11InTex) ||
            FAILED(device->CreateShaderResourceView(r11InTex.Get(), nullptr, &r11InSrv)) ||
            !mk(DXGI_FORMAT_R11G11B10_FLOAT, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, D3D11_USAGE_DEFAULT, 0, r11OutTex) ||
            FAILED(device->CreateRenderTargetView(r11OutTex.Get(), nullptr, &r11OutRtv)) ||
            !mk(DXGI_FORMAT_R11G11B10_FLOAT, 0, D3D11_USAGE_STAGING, D3D11_CPU_ACCESS_READ, r11Readback) ||
            !mk(DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, D3D11_USAGE_DEFAULT, 0, rgba8OutTex) ||
            FAILED(device->CreateRenderTargetView(rgba8OutTex.Get(), nullptr, &rgba8OutRtv)) ||
            !mk(DXGI_FORMAT_R8G8B8A8_UNORM, 0, D3D11_USAGE_STAGING, D3D11_CPU_ACCESS_READ, rgba8Readback) ||
            !mk(DXGI_FORMAT_R32G32B32A32_FLOAT, D3D11_BIND_SHADER_RESOURCE, D3D11_USAGE_DEFAULT, 0, f32InTex) ||
            FAILED(device->CreateShaderResourceView(f32InTex.Get(), nullptr, &f32InSrv)) ||
            !mk(DXGI_FORMAT_R32G32B32A32_FLOAT, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, D3D11_USAGE_DEFAULT, 0, f32OutTex) ||
            FAILED(device->CreateRenderTargetView(f32OutTex.Get(), nullptr, &f32OutRtv)) ||
            !mk(DXGI_FORMAT_R32G32B32A32_FLOAT, 0, D3D11_USAGE_STAGING, D3D11_CPU_ACCESS_READ, f32Readback)) {
            return false;
        }

        const float kNan = std::numeric_limits<float>::quiet_NaN();
        const float kInf = std::numeric_limits<float>::infinity();

        // Populate R11G11B10_FLOAT input with normal contrast pattern + 65000.0 + NaN + Inf
        std::vector<uint32_t> r11Pixels(static_cast<size_t>(kTw) * kTh, packR11G11B10(0.35f, 0.40f, 0.45f));
        for (uint32_t y = 0; y < kTh; ++y) {
            for (uint32_t x = 0; x < kTw; ++x) {
                if (((x / 8u) + (y / 8u)) % 2u == 0u) {
                    r11Pixels[static_cast<size_t>(y) * kTw + x] = packR11G11B10(0.65f, 0.55f, 0.45f);
                }
            }
        }
        r11Pixels[static_cast<size_t>(32) * kTw + 32] = packR11G11B10(65000.0f, 65000.0f, 64500.0f);
        r11Pixels[static_cast<size_t>(32) * kTw + 48] = packR11G11B10(kNan, 0.5f, 0.5f);
        r11Pixels[static_cast<size_t>(48) * kTw + 32] = packR11G11B10(kNan, kNan, kNan);
        r11Pixels[static_cast<size_t>(48) * kTw + 48] = packR11G11B10(kInf, 0.25f, 0.25f);
        ctx->UpdateSubresource(r11InTex.Get(), 0, nullptr, r11Pixels.data(), kTw * sizeof(uint32_t), 0);

        // Populate R32G32B32A32_FLOAT input with normal contrast + 65000.0 + negatives (-1.0) + NaN + Inf
        std::vector<Rgba32f> f32Pixels(static_cast<size_t>(kTw) * kTh, { 0.35f, 0.40f, 0.45f, 1.0f });
        for (uint32_t y = 0; y < kTh; ++y) {
            for (uint32_t x = 0; x < kTw; ++x) {
                if (((x / 8u) + (y / 8u)) % 2u == 0u) {
                    f32Pixels[static_cast<size_t>(y) * kTw + x] = { 0.65f, 0.55f, 0.45f, 1.0f };
                }
            }
        }
        f32Pixels[static_cast<size_t>(32) * kTw + 32] = { 65000.0f, 65000.0f, 64500.0f, 1.0f };
        f32Pixels[static_cast<size_t>(32) * kTw + 48] = { -1.0f, -5.0f, -0.5f, 1.0f };
        f32Pixels[static_cast<size_t>(48) * kTw + 32] = { kNan, kNan, kNan, 1.0f };
        f32Pixels[static_cast<size_t>(48) * kTw + 48] = { kNan, 0.5f, kInf, 1.0f };
        ctx->UpdateSubresource(f32InTex.Get(), 0, nullptr, f32Pixels.data(), kTw * sizeof(Rgba32f), 0);

        edpe::TaaPass fmtTaa;
        if (!fmtTaa.initialize(device.Get(), ctx.Get())) return false;
        edpe::TaaSettings rcasSettings{};
        rcasSettings.rcasSharpness = 0.35f;

        // 1) R11G11B10_FLOAT -> R8G8B8A8_UNORM (cross-format blit + inline Post-RCAS)
        for (int t = 0; t < 4; ++t) {
            if (!fmtTaa.render(ctx.Get(), r11InSrv.Get(), nullptr, nullptr,
                               rgba8OutRtv.Get(), rgba8OutTex.Get(), kTw, kTh,
                               0.0f, 0.0f, t == 0, kTw, kTh, 0.0f, 0.0f, kDepthB, nullptr,
                               DXGI_FORMAT_UNKNOWN, nullptr, nullptr, &rcasSettings, true,
                               nullptr, nullptr, /*callerRestoresState=*/false)) {
                fmtTaa.shutdown();
                return false;
            }
        }
        ctx->CopyResource(rgba8Readback.Get(), rgba8OutTex.Get());
        D3D11_MAPPED_SUBRESOURCE rm8{};
        if (FAILED(ctx->Map(rgba8Readback.Get(), 0, D3D11_MAP_READ, 0, &rm8))) {
            fmtTaa.shutdown();
            return false;
        }
        const auto* row8 = reinterpret_cast<const uint32_t*>(
            static_cast<const uint8_t*>(rm8.pData) + static_cast<size_t>(80) * rm8.RowPitch);
        const float normalRgba8Luma = unpackLuma(row8[80]);
        ctx->Unmap(rgba8Readback.Get(), 0);

        // 2) R11G11B10_FLOAT -> R11G11B10_FLOAT (cross-format wrt internal R16G16B16A16_FLOAT history)
        fmtTaa.resetHistory();
        for (int t = 0; t < 4; ++t) {
            if (!fmtTaa.render(ctx.Get(), r11InSrv.Get(), nullptr, nullptr,
                               r11OutRtv.Get(), r11OutTex.Get(), kTw, kTh,
                               0.0f, 0.0f, t == 0, kTw, kTh, 0.0f, 0.0f, kDepthB, nullptr,
                               DXGI_FORMAT_UNKNOWN, nullptr, nullptr, &rcasSettings, true,
                               nullptr, nullptr, /*callerRestoresState=*/false)) {
                fmtTaa.shutdown();
                return false;
            }
        }
        ctx->CopyResource(r11Readback.Get(), r11OutTex.Get());
        D3D11_MAPPED_SUBRESOURCE rm11{};
        if (FAILED(ctx->Map(r11Readback.Get(), 0, D3D11_MAP_READ, 0, &rm11))) {
            fmtTaa.shutdown();
            return false;
        }
        uint32_t r11BadCount = 0;
        float r11NormalR = 0.0f;
        for (uint32_t y = 0; y < kTh; ++y) {
            const auto* row = reinterpret_cast<const uint32_t*>(
                static_cast<const uint8_t*>(rm11.pData) + static_cast<size_t>(y) * rm11.RowPitch);
            for (uint32_t x = 0; x < kTw; ++x) {
                const uint32_t p = row[x];
                const float r = unpackUFloat(p & 0x7FFu, 6u);
                const float g = unpackUFloat((p >> 11u) & 0x7FFu, 6u);
                const float b = unpackUFloat((p >> 22u) & 0x3FFu, 5u);
                if (!std::isfinite(r) || !std::isfinite(g) || !std::isfinite(b) ||
                    r < 0.0f || g < 0.0f || b < 0.0f) {
                    ++r11BadCount;
                }
                if (x == 80 && y == 80) r11NormalR = r;
            }
        }
        ctx->Unmap(r11Readback.Get(), 0);

        // 3) Extreme HDR (65000, -1, NaN, Inf) in R32G32B32A32_FLOAT -> inline Post-RCAS + zero-copy cs_taa_post_rcas
        fmtTaa.resetHistory();
        for (int t = 0; t < 4; ++t) {
            if (!fmtTaa.render(ctx.Get(), f32InSrv.Get(), nullptr, nullptr,
                               f32OutRtv.Get(), f32OutTex.Get(), kTw, kTh,
                               0.0f, 0.0f, t == 0, kTw, kTh, 0.0f, 0.0f, kDepthB, nullptr,
                               DXGI_FORMAT_UNKNOWN, nullptr, nullptr, &rcasSettings, true,
                               nullptr, nullptr, /*callerRestoresState=*/false)) {
                fmtTaa.shutdown();
                return false;
            }
        }
        ctx->CopyResource(f32Readback.Get(), f32OutTex.Get());
        D3D11_MAPPED_SUBRESOURCE rm32{};
        if (FAILED(ctx->Map(f32Readback.Get(), 0, D3D11_MAP_READ, 0, &rm32))) {
            fmtTaa.shutdown();
            return false;
        }
        uint32_t f32BadCount = 0;
        float f32NormalR = 0.0f;
        for (uint32_t y = 0; y < kTh; ++y) {
            const auto* row = reinterpret_cast<const Rgba32f*>(
                static_cast<const uint8_t*>(rm32.pData) + static_cast<size_t>(y) * rm32.RowPitch);
            for (uint32_t x = 0; x < kTw; ++x) {
                const Rgba32f& px = row[x];
                if (!std::isfinite(px.r) || !std::isfinite(px.g) || !std::isfinite(px.b) ||
                    px.r < 0.0f || px.g < 0.0f || px.b < 0.0f) {
                    ++f32BadCount;
                }
                if (x == 80 && y == 80) f32NormalR = px.r;
            }
        }
        ctx->Unmap(f32Readback.Get(), 0);

        // Zero-copy Post-RCAS separation check: postTex_ must be distinct from historyTexture_
        const bool zeroCopyOk = fmtTaa.render(ctx.Get(), f32InSrv.Get(), nullptr, nullptr,
            nullptr, nullptr, kTw, kTh, 0.0f, 0.0f, false, kTw, kTh, 0.0f, 0.0f, kDepthB, nullptr,
            DXGI_FORMAT_UNKNOWN, nullptr, nullptr, &rcasSettings, true,
            nullptr, nullptr, /*callerRestoresState=*/false);
        const bool postSeparated = zeroCopyOk &&
            fmtTaa.latestDisplayTexture() != nullptr &&
            fmtTaa.latestOutputTexture() != nullptr &&
            (fmtTaa.latestDisplayTexture() != fmtTaa.latestOutputTexture());
        fmtTaa.shutdown();

        std::printf("  [Fmt+NaNHygiene] rgba8L=%.3f r11Bad=%u r11R=%.3f f32Bad=%u f32R=%.3f postSep=%d\n",
            normalRgba8Luma, r11BadCount, r11NormalR, f32BadCount, f32NormalR, postSeparated ? 1 : 0);

        bool ok = true;
        if (normalRgba8Luma < 0.25f || normalRgba8Luma > 0.75f) {
            std::printf("    -> FAIL: R11G11B10->RGBA8 output out of expected range (%.3f)\n", normalRgba8Luma);
            ok = false;
        }
        if (r11BadCount != 0 || r11NormalR < 0.25f || r11NormalR > 0.75f) {
            std::printf("    -> FAIL: R11G11B10->R11G11B10 hygiene failed (bad=%u normalR=%.3f)\n", r11BadCount, r11NormalR);
            ok = false;
        }
        if (f32BadCount != 0 || f32NormalR < 0.25f || f32NormalR > 0.75f || !postSeparated) {
            std::printf("    -> FAIL: extreme HDR/NaN hygiene or Post-RCAS separation failed (bad=%u normalR=%.3f postSep=%d)\n",
                f32BadCount, f32NormalR, postSeparated ? 1 : 0);
            ok = false;
        }
        return ok;
    };

    std::printf("[TAA_Motion_Ghosting_And_Smearing_Suite %ux%u%s]\n", gWidth, gHeight, gFastMode ? " fast" : "");
    ID3D11Texture2D* dTexRaw[2] = { depthTex[0].Get(), depthTex[1].Get() };
    ID3D11ShaderResourceView* dSrvRaw[2] = { depthSrv[0].Get(), depthSrv[1].Get() };

    bool allOk = true;
    for (const auto& prof : profiles) {
        allOk &= runMotionProfile(device.Get(), ctx.Get(), motionPass, taaPass,
            colorTex.Get(), colorSrv.Get(), dTexRaw, dSrvRaw, depthStaging.Get(),
            outTex.Get(), outRtv.Get(), readbackStaging.Get(), prof);
    }
    allOk &= runFarSilhouette150mTest();
    allOk &= runSkyStarAndMovingHdrTest();
    allOk &= runFormatAndNanHygieneTest();

    auto runBasicTaaInlineMvParityTest = [&]() -> bool {
        constexpr uint32_t kPw = 128u;
        constexpr uint32_t kPh = 96u;

        edpe::TaaPass refTaa, inlTaa;
        if (!refTaa.initialize(device.Get(), ctx.Get(), /*basicOnly=*/true) ||
            !inlTaa.initialize(device.Get(), ctx.Get(), /*basicOnly=*/true)) {
            std::printf("  [InlineMvParity] FAIL: TaaPass::initialize failed\n");
            return false;
        }
        if (!inlTaa.supportsInlineBasicMotion()) {
            std::printf("  [InlineMvParity] FAIL: inline basic motion shader not initialized\n");
            refTaa.shutdown();
            inlTaa.shutdown();
            return false;
        }

        // Depth texture (R32G8X24_TYPELESS) with stencil support
        D3D11_TEXTURE2D_DESC dd{};
        dd.Width = kPw;
        dd.Height = kPh;
        dd.MipLevels = dd.ArraySize = 1;
        dd.Format = DXGI_FORMAT_R32G8X24_TYPELESS;
        dd.SampleDesc.Count = 1;
        dd.Usage = D3D11_USAGE_DEFAULT;
        dd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        D3D11_SHADER_RESOURCE_VIEW_DESC dsrv{};
        dsrv.Format = DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
        dsrv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        dsrv.Texture2D.MipLevels = 1;
        ComPtr<ID3D11Texture2D> pDepthTex;
        ComPtr<ID3D11ShaderResourceView> pDepthSrv;
        if (FAILED(device->CreateTexture2D(&dd, nullptr, &pDepthTex)) ||
            FAILED(device->CreateShaderResourceView(pDepthTex.Get(), &dsrv, &pDepthSrv))) {
            refTaa.shutdown();
            inlTaa.shutdown();
            return false;
        }

        auto makeColorPair = [&](DXGI_FORMAT fmt,
                                 ComPtr<ID3D11Texture2D>& inTex,
                                 ComPtr<ID3D11ShaderResourceView>& inSrv,
                                 ComPtr<ID3D11Texture2D>& outRef,
                                 ComPtr<ID3D11RenderTargetView>& rtvRef,
                                 ComPtr<ID3D11Texture2D>& outInl,
                                 ComPtr<ID3D11RenderTargetView>& rtvInl,
                                 ComPtr<ID3D11Texture2D>& stRef,
                                 ComPtr<ID3D11Texture2D>& stInl) -> bool {
            D3D11_TEXTURE2D_DESC td{};
            td.Width = kPw;
            td.Height = kPh;
            td.MipLevels = td.ArraySize = 1;
            td.Format = fmt;
            td.SampleDesc.Count = 1;
            td.Usage = D3D11_USAGE_DEFAULT;
            td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
            D3D11_TEXTURE2D_DESC sd = td;
            sd.Usage = D3D11_USAGE_STAGING;
            sd.BindFlags = 0;
            sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            return SUCCEEDED(device->CreateTexture2D(&td, nullptr, &inTex)) &&
                   SUCCEEDED(device->CreateShaderResourceView(inTex.Get(), nullptr, &inSrv)) &&
                   SUCCEEDED(device->CreateTexture2D(&td, nullptr, &outRef)) &&
                   SUCCEEDED(device->CreateRenderTargetView(outRef.Get(), nullptr, &rtvRef)) &&
                   SUCCEEDED(device->CreateTexture2D(&td, nullptr, &outInl)) &&
                   SUCCEEDED(device->CreateRenderTargetView(outInl.Get(), nullptr, &rtvInl)) &&
                   SUCCEEDED(device->CreateTexture2D(&sd, nullptr, &stRef)) &&
                   SUCCEEDED(device->CreateTexture2D(&sd, nullptr, &stInl));
        };

        ComPtr<ID3D11Texture2D> fIn, fOutRef, fOutInl, fStRef, fStInl;
        ComPtr<ID3D11ShaderResourceView> fInSrv;
        ComPtr<ID3D11RenderTargetView> fRtvRef, fRtvInl;
        ComPtr<ID3D11Texture2D> uIn, uOutRef, uOutInl, uStRef, uStInl;
        ComPtr<ID3D11ShaderResourceView> uInSrv;
        ComPtr<ID3D11RenderTargetView> uRtvRef, uRtvInl;
        if (!makeColorPair(DXGI_FORMAT_R16G16B16A16_FLOAT, fIn, fInSrv, fOutRef, fRtvRef, fOutInl, fRtvInl, fStRef, fStInl) ||
            !makeColorPair(DXGI_FORMAT_R8G8B8A8_UNORM, uIn, uInSrv, uOutRef, uRtvRef, uOutInl, uRtvInl, uStRef, uStInl)) {
            refTaa.shutdown();
            inlTaa.shutdown();
            return false;
        }

        // Fill textured pattern (high-frequency checkerboard + gradient so any MV mismatch stands out)
        struct Half4 { uint16_t r, g, b, a; };
        auto f2h = [](float v) -> uint16_t {
            uint32_t x = 0;
            std::memcpy(&x, &v, 4);
            const uint32_t sign = (x >> 16) & 0x8000u;
            const int32_t exp = static_cast<int32_t>((x >> 23) & 0xFFu) - 127 + 15;
            uint32_t mant = x & 0x7FFFFFu;
            if (exp <= 0) return static_cast<uint16_t>(sign);
            if (exp >= 31) return static_cast<uint16_t>(sign | 0x7C00u);
            return static_cast<uint16_t>(sign | (static_cast<uint32_t>(exp) << 10) | (mant >> 13));
        };
        auto h2f = [](uint16_t h) -> float {
            const uint32_t sign = static_cast<uint32_t>(h & 0x8000u) << 16;
            const uint32_t exp = (h >> 10) & 0x1Fu;
            const uint32_t mant = h & 0x03FFu;
            uint32_t bits = sign;
            if (exp == 0) {
                if (mant != 0) {
                    float f = static_cast<float>(mant) * (1.0f / 16777216.0f);
                    return (h & 0x8000u) ? -f : f;
                }
            } else if (exp == 31) {
                bits |= 0x7F800000u | (mant << 13);
            } else {
                bits |= ((exp + 112u) << 23) | (mant << 13);
            }
            float out = 0.0f;
            std::memcpy(&out, &bits, 4);
            return out;
        };

        std::vector<Half4> fPixels(kPw * kPh);
        std::vector<uint32_t> uPixels(kPw * kPh);
        for (uint32_t y = 0; y < kPh; ++y) {
            for (uint32_t x = 0; x < kPw; ++x) {
                // Smooth linear gradient in float so sub-0.01 px R16G16_FLOAT MV quantization
                // does not step-amplify across checkerboard discontinuities; high-frequency
                // checkerboard is used for 8-bit UNORM (<= 1 LSB).
                const float fr = 0.2f + 0.6f * (static_cast<float>(x) / static_cast<float>(kPw));
                const float fg = 0.2f + 0.6f * (static_cast<float>(y) / static_cast<float>(kPh));
                const float fb = 0.25f + 0.5f * (static_cast<float>(x + y) / static_cast<float>(kPw + kPh));
                fPixels[y * kPw + x] = { f2h(fr), f2h(fg), f2h(fb), f2h(1.0f) };

                const float checker = (((x >> 2) ^ (y >> 2)) & 1u) ? 0.80f : 0.20f;
                const float r = std::clamp(checker * (0.5f + 0.5f * static_cast<float>(x) / kPw), 0.0f, 1.0f);
                const float g = std::clamp(checker * (0.3f + 0.7f * static_cast<float>(y) / kPh), 0.0f, 1.0f);
                const float b = std::clamp(0.15f + 0.6f * std::sin(static_cast<float>(x + y) * 0.25f) * 0.5f + 0.3f, 0.0f, 1.0f);
                const uint32_t ur = static_cast<uint32_t>(r * 255.0f + 0.5f);
                const uint32_t ug = static_cast<uint32_t>(g * 255.0f + 0.5f);
                const uint32_t ub = static_cast<uint32_t>(b * 255.0f + 0.5f);
                uPixels[y * kPw + x] = ur | (ug << 8) | (ub << 16) | 0xFF000000u;
            }
        }
        ctx->UpdateSubresource(fIn.Get(), 0, nullptr, fPixels.data(), kPw * sizeof(Half4), 0);
        ctx->UpdateSubresource(uIn.Get(), 0, nullptr, uPixels.data(), kPw * sizeof(uint32_t), 0);

        struct Scenario {
            const char* name;
            edpe::CameraProjection now;
            edpe::CameraProjection prev;
            bool clampCockpit;
            float vmNearScale;
            int depthKind; // 0=world, 1=sky, 2=on-foot weapon (hip-fire & ADS, stencil 0x10 & 0x00)
        };
        const auto cam0 = buildCamera(0.0f, 0.0f, 0.0f, 0.0f, -0.1f, 0.0f);
        const auto camMove = buildCamera(0.35f, -0.12f, 0.6f, 0.03f, -0.08f, 0.01f);
        const Scenario scenarios[] = {
            { "static",          cam0,    cam0, false, 1.0f,    0 },
            { "camera_motion",   camMove, cam0, false, 1.0f,    0 },
            { "sky_depth",       camMove, cam0, false, 1.0f,    1 },
            { "weapon_hip_fire", camMove, cam0, false, 0.3704f, 2 },
            { "weapon_ads",      camMove, cam0, false, 1.0f,    2 },
        };

        bool ok = true;
        for (const auto& sc : scenarios) {
            std::vector<uint64_t> depthData(kPw * kPh);
            for (uint32_t y = 0; y < kPh; ++y) {
                for (uint32_t x = 0; x < kPw; ++x) {
                    float d = kDepthB / (2.5f + 10.0f * (static_cast<float>(y) / kPh));
                    uint32_t st = 0u;
                    if (sc.depthKind == 1) {
                        d = (x < kPw / 2) ? 0.0f : (kDepthB / 100000.0f);
                    } else if (sc.depthKind == 2) {
                        const float maxZ = std::clamp(1.62f * sc.vmNearScale, 0.60f, 1.65f);
                        const float nearWeaponZ = maxZ * 0.55f;
                        const float farWorldZ = 4.0f;
                        d = (y < kPh / 2) ? (kDepthB / nearWeaponZ) : (kDepthB / farWorldZ);
                        st = (x < kPw / 2) ? 0x10u : 0x00u;
                    }
                    uint32_t bits = 0;
                    std::memcpy(&bits, &d, 4);
                    depthData[y * kPw + x] = static_cast<uint64_t>(bits) | (static_cast<uint64_t>(st) << 32);
                }
            }
            ctx->UpdateSubresource(pDepthTex.Get(), 0, nullptr, depthData.data(), kPw * 8u, 0);

            refTaa.resetHistory();
            inlTaa.resetHistory();

            float maxFloatDiff = 0.0f;
            float maxWeaponTopDiff = 0.0f;
            int maxUnormDiff = 0;
            for (int t = 0; t < 4; ++t) {
                const bool isReset = (t == 0);
                const auto j = edpe::projectionJitter(static_cast<uint64_t>(t), kPw, kPh, 8u);
                const auto pj = isReset ? edpe::ProjectionJitter{} : edpe::projectionJitter(static_cast<uint64_t>(t - 1), kPw, kPh, 8u);
                const auto& prevCamUse = isReset ? sc.now : sc.prev;

                if (!motionPass.render(pDepthSrv.Get(), sc.now, prevCamUse, kPw, kPh,
                        j.pixelX, j.pixelY, pj.pixelX, pj.pixelY, isReset, nullptr,
                        /*preserveContextState=*/true, /*zeroTranslation=*/false,
                        /*enableClassOutput=*/false, /*weaponMotion=*/nullptr,
                        /*sceneStencil=*/nullptr, /*celestialRecords=*/nullptr,
                        /*celestialCount=*/0u, sc.clampCockpit, /*enableReactiveOutput=*/false,
                        /*inSrv=*/false, nullptr, 0.0f, nullptr, false, nullptr, false,
                        sc.vmNearScale, false, false)) {
                    std::printf("  [InlineMvParity] %s FAIL: MotionPass failed\n", sc.name);
                    ok = false;
                    break;
                }

                edpe::BasicTaaInlineMotionConfig icfg{};
                icfg.depthSrv = pDepthSrv.Get();
                icfg.cameraNow = sc.now;
                icfg.cameraPrevious = prevCamUse;
                icfg.zeroTranslation = false;
                icfg.clampCockpit = sc.clampCockpit;
                icfg.inSrv = false;
                icfg.viewmodelNearScale = sc.vmNearScale;

                if (!refTaa.renderBasic(ctx.Get(), fInSrv.Get(), motionPass.output(),
                        fRtvRef.Get(), fOutRef.Get(), kPw, kPh, j.pixelX, j.pixelY, isReset,
                        kPw, kPh, true, DXGI_FORMAT_R16G16B16A16_FLOAT) ||
                    !inlTaa.renderBasic(ctx.Get(), fInSrv.Get(), nullptr,
                        fRtvInl.Get(), fOutInl.Get(), kPw, kPh, j.pixelX, j.pixelY, isReset,
                        kPw, kPh, true, DXGI_FORMAT_R16G16B16A16_FLOAT, &icfg)) {
                    std::printf("  [InlineMvParity] %s FAIL: float renderBasic failed\n", sc.name);
                    ok = false;
                    break;
                }
            }

            ctx->CopyResource(fStRef.Get(), fOutRef.Get());
            ctx->CopyResource(fStInl.Get(), fOutInl.Get());
            D3D11_MAPPED_SUBRESOURCE mRef{}, mInl{};
            if (SUCCEEDED(ctx->Map(fStRef.Get(), 0, D3D11_MAP_READ, 0, &mRef)) &&
                SUCCEEDED(ctx->Map(fStInl.Get(), 0, D3D11_MAP_READ, 0, &mInl))) {
                for (uint32_t y = 0; y < kPh; ++y) {
                    const auto* rRow = reinterpret_cast<const Half4*>(static_cast<const uint8_t*>(mRef.pData) + y * mRef.RowPitch);
                    const auto* iRow = reinterpret_cast<const Half4*>(static_cast<const uint8_t*>(mInl.pData) + y * mInl.RowPitch);
                    for (uint32_t x = 0; x < kPw; ++x) {
                        const float dr = std::fabs(h2f(rRow[x].r) - h2f(iRow[x].r));
                        const float dg = std::fabs(h2f(rRow[x].g) - h2f(iRow[x].g));
                        const float db = std::fabs(h2f(rRow[x].b) - h2f(iRow[x].b));
                        const float dm = (std::max)(dr, (std::max)(dg, db));
                        maxFloatDiff = (std::max)(maxFloatDiff, dm);
                        if (sc.depthKind == 2 && y + 2u < kPh / 2u) {
                            maxWeaponTopDiff = (std::max)(maxWeaponTopDiff, dm);
                        }
                    }
                }
                ctx->Unmap(fStRef.Get(), 0);
                ctx->Unmap(fStInl.Get(), 0);
            } else {
                ok = false;
            }

            // SDR UNORM parity check
            refTaa.resetHistory();
            inlTaa.resetHistory();
            for (int t = 0; t < 4; ++t) {
                const bool isReset = (t == 0);
                const auto j = edpe::projectionJitter(static_cast<uint64_t>(t), kPw, kPh, 8u);
                const auto pj = isReset ? edpe::ProjectionJitter{} : edpe::projectionJitter(static_cast<uint64_t>(t - 1), kPw, kPh, 8u);
                const auto& prevCamUse = isReset ? sc.now : sc.prev;

                motionPass.render(pDepthSrv.Get(), sc.now, prevCamUse, kPw, kPh,
                    j.pixelX, j.pixelY, pj.pixelX, pj.pixelY, isReset, nullptr,
                    true, false, false, nullptr, nullptr, nullptr, 0u, sc.clampCockpit,
                    false, false, nullptr, 0.0f, nullptr, false, nullptr, false,
                    sc.vmNearScale, false, false);

                edpe::BasicTaaInlineMotionConfig icfg{};
                icfg.depthSrv = pDepthSrv.Get();
                icfg.cameraNow = sc.now;
                icfg.cameraPrevious = prevCamUse;
                icfg.zeroTranslation = false;
                icfg.clampCockpit = sc.clampCockpit;
                icfg.inSrv = false;
                icfg.viewmodelNearScale = sc.vmNearScale;

                if (!refTaa.renderBasic(ctx.Get(), uInSrv.Get(), motionPass.output(),
                        uRtvRef.Get(), uOutRef.Get(), kPw, kPh, j.pixelX, j.pixelY, isReset,
                        kPw, kPh, true, DXGI_FORMAT_R8G8B8A8_UNORM) ||
                    !inlTaa.renderBasic(ctx.Get(), uInSrv.Get(), nullptr,
                        uRtvInl.Get(), uOutInl.Get(), kPw, kPh, j.pixelX, j.pixelY, isReset,
                        kPw, kPh, true, DXGI_FORMAT_R8G8B8A8_UNORM, &icfg)) {
                    std::printf("  [InlineMvParity] %s FAIL: unorm renderBasic failed\n", sc.name);
                    ok = false;
                    break;
                }
            }
            ctx->CopyResource(uStRef.Get(), uOutRef.Get());
            ctx->CopyResource(uStInl.Get(), uOutInl.Get());
            if (SUCCEEDED(ctx->Map(uStRef.Get(), 0, D3D11_MAP_READ, 0, &mRef)) &&
                SUCCEEDED(ctx->Map(uStInl.Get(), 0, D3D11_MAP_READ, 0, &mInl))) {
                for (uint32_t y = 0; y < kPh; ++y) {
                    const auto* rRow = static_cast<const uint8_t*>(mRef.pData) + y * mRef.RowPitch;
                    const auto* iRow = static_cast<const uint8_t*>(mInl.pData) + y * mInl.RowPitch;
                    for (uint32_t x = 0; x < kPw * 4u; ++x) {
                        const int d = std::abs(static_cast<int>(rRow[x]) - static_cast<int>(iRow[x]));
                        if (d > maxUnormDiff) maxUnormDiff = d;
                    }
                }
                ctx->Unmap(uStRef.Get(), 0);
                ctx->Unmap(uStInl.Get(), 0);
            } else {
                ok = false;
            }

            // R16G16_FLOAT MV quantization + R16G16B16A16_FLOAT storage (1 fp16 ULP @ 0.5..1.0 = 4.88e-4).
            // Verify: static & clamped weapon top-half match bit-exact (0.0f), all scenarios <= 1 LSB UNORM
            // and <= 2 fp16 ULPs (~1e-3f) in float output.
            const bool weaponTopOk = (sc.depthKind != 2) || (maxWeaponTopDiff <= 1e-4f);
            const bool staticOk = (sc.depthKind != 0 || std::strcmp(sc.name, "static") != 0) || (maxFloatDiff <= 1e-4f);
            std::printf("  [InlineMvParity] %-16s floatMaxDiff=%.6f weaponTopDiff=%.6f unormMaxLsb=%d\n",
                sc.name, maxFloatDiff, maxWeaponTopDiff, maxUnormDiff);
            if (!staticOk || !weaponTopOk || maxFloatDiff > 1.0e-3f || maxUnormDiff > 1) {
                std::printf("    -> FAIL: exceeded tolerance (static/weapon<=1e-4, float<=1e-3 [2 fp16 ULP], unorm<=1 LSB)\n");
                ok = false;
            }
        }

        refTaa.shutdown();
        inlTaa.shutdown();
        return ok;
    };

    allOk &= runBasicTaaInlineMvParityTest();

    auto runBasicTaaUiToggleTransitionTest = [&]() -> bool {
        constexpr uint32_t kTw = 128u;
        constexpr uint32_t kTh = 96u;
        auto& mgr = edpe::UpscalerManager::instance();
        if (!mgr.initialize(device.Get(), ctx.Get()) ||
            !mgr.setBackend(edpe::UpscalerBackend::BasicTaa) ||
            !mgr.setMode(edpe::UpscaleMode::NativeAA)) {
            std::printf("  [BasicTaaUiToggle] FAIL: UpscalerManager initialize/setBackend failed\n");
            mgr.shutdown();
            return false;
        }
        mgr.setTaaOutputFormat(DXGI_FORMAT_R8G8B8A8_UNORM);
        if (!mgr.isBasicTaaInlineMotionSupported()) {
            std::printf("  [BasicTaaUiToggle] FAIL: inline basic motion not supported\n");
            mgr.shutdown();
            return false;
        }

        // Create offscreen color (fmt=27 / R8G8B8A8_TYPELESS) with concrete UNORM SRV
        D3D11_TEXTURE2D_DESC offDesc{};
        offDesc.Width = kTw;
        offDesc.Height = kTh;
        offDesc.MipLevels = offDesc.ArraySize = 1;
        offDesc.Format = DXGI_FORMAT_R8G8B8A8_TYPELESS;
        offDesc.SampleDesc.Count = 1;
        offDesc.Usage = D3D11_USAGE_DEFAULT;
        offDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
        D3D11_SHADER_RESOURCE_VIEW_DESC offSrvDesc{};
        offSrvDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        offSrvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        offSrvDesc.Texture2D.MipLevels = 1;

        // Create backbuffer color (fmt=28 / R8G8B8A8_UNORM) with SRV, RTV, and staging readback
        D3D11_TEXTURE2D_DESC bbDesc = offDesc;
        bbDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        D3D11_TEXTURE2D_DESC stDesc = bbDesc;
        stDesc.Usage = D3D11_USAGE_STAGING;
        stDesc.BindFlags = 0;
        stDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;

        // Depth texture (R32G8X24_TYPELESS) with float depth SRV
        D3D11_TEXTURE2D_DESC dd{};
        dd.Width = kTw;
        dd.Height = kTh;
        dd.MipLevels = dd.ArraySize = 1;
        dd.Format = DXGI_FORMAT_R32G8X24_TYPELESS;
        dd.SampleDesc.Count = 1;
        dd.Usage = D3D11_USAGE_DEFAULT;
        dd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        D3D11_SHADER_RESOURCE_VIEW_DESC dsrv{};
        dsrv.Format = DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
        dsrv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        dsrv.Texture2D.MipLevels = 1;

        // External motion vector texture (R16G16_FLOAT)
        D3D11_TEXTURE2D_DESC md{};
        md.Width = kTw;
        md.Height = kTh;
        md.MipLevels = md.ArraySize = 1;
        md.Format = DXGI_FORMAT_R16G16_FLOAT;
        md.SampleDesc.Count = 1;
        md.Usage = D3D11_USAGE_DEFAULT;
        md.BindFlags = D3D11_BIND_SHADER_RESOURCE;

        ComPtr<ID3D11Texture2D> offTex, bbTex, bbStg, depthTex, motionTex;
        ComPtr<ID3D11ShaderResourceView> offSrv, bbSrv, depthSrv, motionSrv;
        ComPtr<ID3D11RenderTargetView> bbRtv;
        if (FAILED(device->CreateTexture2D(&offDesc, nullptr, &offTex)) ||
            FAILED(device->CreateShaderResourceView(offTex.Get(), &offSrvDesc, &offSrv)) ||
            FAILED(device->CreateTexture2D(&bbDesc, nullptr, &bbTex)) ||
            FAILED(device->CreateShaderResourceView(bbTex.Get(), nullptr, &bbSrv)) ||
            FAILED(device->CreateRenderTargetView(bbTex.Get(), nullptr, &bbRtv)) ||
            FAILED(device->CreateTexture2D(&stDesc, nullptr, &bbStg)) ||
            FAILED(device->CreateTexture2D(&dd, nullptr, &depthTex)) ||
            FAILED(device->CreateShaderResourceView(depthTex.Get(), &dsrv, &depthSrv)) ||
            FAILED(device->CreateTexture2D(&md, nullptr, &motionTex)) ||
            FAILED(device->CreateShaderResourceView(motionTex.Get(), nullptr, &motionSrv))) {
            std::printf("  [BasicTaaUiToggle] FAIL: resource creation failed\n");
            mgr.shutdown();
            return false;
        }

        std::vector<uint32_t> colorPixels(kTw * kTh);
        for (uint32_t y = 0; y < kTh; ++y) {
            for (uint32_t x = 0; x < kTw; ++x) {
                const uint32_t r = 64u + ((x * 160u) / kTw);
                const uint32_t g = 48u + ((y * 180u) / kTh);
                const uint32_t b = 96u + (((x + y) & 1u) ? 64u : 0u);
                colorPixels[y * kTw + x] = r | (g << 8) | (b << 16) | 0xFF000000u;
            }
        }
        ctx->UpdateSubresource(offTex.Get(), 0, nullptr, colorPixels.data(), kTw * sizeof(uint32_t), 0);
        ctx->UpdateSubresource(bbTex.Get(), 0, nullptr, colorPixels.data(), kTw * sizeof(uint32_t), 0);

        const float depthVal = 0.05f;
        uint32_t depthBits = 0;
        std::memcpy(&depthBits, &depthVal, sizeof(depthBits));
        std::vector<uint64_t> depthPixels(kTw * kTh, static_cast<uint64_t>(depthBits));
        ctx->UpdateSubresource(depthTex.Get(), 0, nullptr, depthPixels.data(), kTw * sizeof(uint64_t), 0);

        std::vector<uint32_t> zeroMv(kTw * kTh, 0u);
        ctx->UpdateSubresource(motionTex.Get(), 0, nullptr, zeroMv.data(), kTw * sizeof(uint32_t), 0);

        const auto cam0 = buildCamera(0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f);
        const auto cam1 = buildCamera(0.1f, 0.0f, 0.2f, 0.01f, -0.01f, 0.0f);
        auto makeBaseInputs = [&]() {
            edpe::TemporalFrameInputs in{};
            in.depth = depthTex.Get();
            in.depthSrv = depthSrv.Get();
            in.renderWidth = kTw;
            in.renderHeight = kTh;
            in.outputWidth = kTw;
            in.outputHeight = kTh;
            in.jitterX = 0.125f;
            in.jitterY = -0.25f;
            in.frameTimeMs = 16.6f;
            in.sharpness = 0.74f;
            in.colorIsHdr = false;
            in.depthInverted = true;
            in.depthInfinite = false;
            in.motionIsLowRes = true;
            in.cameraNow = cam1;
            in.cameraPrevious = cam0;
            return in;
        };

        bool ok = true;

        // Phase 1: UI ON (fmt=27, external MV, zero-copy)
        {
            edpe::TaaOutputPathParams pp{};
            pp.backend = edpe::UpscalerBackend::BasicTaa;
            pp.willCompositeUi = true;
            pp.allowBackbufferWrite = true;
            pp.hasBackbufferRtv = true;
            pp.renderWidth = pp.outputWidth = kTw;
            pp.renderHeight = pp.outputHeight = kTh;
            pp.outFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
            pp.sharpness = 0.74f;
            pp.canApplySharpenToRtv = mgr.isSharpenPassAvailable();
            const auto path = edpe::selectTaaOutputPath(pp);
            if (path.directToBackbuffer || !path.useZeroCopy) {
                std::printf("  [BasicTaaUiToggle] FAIL: Phase 1 unexpected path direct=%d zc=%d\n",
                    path.directToBackbuffer ? 1 : 0, path.useZeroCopy ? 1 : 0);
                ok = false;
            }
            for (int f = 0; f < 3; ++f) {
                auto in = makeBaseInputs();
                in.color = offTex.Get();
                in.colorSrv = offSrv.Get();
                in.motionVectors = motionTex.Get();
                in.motionSrv = motionSrv.Get();
                in.reset = (f == 0);
                if (!mgr.evaluate(ctx.Get(), in, nullptr, nullptr, true) || !mgr.getDiagnostics().success) {
                    std::printf("  [BasicTaaUiToggle] FAIL: Phase 1 frame %d failed\n", f);
                    ok = false;
                }
            }
        }

        // Phase 2: UI ON -> OFF debounced switch (fmt=27 -> 28, reset=true with inline MV, directToBackbuffer)
        {
            edpe::BasicTaaInlineMotionParams ip{};
            ip.backend = edpe::UpscalerBackend::BasicTaa;
            ip.hasDepthSrv = true;
            ip.cameraNow = cam1;
            ip.cameraPrevious = cam0;
            ip.renderWidth = kTw;
            ip.renderHeight = kTh;
            ip.clampCockpit = false;
            if (!edpe::canInlineBasicTaaMotion(ip)) {
                std::printf("  [BasicTaaUiToggle] FAIL: Phase 2 canInlineBasicTaaMotion returned false\n");
                ok = false;
            }
            edpe::TaaOutputPathParams pp{};
            pp.backend = edpe::UpscalerBackend::BasicTaa;
            pp.willCompositeUi = false;
            pp.allowBackbufferWrite = true;
            pp.hasBackbufferRtv = true;
            pp.renderWidth = pp.outputWidth = kTw;
            pp.renderHeight = pp.outputHeight = kTh;
            pp.outFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
            pp.sharpness = 0.74f;
            pp.canApplySharpenToRtv = mgr.isSharpenPassAvailable();
            const auto path = edpe::selectTaaOutputPath(pp);
            if (!path.directToBackbuffer || path.useZeroCopy) {
                std::printf("  [BasicTaaUiToggle] FAIL: Phase 2 unexpected path direct=%d zc=%d\n",
                    path.directToBackbuffer ? 1 : 0, path.useZeroCopy ? 1 : 0);
                ok = false;
            }
            // Frame 0: reset with inline MV (previously failed isValid and deadlocked s_camera_reset)
            // Frames 1-2: steady-state inline MV
            // Frame 3: steady-state external MV
            for (int f = 0; f < 4; ++f) {
                auto in = makeBaseInputs();
                in.color = bbTex.Get();
                in.colorSrv = bbSrv.Get();
                in.reset = (f == 0);
                if (f < 3) {
                    in.motionVectors = nullptr;
                    in.motionSrv = nullptr;
                    in.inlineBasicTaaMotion = true;
                } else {
                    in.motionVectors = motionTex.Get();
                    in.motionSrv = motionSrv.Get();
                    in.inlineBasicTaaMotion = false;
                }
                if (!mgr.evaluate(ctx.Get(), in, bbRtv.Get(), bbTex.Get(), true) || !mgr.getDiagnostics().success) {
                    std::printf("  [BasicTaaUiToggle] FAIL: Phase 2 frame %d failed\n", f);
                    ok = false;
                }
            }
            ctx->CopyResource(bbStg.Get(), bbTex.Get());
            D3D11_MAPPED_SUBRESOURCE mapped{};
            if (SUCCEEDED(ctx->Map(bbStg.Get(), 0, D3D11_MAP_READ, 0, &mapped)) && mapped.pData) {
                uint64_t rgbSum = 0;
                for (uint32_t y = 0; y < kTh; ++y) {
                    const auto* row = reinterpret_cast<const uint8_t*>(mapped.pData) + y * mapped.RowPitch;
                    for (uint32_t x = 0; x < kTw; ++x) {
                        rgbSum += row[x * 4 + 0] + row[x * 4 + 1] + row[x * 4 + 2];
                    }
                }
                ctx->Unmap(bbStg.Get(), 0);
                if (rgbSum == 0) {
                    std::printf("  [BasicTaaUiToggle] FAIL: Phase 2 backbuffer readback is all zero\n");
                    ok = false;
                }
            } else {
                std::printf("  [BasicTaaUiToggle] FAIL: Phase 2 staging map failed\n");
                ok = false;
            }
        }

        // Phase 3: UI OFF -> ON (fmt=28 -> 27, reset with inline MV, then steady-state zero-copy)
        for (int f = 0; f < 3; ++f) {
            auto in = makeBaseInputs();
            in.color = offTex.Get();
            in.colorSrv = offSrv.Get();
            in.reset = (f == 0);
            if (f == 0) {
                in.motionVectors = nullptr;
                in.motionSrv = nullptr;
                in.inlineBasicTaaMotion = true;
            } else {
                in.motionVectors = motionTex.Get();
                in.motionSrv = motionSrv.Get();
                in.inlineBasicTaaMotion = false;
            }
            if (!mgr.evaluate(ctx.Get(), in, nullptr, nullptr, true) || !mgr.getDiagnostics().success) {
                std::printf("  [BasicTaaUiToggle] FAIL: Phase 3 frame %d failed\n", f);
                ok = false;
            }
        }

        // Phase 4: Negative check - Modded TAA must reject inline-only null MV inputs
        if (mgr.setBackend(edpe::UpscalerBackend::Taa)) {
            auto in = makeBaseInputs();
            in.color = offTex.Get();
            in.colorSrv = offSrv.Get();
            in.motionVectors = nullptr;
            in.motionSrv = nullptr;
            in.inlineBasicTaaMotion = true;
            in.reset = true;
            if (mgr.evaluate(ctx.Get(), in, nullptr, nullptr, true)) {
                std::printf("  [BasicTaaUiToggle] FAIL: Phase 4 Modded TAA accepted null MV\n");
                ok = false;
            }
        } else {
            std::printf("  [BasicTaaUiToggle] FAIL: Phase 4 setBackend(Taa) failed\n");
            ok = false;
        }

        std::printf("  [BasicTaaUiToggle] %s\n", ok ? "PASS" : "FAIL");
        mgr.shutdown();
        return ok;
    };

    allOk &= runBasicTaaUiToggleTransitionTest();

    taaPass.shutdown();
    return allOk ? 0 : 10;
}
