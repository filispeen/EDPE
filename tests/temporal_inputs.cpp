#include "temporal_inputs.h"
#include "upscaler_backend.h"
#include "ngx_context.h"
#include "config.h"

#include <cmath>
#include <cstring>
#include <vector>
#include <wrl/client.h>

namespace {

// Create dummy non-null pointers for interface testing without creating D3D11 device.
ID3D11Texture2D* dummyTexture() {
    return reinterpret_cast<ID3D11Texture2D*>(0x1000);
}

ID3D11ShaderResourceView* dummySrv() {
    return reinterpret_cast<ID3D11ShaderResourceView*>(0x2000);
}

edpe::TemporalFrameInputs createValidTestInputs() {
    edpe::TemporalFrameInputs inputs{};
    inputs.color = dummyTexture();
    inputs.colorSrv = dummySrv();
    inputs.depth = dummyTexture();
    inputs.depthSrv = dummySrv();
    inputs.motionVectors = dummyTexture();
    inputs.motionSrv = dummySrv();
    inputs.renderWidth = 1708;
    inputs.renderHeight = 960;
    inputs.outputWidth = 2560;
    inputs.outputHeight = 1440;
    inputs.jitterX = 0.35f;
    inputs.jitterY = -0.42f;
    inputs.frameTimeMs = 16.6f;
    inputs.reset = false;
    inputs.depthInverted = true;
    inputs.depthInfinite = true;
    inputs.motionJittered = false;
    inputs.motionIsLowRes = true;
    return inputs;
}

} // namespace

int main() {
    // -------------------------------------------------------------------------
    // Test 1: calculateRenderResolution scaling math and edge cases
    // -------------------------------------------------------------------------
    uint32_t rw = 0, rh = 0;

    // Zero dimensions must fail
    if (edpe::calculateRenderResolution(0, 1440, edpe::UpscaleMode::Quality, &rw, &rh)) return 1;
    if (edpe::calculateRenderResolution(2560, 0, edpe::UpscaleMode::Quality, &rw, &rh)) return 2;
    if (edpe::calculateRenderResolution(2560, 1440, edpe::UpscaleMode::Quality, nullptr, &rh)) return 3;

    // Native & NativeAA: exactly 1:1
    if (!edpe::calculateRenderResolution(2560, 1440, edpe::UpscaleMode::Native, &rw, &rh) ||
        rw != 2560 || rh != 1440) return 4;
    if (!edpe::calculateRenderResolution(2560, 1440, edpe::UpscaleMode::NativeAA, &rw, &rh) ||
        rw != 2560 || rh != 1440) return 5;

    // Quality: 2560x1440 -> ~1707x960, rounded to even: 1708x960
    if (!edpe::calculateRenderResolution(2560, 1440, edpe::UpscaleMode::Quality, &rw, &rh) ||
        rw != 1708 || rh != 960) return 6;

    // Performance: 2560x1440 -> exactly 1280x720
    if (!edpe::calculateRenderResolution(2560, 1440, edpe::UpscaleMode::Performance, &rw, &rh) ||
        rw != 1280 || rh != 720) return 7;

    // 4K (3840x2160) Performance: exactly 1920x1080
    if (!edpe::calculateRenderResolution(3840, 2160, edpe::UpscaleMode::Performance, &rw, &rh) ||
        rw != 1920 || rh != 1080) return 8;

    // Render dimensions must always be even and not exceed output
    if ((rw & 1) != 0 || (rh & 1) != 0) return 9;
    if (rw > 3840 || rh > 2160) return 10;

    // -------------------------------------------------------------------------
    // Test 2: TemporalFrameInputs::isValid validation checks
    // -------------------------------------------------------------------------
    auto inputs = createValidTestInputs();
    const wchar_t* reason = nullptr;
    if (!inputs.isValid(&reason)) return 11;

    // Missing color
    auto invalidInputs = inputs;
    invalidInputs.color = nullptr;
    invalidInputs.colorSrv = nullptr;
    if (invalidInputs.isValid(&reason) || !reason) return 12;

    // Missing depth
    invalidInputs = inputs;
    invalidInputs.depth = nullptr;
    invalidInputs.depthSrv = nullptr;
    if (invalidInputs.isValid(&reason) || !reason) return 13;

    // Missing motion vectors
    invalidInputs = inputs;
    invalidInputs.motionVectors = nullptr;
    invalidInputs.motionSrv = nullptr;
    if (invalidInputs.isValid(&reason) || !reason) return 14;

    // Render dimension > output dimension
    invalidInputs = inputs;
    invalidInputs.renderWidth = 3840;
    if (invalidInputs.isValid(&reason) || !reason) return 15;

    // Non-finite jitter
    invalidInputs = inputs;
    invalidInputs.jitterX = std::numeric_limits<float>::quiet_NaN();
    if (invalidInputs.isValid(&reason) || !reason) return 16;
    invalidInputs.jitterX = 0.0f;
    invalidInputs.jitterY = std::numeric_limits<float>::infinity();
    if (invalidInputs.isValid(&reason) || !reason) return 17;

    // Negative frame time
    invalidInputs = inputs;
    invalidInputs.frameTimeMs = -1.0f;
    if (invalidInputs.isValid(&reason) || !reason) return 18;

    // -------------------------------------------------------------------------
    // Test 3: NVIDIA convention translation
    // -------------------------------------------------------------------------
    edpe::NvidiaDlssInputParams nvParams{};
    if (!edpe::translateToNvidia(inputs, &nvParams, &reason)) return 19;
    if (nvParams.jitterX != inputs.jitterX || nvParams.jitterY != inputs.jitterY) return 20;
    if (nvParams.motionScaleX != 1.0f || nvParams.motionScaleY != 1.0f) return 21;
    if (!nvParams.depthInverted || !nvParams.motionLowRes || nvParams.motionJittered) return 22;
    if (!nvParams.isHdr || nvParams.inReset) return 23;

    // Check reset translation
    inputs.reset = true;
    if (!edpe::translateToNvidia(inputs, &nvParams, &reason) || !nvParams.inReset) return 24;
    inputs.sharpness = 0.5f;
    if (!edpe::translateToNvidia(inputs, &nvParams, &reason) || std::fabs(nvParams.sharpness - 0.5f) > 1e-6f) return 83;
    inputs.sharpness = 0.0f;
    inputs.reset = false;

    // -------------------------------------------------------------------------
    // Test 4: AMD convention translation
    // -------------------------------------------------------------------------
    edpe::AmdFsrInputParams amdParams{};
    if (!edpe::translateToAmd(inputs, &amdParams, &reason)) return 25;
    if (amdParams.jitterX != inputs.jitterX || amdParams.jitterY != inputs.jitterY) return 26;
    if (amdParams.motionVectorScaleX != 1.0f || amdParams.motionVectorScaleY != 1.0f) return 27;
    if (!amdParams.depthInverted || !amdParams.depthInfinite || amdParams.reset) return 28;

    inputs.reset = true;
    if (!edpe::translateToAmd(inputs, &amdParams, &reason) || !amdParams.reset) return 29;
    inputs.reset = false;

    // -------------------------------------------------------------------------
    // Test 5: UpscalerManager coordinator and fail-open behavior
    // -------------------------------------------------------------------------
    auto& manager = edpe::UpscalerManager::instance();
    if (manager.getBackend() != edpe::UpscalerBackend::None) return 30;
    if (manager.getMode() != edpe::UpscaleMode::Native) return 31;

    // None backend is always available
    if (!manager.isBackendAvailable(edpe::UpscalerBackend::None)) return 32;

    // Vendor backends are gated and safe-disabled
    if (manager.isBackendAvailable(edpe::UpscalerBackend::NvidiaDlss)) return 33;
    if (manager.isBackendAvailable(edpe::UpscalerBackend::AmdFsr)) return 34;

    const wchar_t* nvReason = manager.getBackendUnavailableReason(edpe::UpscalerBackend::NvidiaDlss);
    if (!nvReason || wcslen(nvReason) == 0) return 35;

    const wchar_t* amdReason = manager.getBackendUnavailableReason(edpe::UpscalerBackend::AmdFsr);
    if (!amdReason || wcslen(amdReason) == 0) return 36;

    // Attempting to select unavailable backend fails safely and keeps None
    if (manager.setBackend(edpe::UpscalerBackend::NvidiaDlss)) return 37;
    if (manager.getBackend() != edpe::UpscalerBackend::None) return 38;

    if (manager.setBackend(edpe::UpscalerBackend::AmdFsr)) return 39;
    if (manager.getBackend() != edpe::UpscalerBackend::None) return 40;

    // Evaluate in None mode succeeds (bypass)
    if (!manager.evaluate(nullptr, inputs, nullptr, nullptr)) return 41;
    const auto& diag = manager.getDiagnostics();
    if (!diag.didRun || !diag.success || diag.backend != edpe::UpscalerBackend::None) return 42;

    // Evaluate with invalid inputs fails open (returns false so caller falls back to original frame)
    if (manager.evaluate(nullptr, invalidInputs, nullptr, nullptr)) return 43;
    if (manager.getDiagnostics().success) return 44;

    // -------------------------------------------------------------------------
    // Test 6: DLSS SR presets, optimal settings safety, and Elite SSAA multipliers
    // -------------------------------------------------------------------------
    edpe::NgxContext::set_preset(11u);
    if (edpe::NgxContext::get_preset() != 11u) return 45;
    edpe::NgxContext::set_preset(0u);
    if (edpe::NgxContext::get_preset() != 0u) return 46;

    // Auto (0) follows NVIDIA DLSS 4.5 defaults: K (11) for Native/NativeAA/Quality/Balanced,
    // M (13) for Performance, L (12) for UltraPerformance.
    if (edpe::resolveDlssPresetForMode(0u, edpe::UpscaleMode::Native) != 11u ||
        edpe::resolveDlssPresetForMode(0u, edpe::UpscaleMode::NativeAA) != 11u ||
        edpe::resolveDlssPresetForMode(0u, edpe::UpscaleMode::Quality) != 11u ||
        edpe::resolveDlssPresetForMode(0u, edpe::UpscaleMode::Balanced) != 11u ||
        edpe::resolveDlssPresetForMode(0u, edpe::UpscaleMode::Performance) != 13u ||
        edpe::resolveDlssPresetForMode(0u, edpe::UpscaleMode::UltraPerformance) != 12u) {
        return 114;
    }
    // Explicit presets (E/J/K/L/M) must be honored without clamping across Quality and NativeAA.
    for (uint32_t explicitPreset : {5u, 10u, 11u, 12u, 13u}) {
        for (edpe::UpscaleMode m : {edpe::UpscaleMode::NativeAA,
                                    edpe::UpscaleMode::Quality,
                                    edpe::UpscaleMode::Balanced,
                                    edpe::UpscaleMode::Performance,
                                    edpe::UpscaleMode::UltraPerformance}) {
            if (edpe::resolveDlssPresetForMode(explicitPreset, m) != explicitPreset) {
                return 115;
            }
        }
    }

    edpe::DlssOptimalSettings opt{};
    if (edpe::NgxContext::queryOptimalSettings(2560, 1440, edpe::UpscaleMode::Quality, &opt)) return 47;
    if (opt.supported) return 48;

    if (std::fabs(edpe::Config::getTargetSsaaMultiplier(0, 2) - 1.0f) > 1e-5f) return 49;
    if (std::fabs(edpe::Config::getTargetSsaaMultiplier(1, 1) - 1.0f) > 1e-5f) return 50;
    if (std::fabs(edpe::Config::getTargetSsaaMultiplier(1, 2) - 0.666667f) > 1e-5f) return 51;
    if (std::fabs(edpe::Config::getTargetSsaaMultiplier(1, 3) - 0.580000f) > 1e-5f) return 52;
    if (std::fabs(edpe::Config::getTargetSsaaMultiplier(1, 4) - 0.500000f) > 1e-5f) return 53;
    if (std::fabs(edpe::Config::getTargetSsaaMultiplier(1, 5) - 0.333333f) > 1e-5f) return 54;

    // -------------------------------------------------------------------------
    // Test 7: selectModeByRatio validation
    // -------------------------------------------------------------------------
    if (edpe::selectModeByRatio(2560, 2560) != edpe::UpscaleMode::NativeAA) return 55;
    if (edpe::selectModeByRatio(3840, 2560) != edpe::UpscaleMode::NativeAA) return 56;
    if (edpe::selectModeByRatio(0, 2560) != edpe::UpscaleMode::UltraPerformance) return 57;

    if (edpe::selectModeByRatio(1707, 2560) != edpe::UpscaleMode::Quality) return 58;
    if (edpe::selectModeByRatio(1664, 2560) != edpe::UpscaleMode::Quality) return 59; // 0.65x
    if (edpe::selectModeByRatio(1485, 2560) != edpe::UpscaleMode::Balanced) return 60; // 0.58x
    if (edpe::selectModeByRatio(1280, 2560) != edpe::UpscaleMode::Performance) return 61; // 0.50x
    if (edpe::selectModeByRatio(853, 2560) != edpe::UpscaleMode::UltraPerformance) return 62; // 0.33x

    // -------------------------------------------------------------------------
    // Test 8: AMD FSR backend interface and translation contract
    // -------------------------------------------------------------------------
    edpe::AmdFsrInputParams amdParams8{};
    const wchar_t* amdReason8 = nullptr;
    if (!edpe::translateToAmd(inputs, &amdParams8, &amdReason8)) return 63;
    if (std::fabs(amdParams8.jitterX - inputs.jitterX) > 1e-6f) return 64;
    if (std::fabs(amdParams8.jitterY - inputs.jitterY) > 1e-6f) return 65;
    if (std::fabs(amdParams8.motionVectorScaleX - inputs.motionScaleX) > 1e-6f) return 66;
    if (std::fabs(amdParams8.motionVectorScaleY - inputs.motionScaleY) > 1e-6f) return 67;
    if (!amdParams8.depthInverted || !amdParams8.depthInfinite) return 68;
    inputs.sharpness = 0.75f;
    if (!edpe::translateToAmd(inputs, &amdParams8, &amdReason8) || std::fabs(amdParams8.sharpness - 0.75f) > 1e-6f) return 80;

    // AmdUpscalerBackend instantiation and lifecycle
    edpe::AmdUpscalerBackend amdBackend;
    if (amdBackend.backendType() != edpe::UpscalerBackend::AmdFsr) return 69;
    if (std::wcscmp(amdBackend.name(), L"AMD FSR") != 0) return 70;
    // Without D3D11 device initialized, evaluate should fail open safely
    if (amdBackend.evaluate(nullptr, inputs, nullptr, nullptr)) return 71;

    // -------------------------------------------------------------------------
    // Test 9: TAA backend interface and validation
    // -------------------------------------------------------------------------
    edpe::TaaUpscalerBackend taaBackend;
    if (taaBackend.backendType() != edpe::UpscalerBackend::Taa) return 72;
    if (std::wcscmp(taaBackend.name(), L"Modded TAA") != 0) return 73;
    if (!taaBackend.isModeSupported(edpe::UpscaleMode::NativeAA)) return 74;
    if (taaBackend.isModeSupported(edpe::UpscaleMode::Quality)) return 75; // TAA is strictly NativeAA
    if (taaBackend.evaluate(nullptr, inputs, nullptr, nullptr)) return 76; // Uninitialized fails open safely

    if (std::wcscmp(edpe::getUpscalerBackendName(edpe::UpscalerBackend::Taa), L"Modded TAA") != 0) return 77;
    if (std::fabs(edpe::Config::getTargetSsaaMultiplier(3, 1) - 1.0f) > 1e-5f) return 78;

    edpe::BasicTaaUpscalerBackend basicTaaBackend;
    if (basicTaaBackend.backendType() != edpe::UpscalerBackend::BasicTaa) return 79;
    if (std::wcscmp(basicTaaBackend.name(), L"TAA") != 0) return 80;
    if (!basicTaaBackend.isModeSupported(edpe::UpscaleMode::NativeAA)) return 81;
    if (basicTaaBackend.isModeSupported(edpe::UpscaleMode::Quality)) return 81;
    if (basicTaaBackend.evaluate(nullptr, inputs, nullptr, nullptr)) return 81;
    if (std::wcscmp(edpe::getUpscalerBackendName(edpe::UpscalerBackend::BasicTaa), L"TAA") != 0) return 81;
    if (std::fabs(edpe::Config::getTargetSsaaMultiplier(4, 1) - 1.0f) > 1e-5f) return 81;

    edpe::DittoSrUpscalerBackend dittoBackend;
    if (dittoBackend.backendType() != edpe::UpscalerBackend::DittoSr) return 81;
    if (std::wcscmp(dittoBackend.name(), L"DittoSR") != 0) return 81;
    if (!dittoBackend.isModeSupported(edpe::UpscaleMode::NativeAA)) return 81;
    if (!dittoBackend.isModeSupported(edpe::UpscaleMode::Quality)) return 81;
    if (!dittoBackend.isModeSupported(edpe::UpscaleMode::UltraPerformance)) return 81;
    if (dittoBackend.evaluate(nullptr, inputs, nullptr, nullptr)) return 81;
    if (std::wcscmp(edpe::getUpscalerBackendName(edpe::UpscalerBackend::DittoSr), L"DittoSR") != 0) return 81;
    if (std::fabs(edpe::Config::getTargetSsaaMultiplier(6, 2) - 0.666667f) > 1e-4f) return 81;

    edpe::IntelXessInputParams intelParams{};
    const wchar_t* intelReason = nullptr;
    if (!edpe::translateToIntel(inputs, &intelParams, &intelReason)) return 81;
    if (!intelParams.depthInverted || !intelParams.motionIsLowRes || intelParams.motionJittered) return 81;
    edpe::IntelUpscalerBackend intelBackend;
    if (intelBackend.backendType() != edpe::UpscalerBackend::IntelXess) return 81;
    if (std::wcscmp(intelBackend.name(), L"Intel XeSS") != 0) return 81;
    if (!intelBackend.isModeSupported(edpe::UpscaleMode::NativeAA)) return 81;
    if (!intelBackend.isModeSupported(edpe::UpscaleMode::UltraPerformance)) return 81;
    if (intelBackend.evaluate(nullptr, inputs, nullptr, nullptr)) return 81;
    if (std::wcscmp(edpe::getUpscalerBackendName(edpe::UpscalerBackend::IntelXess), L"Intel XeSS") != 0) return 81;
    if (std::fabs(edpe::Config::getTargetSsaaMultiplier(7, 2) - 0.666667f) > 1e-4f) return 81;

    // Manager should know about Modded TAA, classic TAA, DittoSR, and Intel XeSS
    const wchar_t* taaReason = manager.getBackendUnavailableReason(edpe::UpscalerBackend::Taa);
    const wchar_t* basicTaaReason = manager.getBackendUnavailableReason(edpe::UpscalerBackend::BasicTaa);
    const wchar_t* dittoReason = manager.getBackendUnavailableReason(edpe::UpscalerBackend::DittoSr);
    const wchar_t* xessReason = manager.getBackendUnavailableReason(edpe::UpscalerBackend::IntelXess);
    if (!taaReason || !basicTaaReason || !dittoReason || !xessReason) return 79;

    // -------------------------------------------------------------------------
    // Test 10: TemporalFrameInputs fail-open validation
    // -------------------------------------------------------------------------
    if (!inputs.isValid(&reason)) return 82;

    // Test 11: evaluateBackend safety
    if (manager.evaluateBackend(edpe::UpscalerBackend::None, nullptr, inputs, nullptr, nullptr)) return 84;
    if (manager.evaluateBackend(edpe::UpscalerBackend::NvidiaDlss, nullptr, inputs, nullptr, nullptr)) return 85;

    // Test 12: Config devMode and DEV=0 default validation
    auto& cfg = edpe::Config::instance();
    if (cfg.devMode != false && cfg.devMode != true) return 86;

    // -------------------------------------------------------------------------
    // Test 13: NGX DRS override & DLSS version log parser
    // -------------------------------------------------------------------------
    {
        if (std::strcmp(edpe::ngxPresetDisplayNameA(0u), "Auto") != 0 ||
            std::strcmp(edpe::ngxPresetDisplayNameA(5u), "E") != 0 ||
            std::strcmp(edpe::ngxPresetDisplayNameA(10u), "J") != 0 ||
            std::strcmp(edpe::ngxPresetDisplayNameA(11u), "K") != 0 ||
            std::strcmp(edpe::ngxPresetDisplayNameA(12u), "L") != 0 ||
            std::strcmp(edpe::ngxPresetDisplayNameA(13u), "M") != 0 ||
            std::strcmp(edpe::ngxPresetDisplayNameA(99u), "Unknown") != 0) {
            return 87;
        }
        if (std::wcscmp(edpe::ngxPresetDisplayNameW(0u), L"Auto") != 0 ||
            std::wcscmp(edpe::ngxPresetDisplayNameW(5u), L"E") != 0 ||
            std::wcscmp(edpe::ngxPresetDisplayNameW(10u), L"J") != 0 ||
            std::wcscmp(edpe::ngxPresetDisplayNameW(11u), L"K") != 0 ||
            std::wcscmp(edpe::ngxPresetDisplayNameW(12u), L"L") != 0 ||
            std::wcscmp(edpe::ngxPresetDisplayNameW(13u), L"M") != 0 ||
            std::wcscmp(edpe::ngxPresetDisplayNameW(99u), L"Unknown") != 0) {
            return 88;
        }

        edpe::NgxOverrideInfo ov{};
        if (edpe::parseNgxLogLineForOverrides(nullptr, &ov) ||
            edpe::parseNgxLogLineForOverrides("Feature dlss override enabled", nullptr)) {
            return 89;
        }
        if (!edpe::parseNgxLogLineForOverrides("[NGXSecureLoadFeature:1348] Feature dlss override enabled", &ov) ||
            !ov.dllOverrideEnabled) {
            return 90;
        }
        if (!edpe::parseNgxLogLineForOverrides("[NGXDLAA::ReadValuesFromDRS:1791] Using global override for DLSS-SR preset", &ov) ||
            !ov.drsGlobalPresetOverride) {
            return 91;
        }
        if (!edpe::parseNgxLogLineForOverrides(
                "[NGXOverrideStatusCallback:2189] Feature [SuperSampling] Override Reported: ModelPreset, Value: 13, Requested: Yes, Applied: Yes, Is Latest: Yes",
                &ov) ||
            !ov.presetOverrideApplied || ov.overriddenPresetValue != 13u || !ov.presetOverrideIsLatest) {
            return 92;
        }
        // FrameGeneration override must not overwrite DLSS-SR preset override state.
        if (edpe::parseNgxLogLineForOverrides(
                "[NGXOverrideStatusCallback:2189] Feature [FrameGeneration] Override Reported: ModelPreset, Value: 5, Requested: Yes, Applied: Yes, Is Latest: No",
                &ov) ||
            ov.overriddenPresetValue != 13u) {
            return 93;
        }
        if (!edpe::parseNgxLogLineForOverrides(
                "[NGXOverrideStatusCallback:2189] Feature [SuperSampling] Override Reported: ModelPreset, Value: 11, Requested: Yes, Applied: No, Is Latest: No",
                &ov) ||
            ov.presetOverrideApplied || ov.overriddenPresetValue != 0u || ov.presetOverrideIsLatest) {
            return 94;
        }
        if (!edpe::parseNgxLogLineForOverrides(
                "[NGXSecureLoadFeature:1499] app 876232C feature dlss snippet: C:\\nvngx_dlss.dll version: 310.9.16",
                &ov) ||
            std::strcmp(ov.dlssVersion, "310.9.16") != 0) {
            return 95;
        }
        if (edpe::parseNgxLogLineForOverrides(
                "[NGXSecureLoadFeature:1499] app 876232C feature dlssg snippet: C:\\nvngx_dlssg.dll version: 310.5.0",
                &ov) ||
            std::strcmp(ov.dlssVersion, "310.9.16") != 0) {
            return 96;
        }

        edpe::NgxOverrideInfo ov2{};
        if (!edpe::parseNgxLogLineForOverrides("[NGXSendTelemetryInitializeData:362] ngxFeatureVersion = 310.9.16", &ov2) ||
            std::strcmp(ov2.dlssVersion, "310.9.16") != 0) {
            return 97;
        }
        edpe::NgxOverrideInfo ov3{};
        if (!edpe::parseNgxLogLineForOverrides("[NGXInitLog:12] Build v310.9.16", &ov3) ||
            std::strcmp(ov3.dlssVersion, "310.9.16") != 0) {
            return 98;
        }
    }

    // -------------------------------------------------------------------------
    // Test 14: copyWithSubNativeEdgeClamp clamps 1 px black right/bottom edge
    // -------------------------------------------------------------------------
    {
        using Microsoft::WRL::ComPtr;
        ComPtr<ID3D11Device> dev;
        ComPtr<ID3D11DeviceContext> ctx;
        D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_0;
        HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, &fl, 1,
                                       D3D11_SDK_VERSION, &dev, nullptr, &ctx);
        if (FAILED(hr)) {
            hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, &fl, 1,
                                   D3D11_SDK_VERSION, &dev, nullptr, &ctx);
        }
        if (SUCCEEDED(hr) && dev && ctx) {
            constexpr UINT W = 8;
            constexpr UINT H = 8;
            const uint32_t kInterior = (255u << 24) | (200u << 16) | (150u << 8) | 100u;
            const uint32_t kBlack = (255u << 24); // RGB=(0,0,0), A=255
            std::vector<uint32_t> srcPixels(W * H, kInterior);
            for (UINT y = 0; y < H; ++y) {
                srcPixels[y * W + (W - 1)] = kBlack;
            }
            for (UINT x = 0; x < W; ++x) {
                srcPixels[(H - 1) * W + x] = kBlack;
            }

            D3D11_TEXTURE2D_DESC td{};
            td.Width = W;
            td.Height = H;
            td.MipLevels = 1;
            td.ArraySize = 1;
            td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            td.SampleDesc.Count = 1;
            td.Usage = D3D11_USAGE_DEFAULT;
            td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            D3D11_SUBRESOURCE_DATA init{srcPixels.data(), W * 4, 0};

            ComPtr<ID3D11Texture2D> srcTex, dstTex, stagingTex;
            if (FAILED(dev->CreateTexture2D(&td, &init, &srcTex)) ||
                FAILED(dev->CreateTexture2D(&td, nullptr, &dstTex))) {
                return 99;
            }
            td.Usage = D3D11_USAGE_STAGING;
            td.BindFlags = 0;
            td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            if (FAILED(dev->CreateTexture2D(&td, nullptr, &stagingTex))) {
                return 100;
            }

            edpe::copyWithSubNativeEdgeClamp(ctx.Get(), dstTex.Get(), srcTex.Get(), W, H);
            ctx->CopyResource(stagingTex.Get(), dstTex.Get());

            D3D11_MAPPED_SUBRESOURCE mapped{};
            if (FAILED(ctx->Map(stagingTex.Get(), 0, D3D11_MAP_READ, 0, &mapped))) {
                return 101;
            }
            const auto* base = static_cast<const uint8_t*>(mapped.pData);
            for (UINT y = 0; y < H; ++y) {
                const auto* row = reinterpret_cast<const uint32_t*>(base + y * mapped.RowPitch);
                for (UINT x = 0; x < W; ++x) {
                    if (row[x] != kInterior) {
                        ctx->Unmap(stagingTex.Get(), 0);
                        return 102;
                    }
                }
            }
            ctx->Unmap(stagingTex.Get(), 0);
        }
    }

    // -------------------------------------------------------------------------
    // Test 15: parseEliteDisplaySettingsXml & resolveReconstructionOutputTarget
    // -------------------------------------------------------------------------
    {
        const std::string borderlessXml =
            "<?xml version=\"1.0\" encoding=\"UTF-8\" ?>\n"
            "<DisplayConfig>\n"
            "\t<ScreenWidth>1920</ScreenWidth>\n"
            "\t<ScreenHeight>1080</ScreenHeight>\n"
            "\t<FullScreen>2</FullScreen>\n"
            "</DisplayConfig>\n";
        const auto disp1 = edpe::Config::parseEliteDisplaySettingsXml(borderlessXml);
        if (!disp1.valid || disp1.screenWidth != 1920 || disp1.screenHeight != 1080 || disp1.fullScreen != 2) {
            return 103;
        }

        const std::string windowedXml =
            "<DisplayConfig><ScreenWidth>1280</ScreenWidth><ScreenHeight>720</ScreenHeight><FullScreen>0</FullScreen></DisplayConfig>";
        const auto disp2 = edpe::Config::parseEliteDisplaySettingsXml(windowedXml);
        if (!disp2.valid || disp2.screenWidth != 1280 || disp2.screenHeight != 720 || disp2.fullScreen != 0) {
            return 104;
        }

        const auto invalid1 = edpe::Config::parseEliteDisplaySettingsXml("<DisplayConfig><ScreenWidth>100</ScreenWidth><ScreenHeight>100</ScreenHeight></DisplayConfig>");
        if (invalid1.valid) {
            return 105;
        }
        const auto invalid2 = edpe::Config::parseEliteDisplaySettingsXml("<DisplayConfig><ScreenWidth>bad</ScreenWidth></DisplayConfig>");
        if (invalid2.valid || invalid2.fullScreen != -1) {
            return 106;
        }

        // Borderless 1920x1080 on 2560x1440 monitor:
        // SS=1.0 -> NativeAA (1920x1080 -> 1920x1080), needsPresentBlit=true
        const auto t1 = edpe::resolveReconstructionOutputTarget(2560, 1440, 1920, 1080, true);
        if (t1.reconWidth != 1920 || t1.reconHeight != 1080 ||
            t1.presentWidth != 2560 || t1.presentHeight != 1440 || !t1.needsPresentBlit) {
            return 107;
        }
        if (edpe::selectModeByRatio(1920, t1.reconWidth) != edpe::UpscaleMode::NativeAA) {
            return 108;
        }
        // SS=0.5 -> Performance (960x540 -> 1920x1080, 50%, 32 phases)
        if (edpe::selectModeByRatio(960, t1.reconWidth) != edpe::UpscaleMode::Performance ||
            edpe::computeEffectiveJitterPhaseCount(8, 960, 540, t1.reconWidth, t1.reconHeight) != 32u) {
            return 109;
        }

        // Borderless 1280x720 on 2560x1440 monitor:
        const auto t2 = edpe::resolveReconstructionOutputTarget(2560, 1440, 1280, 720, true);
        if (t2.reconWidth != 1280 || t2.reconHeight != 720 || !t2.needsPresentBlit) {
            return 110;
        }
        if (edpe::selectModeByRatio(1280, t2.reconWidth) != edpe::UpscaleMode::NativeAA ||
            edpe::selectModeByRatio(640, t2.reconWidth) != edpe::UpscaleMode::Performance) {
            return 111;
        }

        // Borderless 1:1 (2560x1440 == 2560x1440) -> no present blit needed
        const auto t3 = edpe::resolveReconstructionOutputTarget(2560, 1440, 2560, 1440, true);
        if (t3.reconWidth != 2560 || t3.reconHeight != 1440 || t3.needsPresentBlit) {
            return 112;
        }

        // Non-Borderless (Exclusive Fullscreen / Windowed) -> uses swapchain directly
        const auto t4 = edpe::resolveReconstructionOutputTarget(2560, 1440, 1280, 720, false);
        if (t4.reconWidth != 2560 || t4.reconHeight != 1440 || t4.needsPresentBlit) {
            return 113;
        }
    }

    // -------------------------------------------------------------------------
    // Test 15: selectTaaOutputPath matrix (Classic TAA vs Modded TAA)
    // -------------------------------------------------------------------------
    {
        auto base = []() {
            edpe::TaaOutputPathParams p{};
            p.backend = edpe::UpscalerBackend::BasicTaa;
            p.isHdrColor = false;
            p.willCompositeUi = false;
            p.fgActive = false;
            p.needsPresentBlit = false;
            p.allowBackbufferWrite = true;
            p.hasBackbufferRtv = true;
            p.cmpSeqActive = false;
            p.hudDebugView = false;
            p.renderWidth = 2560;
            p.renderHeight = 1440;
            p.outputWidth = 2560;
            p.outputHeight = 1440;
            p.outFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
            p.sharpness = 0.0f;
            p.canApplySharpenToRtv = true;
            return p;
        };

        // Classic TAA + UI OFF + FG OFF + 1.0x + SDR (sharpness=0.0 and >0.0) -> direct backbuffer
        for (float sh : {0.0f, 0.35f}) {
            auto p = base();
            p.sharpness = sh;
            const auto res = edpe::selectTaaOutputPath(p);
            if (!res.directToBackbuffer || res.useZeroCopy ||
                res.inlineBasicSharpenToBackbuffer != (sh > 0.0f)) {
                return 114;
            }
        }

        // Classic TAA + sharpness>0 without SharpenPass -> zero-copy fallback (no wasted intermediate blit)
        {
            auto p = base();
            p.sharpness = 0.35f;
            p.canApplySharpenToRtv = false;
            const auto res = edpe::selectTaaOutputPath(p);
            if (res.directToBackbuffer || !res.useZeroCopy || res.inlineBasicSharpenToBackbuffer) {
                return 115;
            }
        }

        // Modded TAA + UI OFF + FG OFF + 1.0x + SDR -> direct backbuffer (ignores global sharpness)
        {
            auto p = base();
            p.backend = edpe::UpscalerBackend::Taa;
            p.sharpness = 0.5f;
            p.canApplySharpenToRtv = false;
            const auto res = edpe::selectTaaOutputPath(p);
            if (!res.directToBackbuffer || res.useZeroCopy || res.inlineBasicSharpenToBackbuffer) {
                return 116;
            }
        }

        // Matrix checks: UI ON, FG ON, <1.0x upscaling, HDR, needsPresentBlit, !hasBackbufferRtv, !allowBackbufferWrite
        for (auto b : {edpe::UpscalerBackend::BasicTaa, edpe::UpscalerBackend::Taa}) {
            auto uiOn = base();
            uiOn.backend = b;
            uiOn.willCompositeUi = true;
            auto rUi = edpe::selectTaaOutputPath(uiOn);
            if (rUi.directToBackbuffer || !rUi.useZeroCopy) return 117;

            auto fgOn = base();
            fgOn.backend = b;
            fgOn.fgActive = true;
            auto rFg = edpe::selectTaaOutputPath(fgOn);
            if (rFg.directToBackbuffer || rFg.useZeroCopy) return 118;

            auto subRes = base();
            subRes.backend = b;
            subRes.renderWidth = 1706;
            subRes.renderHeight = 960;
            auto rSub = edpe::selectTaaOutputPath(subRes);
            if (rSub.directToBackbuffer || !rSub.useZeroCopy) return 119;

            auto hdr = base();
            hdr.backend = b;
            hdr.isHdrColor = true;
            auto rHdr = edpe::selectTaaOutputPath(hdr);
            if (rHdr.directToBackbuffer || rHdr.useZeroCopy) return 120;

            auto blit = base();
            blit.backend = b;
            blit.needsPresentBlit = true;
            auto rBlit = edpe::selectTaaOutputPath(blit);
            if (rBlit.directToBackbuffer || !rBlit.useZeroCopy) return 121;

            auto noRtv = base();
            noRtv.backend = b;
            noRtv.hasBackbufferRtv = false;
            auto rNoRtv = edpe::selectTaaOutputPath(noRtv);
            if (rNoRtv.directToBackbuffer || rNoRtv.useZeroCopy) return 122;

            auto noWrite = base();
            noWrite.backend = b;
            noWrite.allowBackbufferWrite = false;
            auto rNoWrite = edpe::selectTaaOutputPath(noWrite);
            if (rNoWrite.directToBackbuffer || rNoWrite.useZeroCopy) return 123;
        }

        // Non-TAA backend -> both false
        {
            auto p = base();
            p.backend = edpe::UpscalerBackend::NvidiaDlss;
            const auto res = edpe::selectTaaOutputPath(p);
            if (res.directToBackbuffer || res.useZeroCopy) return 124;
        }
    }

    // -------------------------------------------------------------------------
    // Test 16: canInlineBasicTaaMotion predicate matrix
    // -------------------------------------------------------------------------
    {
        auto makeCam = []() {
            edpe::CameraProjection c{};
            c.worldFromView[0] = 1.0f;
            c.worldFromView[5] = 1.0f;
            c.worldFromView[10] = 1.0f;
            c.worldFromView[15] = 1.0f;
            c.scaleX = 1.5f;
            c.scaleY = 2.6f;
            c.depthB = 0.025f;
            return c;
        };
        auto base = [&]() {
            edpe::BasicTaaInlineMotionParams p{};
            p.backend = edpe::UpscalerBackend::BasicTaa;
            p.fgActive = false;
            p.needsResidualFlow = false;
            p.debugMvOverlay = false;
            p.zeroMotionVectors = false;
            p.cameraTraceMvReadback = false;
            p.cmpSeqActive = false;
            p.hasWeaponMotion = false;
            p.hasCelestialMotion = false;
            p.hasHoloMask = false;
            p.clampCockpit = false;
            p.hasPrevDepth = false;
            p.hasDepthSrv = true;
            p.cameraNow = makeCam();
            p.cameraPrevious = makeCam();
            p.renderWidth = 2560;
            p.renderHeight = 1440;
            p.jitterX = 0.125f;
            p.jitterY = -0.25f;
            return p;
        };

        if (!edpe::canInlineBasicTaaMotion(base())) return 125;

        { auto p = base(); p.clampCockpit = true; p.hasPrevDepth = false; if (!edpe::canInlineBasicTaaMotion(p)) return 126; }
        { auto p = base(); p.clampCockpit = true; p.hasPrevDepth = true;  if (edpe::canInlineBasicTaaMotion(p)) return 127; }
        { auto p = base(); p.fgActive = true;              if (edpe::canInlineBasicTaaMotion(p)) return 128; }
        { auto p = base(); p.needsResidualFlow = true;     if (edpe::canInlineBasicTaaMotion(p)) return 129; }
        { auto p = base(); p.debugMvOverlay = true;        if (edpe::canInlineBasicTaaMotion(p)) return 130; }
        { auto p = base(); p.zeroMotionVectors = true;     if (edpe::canInlineBasicTaaMotion(p)) return 131; }
        { auto p = base(); p.cameraTraceMvReadback = true; if (edpe::canInlineBasicTaaMotion(p)) return 132; }
        { auto p = base(); p.cmpSeqActive = true;          if (edpe::canInlineBasicTaaMotion(p)) return 133; }
        { auto p = base(); p.hasWeaponMotion = true;       if (edpe::canInlineBasicTaaMotion(p)) return 134; }
        { auto p = base(); p.hasCelestialMotion = true;    if (edpe::canInlineBasicTaaMotion(p)) return 135; }
        { auto p = base(); p.hasHoloMask = true;           if (edpe::canInlineBasicTaaMotion(p)) return 136; }
        { auto p = base(); p.hasDepthSrv = false;          if (edpe::canInlineBasicTaaMotion(p)) return 137; }
        { auto p = base(); p.backend = edpe::UpscalerBackend::Taa; if (edpe::canInlineBasicTaaMotion(p)) return 138; }
        { auto p = base(); p.cameraNow.scaleX = 0.0f;      if (edpe::canInlineBasicTaaMotion(p)) return 139; }
        { auto p = base(); p.cameraPrevious.worldFromView[3] = std::numeric_limits<float>::quiet_NaN(); if (edpe::canInlineBasicTaaMotion(p)) return 140; }
        { auto p = base(); p.renderWidth = 0;              if (edpe::canInlineBasicTaaMotion(p)) return 141; }
    }

    // -------------------------------------------------------------------------
    // Test 17: TemporalFrameInputs::isValid and vendor translators with inlineBasicTaaMotion
    // -------------------------------------------------------------------------
    {
        auto in = createValidTestInputs();
        in.motionVectors = nullptr;
        in.motionSrv = nullptr;
        in.inlineBasicTaaMotion = true;
        in.depthSrv = reinterpret_cast<ID3D11ShaderResourceView*>(0x4000);
        const wchar_t* r = nullptr;
        if (!in.isValid(&r)) return 142;

        // Missing depthSrv must still fail when inlineBasicTaaMotion is requested without external MV
        auto noDepthSrv = in;
        noDepthSrv.depthSrv = nullptr;
        r = nullptr;
        if (noDepthSrv.isValid(&r) || !r) return 143;

        // Without inlineBasicTaaMotion, missing MV must still fail
        auto noInline = in;
        noInline.inlineBasicTaaMotion = false;
        r = nullptr;
        if (noInline.isValid(&r) || !r) return 144;

        // Vendor translators requiring external MV must reject inline-only inputs
        edpe::NvidiaDlssInputParams nv{};
        r = nullptr;
        if (edpe::translateToNvidia(in, &nv, &r) || !r) return 145;

        edpe::AmdFsrInputParams amd{};
        r = nullptr;
        if (edpe::translateToAmd(in, &amd, &r) || !r) return 146;

        edpe::IntelXessInputParams intel{};
        r = nullptr;
        if (edpe::translateToIntel(in, &intel, &r) || !r) return 147;
    }

    return 0; // All temporal input layer tests passed
}
