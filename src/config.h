#pragma once

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <limits>
#include <string>
#include <vector>
#include <filesystem>
#include <fstream>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <cwctype>
#include <windows.h>
#include "profiler.h"
#include "atomic_file.h"
#include "edhm_hud_compat.h"
#include "mod_compat_logic.h"
#include "dev_mode.h"
#include "d3d11_flip_model.h"
#include "renderdoc_support.h"
#include "keybinds.h"
#include "fxcfg_scanner.h"
#include "vram_budget_cap.h"

namespace edpe {

extern const char* const kVersion;
extern const char* const kGitHash;
extern const char* const kBuildConfig;
extern const char* const kEnabledSdks;

inline bool isRunningInEliteProcess() {
    static const bool s_inElite = []() {
        wchar_t modulePath[MAX_PATH]{};
        const DWORD len = GetModuleFileNameW(nullptr, modulePath, MAX_PATH);
        if (!len || len >= MAX_PATH) return false;
        std::wstring filename = std::filesystem::path(modulePath).filename().wstring();
        for (auto& ch : filename) ch = static_cast<wchar_t>(towlower(ch));
        return filename.find(L"elitedangerous") != std::wstring::npos;
    }();
    return s_inElite;
}

// Used to apply Proton/Wine on Linux compatibility defaults (e.g. DirectInput keyboard proxy).
inline bool isRunningUnderWine() {
    static const bool s_underWine = []() {
        HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
        return ntdll && GetProcAddress(ntdll, "wine_get_version") != nullptr;
    }();
    return s_underWine;
}

class Config {
public:
    static Config& instance() {
        static Config s_cfg;
        return s_cfg;
    }

    void load() {
        loadFrom(getIniPath());
    }

    void loadFrom(const std::wstring& path) {
        if (path.empty()) return;

        upscalerBackend = GetPrivateProfileIntW(L"Upscaler", L"Backend", 0, path.c_str());
        upscaleMode = GetPrivateProfileIntW(L"Upscaler", L"Mode", 0, path.c_str());
        dlssPreset = GetPrivateProfileIntW(L"Upscaler", L"Preset", 0, path.c_str());
        autoSyncEliteConfig = GetPrivateProfileIntW(L"Upscaler", L"AutoSyncEliteConfig", 1, path.c_str()) != 0;
        preserveNativeUi = GetPrivateProfileIntW(L"Upscaler", L"PreserveNativeUi", 1, path.c_str()) != 0;
        preserveCockpitHud = GetPrivateProfileIntW(L"Upscaler", L"PreserveCockpitHud", 1, path.c_str()) != 0;
        bloomDither = GetPrivateProfileIntW(L"Upscaler", L"BloomDither", 1, path.c_str()) != 0;
        hdrInput = GetPrivateProfileIntW(L"Upscaler", L"HdrInput", 0, path.c_str()) != 0;

        wchar_t sharpnessBuf[64]{};
        GetPrivateProfileStringW(L"Upscaler", L"Sharpness", L"0.0", sharpnessBuf, 64, path.c_str());
        sharpness = static_cast<float>(_wtof(sharpnessBuf));
        if (sharpness < 0.0f || sharpness > 1.0f) sharpness = 0.0f;

        wchar_t fsrVelBuf[64]{};
        GetPrivateProfileStringW(L"Upscaler", L"FsrVelocityFactor", L"0.50", fsrVelBuf, 64, path.c_str());
        fsrVelocityFactor = static_cast<float>(_wtof(fsrVelBuf));
        if (!std::isfinite(fsrVelocityFactor) || fsrVelocityFactor < 0.0f || fsrVelocityFactor > 1.0f) {
            fsrVelocityFactor = 0.50f;
        }

        wchar_t mipBuf[64]{};
        GetPrivateProfileStringW(L"Upscaler", L"MipLodBiasOffset", L"0.00", mipBuf, 64, path.c_str());
        mipLodBiasOffset = static_cast<float>(_wtof(mipBuf));
        if (!std::isfinite(mipLodBiasOffset) || mipLodBiasOffset < -2.0f || mipLodBiasOffset > 2.0f) {
            mipLodBiasOffset = 0.0f;
        }

        wchar_t taaBuf[64]{};
        GetPrivateProfileStringW(L"TAA", L"MinAlpha", L"0.045", taaBuf, 64, path.c_str());
        taaMinAlpha = static_cast<float>(_wtof(taaBuf));
        if (!std::isfinite(taaMinAlpha)) taaMinAlpha = 0.045f;
        taaMinAlpha = std::clamp(taaMinAlpha, 0.01f, 0.25f);

        GetPrivateProfileStringW(L"TAA", L"MaxAlpha", L"0.25", taaBuf, 64, path.c_str());
        taaMaxAlpha = static_cast<float>(_wtof(taaBuf));
        if (!std::isfinite(taaMaxAlpha)) taaMaxAlpha = 0.25f;
        taaMaxAlpha = std::clamp(taaMaxAlpha, taaMinAlpha, 0.60f);

        GetPrivateProfileStringW(L"TAA", L"BaseGamma", L"1.25", taaBuf, 64, path.c_str());
        taaBaseGamma = static_cast<float>(_wtof(taaBuf));
        if (!std::isfinite(taaBaseGamma)) taaBaseGamma = 1.25f;
        taaBaseGamma = std::clamp(taaBaseGamma, 0.50f, 2.50f);

        GetPrivateProfileStringW(L"TAA", L"LockMaxGamma", L"2.25", taaBuf, 64, path.c_str());
        taaLockMaxGamma = static_cast<float>(_wtof(taaBuf));
        if (!std::isfinite(taaLockMaxGamma)) taaLockMaxGamma = 2.25f;
        taaLockMaxGamma = std::clamp(taaLockMaxGamma, taaBaseGamma, 3.50f);

        GetPrivateProfileStringW(L"TAA", L"RcasSharpness", L"0.30", taaBuf, 64, path.c_str());
        taaRcasSharpness = static_cast<float>(_wtof(taaBuf));
        if (!std::isfinite(taaRcasSharpness)) taaRcasSharpness = 0.30f;
        taaRcasSharpness = std::clamp(taaRcasSharpness, 0.0f, 1.0f);

        taaForceAniso16x = GetPrivateProfileIntW(L"TAA", L"ForceAniso16x", 1, path.c_str()) != 0;
        taaDebugView = std::clamp(static_cast<int>(GetPrivateProfileIntW(L"TAA", L"DebugView", 0, path.c_str())), 0, 4);

        dittoSrPreset = std::clamp(static_cast<int>(GetPrivateProfileIntW(L"DittoSR", L"Preset", 0, path.c_str())), 0, 2);

        wchar_t dittoBuf[64]{};
        GetPrivateProfileStringW(L"DittoSR", L"FrameWeight", L"1.00", dittoBuf, 64, path.c_str());
        dittoSrFrameWeight = static_cast<float>(_wtof(dittoBuf));
        if (!std::isfinite(dittoSrFrameWeight)) dittoSrFrameWeight = 1.0f;
        dittoSrFrameWeight = std::clamp(dittoSrFrameWeight, 0.25f, 4.0f);

        GetPrivateProfileStringW(L"DittoSR", L"Sharpness", L"0.60", dittoBuf, 64, path.c_str());
        dittoSrSharpness = static_cast<float>(_wtof(dittoBuf));
        if (!std::isfinite(dittoSrSharpness)) dittoSrSharpness = 0.60f;
        dittoSrSharpness = std::clamp(dittoSrSharpness, 0.0f, 1.0f);

        dittoSrSharpenMode = std::clamp(static_cast<int>(GetPrivateProfileIntW(L"DittoSR", L"SharpenMode", 0, path.c_str())), 0, 2);

        GetPrivateProfileStringW(L"DittoSR", L"AntiShimmer", L"-1.00", dittoBuf, 64, path.c_str());
        dittoSrAntiShimmer = static_cast<float>(_wtof(dittoBuf));
        if (!std::isfinite(dittoSrAntiShimmer)) dittoSrAntiShimmer = -1.0f;
        if (dittoSrAntiShimmer < 0.0f) dittoSrAntiShimmer = -1.0f;
        else dittoSrAntiShimmer = std::clamp(dittoSrAntiShimmer, 0.0f, 0.90f);

        dittoSrHistory10Bit = GetPrivateProfileIntW(L"DittoSR", L"History10Bit", 0, path.c_str()) != 0;
        dittoSrDebugView = std::clamp(static_cast<int>(GetPrivateProfileIntW(L"DittoSR", L"DebugView", 0, path.c_str())), 0, 4);

        frameGenBackend = GetPrivateProfileIntW(L"FrameGeneration", L"Backend", 0, path.c_str());
        if (frameGenBackend < 0 || frameGenBackend > 2) frameGenBackend = 0;
        frameGenMultiplier = GetPrivateProfileIntW(L"FrameGeneration", L"Multiplier", 2, path.c_str());
        if (frameGenMultiplier < 2 || frameGenMultiplier > 4) frameGenMultiplier = 2;
        frameGenDynamicMfg = GetPrivateProfileIntW(L"FrameGeneration", L"DynamicMfg", 0, path.c_str()) != 0;
        wchar_t fgTargetBuf[64]{};
        GetPrivateProfileStringW(L"FrameGeneration", L"DynamicTargetFps", L"0.0", fgTargetBuf, 64, path.c_str());
        frameGenDynamicTargetFps = static_cast<float>(_wtof(fgTargetBuf));
        if (frameGenDynamicTargetFps < 0.0f || frameGenDynamicTargetFps > 1000.0f) frameGenDynamicTargetFps = 0.0f;
        frameGenReflexBoost = GetPrivateProfileIntW(L"FrameGeneration", L"ReflexBoost", 0, path.c_str()) != 0;
        frameGenDilateMvec = GetPrivateProfileIntW(L"FrameGeneration", L"DilateMvec", 0, path.c_str()) != 0;
        frameGenDlssgPreset = GetPrivateProfileIntW(L"FrameGeneration", L"DlssgPreset", 3, path.c_str());
        if (frameGenDlssgPreset < 1 || frameGenDlssgPreset > 3) frameGenDlssgPreset = 3;

        drsEnabled = GetPrivateProfileIntW(L"DRS", L"Enabled", 0, path.c_str()) != 0;
        wchar_t drsBuf[64]{};
        GetPrivateProfileStringW(L"DRS", L"TargetFps", L"0.0", drsBuf, 64, path.c_str());
        drsTargetFps = static_cast<float>(_wtof(drsBuf));
        if (!std::isfinite(drsTargetFps) || drsTargetFps <= 0.0f) {
            drsTargetFps = 0.0f;
        } else {
            drsTargetFps = std::clamp(drsTargetFps, 30.0f, 360.0f);
        }
        GetPrivateProfileStringW(L"DRS", L"MinScale", L"0.50", drsBuf, 64, path.c_str());
        drsMinScale = static_cast<float>(_wtof(drsBuf));
        if (!std::isfinite(drsMinScale)) drsMinScale = 0.50f;
        drsMinScale = std::clamp(drsMinScale, 0.333333f, 1.0f);
        GetPrivateProfileStringW(L"DRS", L"MaxScale", L"1.00", drsBuf, 64, path.c_str());
        drsMaxScale = static_cast<float>(_wtof(drsBuf));
        if (!std::isfinite(drsMaxScale)) drsMaxScale = 1.0f;
        drsMaxScale = std::clamp(drsMaxScale, drsMinScale, 1.0f);

        wchar_t fpsLimitBuf[64]{};
        GetPrivateProfileStringW(L"FrameLimiter", L"GameFpsLimit", L"0.0", fpsLimitBuf, 64, path.c_str());
        gameFpsLimit = static_cast<float>(_wtof(fpsLimitBuf));
        if (!std::isfinite(gameFpsLimit) || gameFpsLimit <= 0.0f) {
            gameFpsLimit = 0.0f;
        } else {
            gameFpsLimit = std::clamp(gameFpsLimit, 10.0f, 500.0f);
        }
        frameLimiterVrrAutoCap = GetPrivateProfileIntW(L"FrameLimiter", L"VrrAutoCap", 0, path.c_str()) != 0;
        frameLimiterStandDownOnLoading = GetPrivateProfileIntW(L"FrameLimiter", L"StandDownOnLoading", 1, path.c_str()) != 0;

        latencyMode = std::clamp(static_cast<int>(GetPrivateProfileIntW(L"Latency", L"Mode", 0, path.c_str())), 0, 2);
        latencyD3d11FlipModel = GetPrivateProfileIntW(
            L"Latency", L"D3D11FlipModel", defaultD3d11FlipModelEnabled() ? 1 : 0, path.c_str()) != 0;
        latencyWaitableSwapChain = GetPrivateProfileIntW(
            L"Latency", L"WaitableSwapChain", 0, path.c_str()) != 0;
        const int flipBufVal = static_cast<int>(GetPrivateProfileIntW(L"Latency", L"FlipBufferCount", 2, path.c_str()));
        latencyFlipBufferCount = static_cast<unsigned>(std::clamp(flipBufVal, 2, 3));
        const int maxLatVal = static_cast<int>(GetPrivateProfileIntW(L"Latency", L"MaxFrameLatency", 0, path.c_str()));
        latencyMaxFrameLatency = static_cast<unsigned>(std::clamp(maxLatVal, 0, 3));
        latencyFlashIndicator = GetPrivateProfileIntW(L"Latency", L"FlashIndicator", 0, path.c_str()) != 0;
        displayForcePerMonitorDpi = GetPrivateProfileIntW(L"Display", L"ForcePerMonitorDpi", 1, path.c_str()) != 0;

        // Backward-compatibility migration: Mode=2 synchronizes ReflexBoost=1, while
        // Mode=0 preserves an existing [FrameGeneration] ReflexBoost=1 setting.
        if (latencyMode == 2) {
            frameGenReflexBoost = true;
        }

        jitterEnabled = GetPrivateProfileIntW(L"Jitter", L"Enabled", 1, path.c_str()) != 0;
        jitterInvertX = GetPrivateProfileIntW(L"Jitter", L"InvertX", 0, path.c_str()) != 0;
        jitterInvertY = GetPrivateProfileIntW(L"Jitter", L"InvertY", 0, path.c_str()) != 0;
        jitterSwapXY = GetPrivateProfileIntW(L"Jitter", L"SwapXY", 0, path.c_str()) != 0;

        wchar_t buf[64]{};
        GetPrivateProfileStringW(L"Jitter", L"Scale", L"1.0", buf, 64, path.c_str());
        jitterScale = static_cast<float>(_wtof(buf));
        if (jitterScale < 0.0f || jitterScale > 2.0f) jitterScale = 1.0f;

        jitterPhaseCount = GetPrivateProfileIntW(L"Jitter", L"PhaseCount", 8, path.c_str());
        wchar_t modeBuf[64]{};
        GetPrivateProfileStringW(L"Jitter", L"Mode", L"auto", modeBuf, 64, path.c_str());
        jitterMode = parseJitterModeString(modeBuf);
        jitterLogEnabled = GetPrivateProfileIntW(L"Jitter", L"LogEnabled", 0, path.c_str()) != 0;
        int logIntVal = GetPrivateProfileIntW(L"Jitter", L"LogInterval", 10, path.c_str());
        jitterLogInterval = (logIntVal < 1) ? 1u : (logIntVal > 600 ? 600u : static_cast<unsigned>(logIntVal));
        int logFlushVal = GetPrivateProfileIntW(L"Jitter", L"LogFlushMs", 1000, path.c_str());
        jitterLogFlushMs = (logFlushVal < 100) ? 100u : (logFlushVal > 10000 ? 10000u : static_cast<unsigned>(logFlushVal));

        jitterDebugView = GetPrivateProfileIntW(L"Jitter", L"DebugView", 0, path.c_str()) != 0;
        GetPrivateProfileStringW(L"Jitter", L"DebugSensitivity", L"1.5", buf, 64, path.c_str());
        jitterDebugSensitivity = static_cast<float>(_wtof(buf));
        if (jitterDebugSensitivity < 0.1f || jitterDebugSensitivity > 10.0f) jitterDebugSensitivity = 1.5f;
        GetPrivateProfileStringW(L"Jitter", L"DebugThreshold", L"0.02", buf, 64, path.c_str());
        jitterDebugThreshold = static_cast<float>(_wtof(buf));
        if (jitterDebugThreshold < 0.001f || jitterDebugThreshold > 0.5f) jitterDebugThreshold = 0.02f;
        jitterDebugMode = GetPrivateProfileIntW(L"Jitter", L"DebugMode", 0, path.c_str());
        if (jitterDebugMode < 0 || jitterDebugMode > 3) jitterDebugMode = 0;

        hudDebugView = GetPrivateProfileIntW(L"HUD", L"DebugView", 0, path.c_str()) != 0;
        GetPrivateProfileStringW(L"HUD", L"DebugOpacity", L"1.0", buf, 64, path.c_str());
        hudDebugOpacity = static_cast<float>(_wtof(buf));
        if (hudDebugOpacity < 0.1f || hudDebugOpacity > 5.0f) hudDebugOpacity = 1.0f;
        GetPrivateProfileStringW(L"HUD", L"DebugThreshold", L"0.02", buf, 64, path.c_str());
        hudDebugThreshold = static_cast<float>(_wtof(buf));
        if (hudDebugThreshold < 0.001f || hudDebugThreshold > 0.5f) hudDebugThreshold = 0.02f;
        hudDebugMode = GetPrivateProfileIntW(L"HUD", L"DebugMode", 0, path.c_str());
        if (hudDebugMode < 0 || hudDebugMode > 4) hudDebugMode = 0;
        isolateWeaponsFire = GetPrivateProfileIntW(L"HUD", L"IsolateWeaponsFire", 1, path.c_str()) != 0;

        zeroMotionVectors = GetPrivateProfileIntW(L"Motion", L"ZeroMotion", 0, path.c_str()) != 0;
        motionInvertX = GetPrivateProfileIntW(L"Motion", L"InvertX", 0, path.c_str()) != 0;
        motionInvertY = GetPrivateProfileIntW(L"Motion", L"InvertY", 0, path.c_str()) != 0;

        GetPrivateProfileStringW(L"Motion", L"Scale", L"1.0", buf, 64, path.c_str());
        motionScale = static_cast<float>(_wtof(buf));
        if (motionScale < 0.0f || motionScale > 2.0f) motionScale = 1.0f;
        residualFlowEnabled = GetPrivateProfileIntW(L"Motion", L"ResidualFlow", 0, path.c_str()) != 0;
        stationMotionEnabled = GetPrivateProfileIntW(L"Motion", L"StationMotion", 1, path.c_str()) != 0;
        skinnedMotionCloneEnabled = GetPrivateProfileIntW(L"Motion", L"SkinnedMotionClone", 0, path.c_str()) != 0;
        optimizedStationsEnabled = GetPrivateProfileIntW(L"Optimizations", L"OptimizedStations", 1, path.c_str()) != 0;
        optimizedStationSunShadowsEnabled = GetPrivateProfileIntW(L"Optimizations", L"OptimizedStationSunShadows", 1, path.c_str()) != 0;
        stateFilterEnabled = GetPrivateProfileIntW(L"Optimizations", L"StateFilter", 1, path.c_str()) != 0;
        stateFilterCbEnabled = GetPrivateProfileIntW(L"Optimizations", L"StateFilterCb", 1, path.c_str()) != 0;
        stateFilterSrvEnabled = GetPrivateProfileIntW(L"Optimizations", L"StateFilterSrv", 1, path.c_str()) != 0;
        stateFilterNullSrvTrimEnabled = GetPrivateProfileIntW(L"Optimizations", L"StateFilterNullSrvTrim", 1, path.c_str()) != 0;
        deferredLightCullingEnabled = GetPrivateProfileIntW(L"Optimizations", L"DeferredLightCulling", 1, path.c_str()) != 0;
        fastVolumetricSpotsEnabled = GetPrivateProfileIntW(L"Optimizations", L"FastVolumetricSpots", 1, path.c_str()) != 0;
        fastSsaoEnabled = GetPrivateProfileIntW(L"Optimizations", L"FastSsao", 1, path.c_str()) != 0;
        fastClusteredIblEnabled = GetPrivateProfileIntW(L"Optimizations", L"FastClusteredIbl", 1, path.c_str()) != 0;
        fastRingVolumetricsEnabled = GetPrivateProfileIntW(L"Optimizations", L"FastRingVolumetrics", 1, path.c_str()) != 0;
        fastCockpitGlassEnabled = GetPrivateProfileIntW(L"Optimizations", L"FastCockpitGlass", 1, path.c_str()) != 0;
        amortizeSunShadowC2Enabled = GetPrivateProfileIntW(L"Optimizations", L"AmortizeSunShadowC2", 1, path.c_str()) != 0;
        transientSurfacePoolEnabled = GetPrivateProfileIntW(L"Optimizations", L"TransientSurfacePool", 1, path.c_str()) != 0;
        cbUploadCacheEnabled = GetPrivateProfileIntW(L"Optimizations", L"CbUploadCache", 1, path.c_str()) != 0;
        localizedUiScissorEnabled = GetPrivateProfileIntW(L"Optimizations", L"LocalizedUiScissor", 1, path.c_str()) != 0;
        renderScaleGuardrailsEnabled = GetPrivateProfileIntW(L"Optimizations", L"RenderScaleGuardrails", 1, path.c_str()) != 0;
        disableSupercruiseDust = GetPrivateProfileIntW(L"Optimizations", L"DisableSupercruiseDust", 0, path.c_str()) != 0;
        disableNormalSpaceDust = GetPrivateProfileIntW(L"Optimizations", L"DisableNormalSpaceDust", 0, path.c_str()) != 0;
        shadowAtlasPrecision = std::clamp(
            static_cast<int>(GetPrivateProfileIntW(L"Quality", L"ShadowAtlasPrecision", 2, path.c_str())),
            0, 2);
        if (!shadowAtlasPrecisionActiveLocked) {
            shadowAtlasPrecisionActive = shadowAtlasPrecision;
            shadowAtlasPrecisionActiveLocked = true;
        }
        emissiveReactiveEnabled = GetPrivateProfileIntW(L"Motion", L"EmissiveReactive", 1, path.c_str()) != 0;
        GetPrivateProfileStringW(L"Motion", L"EmissiveReactiveScale", L"0.85", buf, 64, path.c_str());
        emissiveReactiveScale = static_cast<float>(_wtof(buf));
        if (!std::isfinite(emissiveReactiveScale) || emissiveReactiveScale < 0.0f || emissiveReactiveScale > 1.0f) {
            emissiveReactiveScale = 0.85f;
        }

        gbufferReactiveMaskEnabled = GetPrivateProfileIntW(L"GBuffer", L"ReactiveMask", 1, path.c_str()) != 0;
        GetPrivateProfileStringW(L"GBuffer", L"ReactiveStrength", L"0.65", buf, 64, path.c_str());
        gbufferReactiveMaskStrength = static_cast<float>(_wtof(buf));
        if (!std::isfinite(gbufferReactiveMaskStrength) || gbufferReactiveMaskStrength < 0.0f || gbufferReactiveMaskStrength > 1.0f) {
            gbufferReactiveMaskStrength = 0.65f;
        }
        gbufferSpecularAaEnabled = GetPrivateProfileIntW(L"GBuffer", L"GeometricSpecularAA", 0, path.c_str()) != 0;
        GetPrivateProfileStringW(L"GBuffer", L"SpecularAaStrength", L"0.25", buf, 64, path.c_str());
        gbufferSpecularAaStrength = static_cast<float>(_wtof(buf));
        if (!std::isfinite(gbufferSpecularAaStrength) || gbufferSpecularAaStrength < 0.0f || gbufferSpecularAaStrength > 1.0f) {
            gbufferSpecularAaStrength = 0.25f;
        }

        neuralRenderingEnabled = GetPrivateProfileIntW(L"NeuralRendering", L"Enabled", 0, path.c_str()) != 0;
        wchar_t nrPathBuf[512]{};
        GetPrivateProfileStringW(L"NeuralRendering", L"LibraryPath", L"", nrPathBuf, 512, path.c_str());
        neuralRenderingLibraryPath = nrPathBuf;
        neuralRenderingHookPoint = GetPrivateProfileIntW(L"NeuralRendering", L"HookPoint", 0, path.c_str());
        if (neuralRenderingHookPoint < 0 || neuralRenderingHookPoint > 1) neuralRenderingHookPoint = 0;
        neuralRenderingDetailStability = GetPrivateProfileIntW(L"NeuralRendering", L"DetailStability", 1, path.c_str());
        if (neuralRenderingDetailStability < 0 || neuralRenderingDetailStability > 2) neuralRenderingDetailStability = 1;
        neuralRenderingStyle = GetPrivateProfileIntW(L"NeuralRendering", L"Style", 0, path.c_str());
        if (neuralRenderingStyle < 0 || neuralRenderingStyle > 2) neuralRenderingStyle = 0;
        neuralRenderingPreset = GetPrivateProfileIntW(L"NeuralRendering", L"Preset", 0, path.c_str());
        if (neuralRenderingPreset < 0 || neuralRenderingPreset > 3) neuralRenderingPreset = 0;
        GetPrivateProfileStringW(L"NeuralRendering", L"Intensity", L"1.00", buf, 64, path.c_str());
        neuralRenderingIntensity = static_cast<float>(_wtof(buf));
        if (!std::isfinite(neuralRenderingIntensity)) neuralRenderingIntensity = 1.0f;
        neuralRenderingIntensity = (std::max)(0.0f, (std::min)(2.0f, neuralRenderingIntensity));
        GetPrivateProfileStringW(L"NeuralRendering", L"LocalStructure", L"1.00", buf, 64, path.c_str());
        neuralRenderingLocalStructure = static_cast<float>(_wtof(buf));
        if (!std::isfinite(neuralRenderingLocalStructure)) neuralRenderingLocalStructure = 1.0f;
        neuralRenderingLocalStructure = (std::max)(0.0f, (std::min)(2.0f, neuralRenderingLocalStructure));
        GetPrivateProfileStringW(L"NeuralRendering", L"LocalTone", L"1.00", buf, 64, path.c_str());
        neuralRenderingLocalTone = static_cast<float>(_wtof(buf));
        if (!std::isfinite(neuralRenderingLocalTone)) neuralRenderingLocalTone = 1.0f;
        neuralRenderingLocalTone = (std::max)(0.0f, (std::min)(2.0f, neuralRenderingLocalTone));

        showPerfOverlay = GetPrivateProfileIntW(L"Overlay", L"ShowPerfOverlay", 0, path.c_str()) != 0;
        captureOverlayInComparison = GetPrivateProfileIntW(L"Overlay", L"CaptureOverlayInComparison", 0, path.c_str()) != 0;
        enableProfiler = GetPrivateProfileIntW(L"Overlay", L"EnableProfiler", 0, path.c_str()) != 0;
        perfOverlayCorner = GetPrivateProfileIntW(L"Overlay", L"Corner", 0, path.c_str());
        if (perfOverlayCorner < 0 || perfOverlayCorner > 7) perfOverlayCorner = 0;

        GetPrivateProfileStringW(L"Overlay", L"Scale", L"1.0", buf, 64, path.c_str());
        perfOverlayScale = static_cast<float>(_wtof(buf));
        if (perfOverlayScale < 0.5f || perfOverlayScale > 3.0f) perfOverlayScale = 1.0f;

        GetPrivateProfileStringW(L"Overlay", L"UiScale", L"1.0", buf, 64, path.c_str());
        uiScale = static_cast<float>(_wtof(buf));
        if (uiScale < 0.5f || uiScale > 2.5f) uiScale = 1.0f;

        GetPrivateProfileStringW(L"Overlay", L"PosX", L"-1.0", buf, 64, path.c_str());
        perfOverlayPosX = static_cast<float>(_wtof(buf));
        GetPrivateProfileStringW(L"Overlay", L"PosY", L"-1.0", buf, 64, path.c_str());
        perfOverlayPosY = static_cast<float>(_wtof(buf));

        GetPrivateProfileStringW(L"Overlay", L"MenuPosX", L"-1.0", buf, 64, path.c_str());
        menuPosX = static_cast<float>(_wtof(buf));
        GetPrivateProfileStringW(L"Overlay", L"MenuPosY", L"-1.0", buf, 64, path.c_str());
        menuPosY = static_cast<float>(_wtof(buf));
        GetPrivateProfileStringW(L"Overlay", L"MenuWidth", L"-1.0", buf, 64, path.c_str());
        menuWidth = static_cast<float>(_wtof(buf));
        GetPrivateProfileStringW(L"Overlay", L"MenuHeight", L"-1.0", buf, 64, path.c_str());
        menuHeight = static_cast<float>(_wtof(buf));

        wchar_t devBuf[32]{};
        constexpr wchar_t kDevUnsetSentinel[] = L"__EDPE_DEV_UNSET__";
        GetPrivateProfileStringW(L"Overlay", L"DEV", kDevUnsetSentinel, devBuf, 32, path.c_str());
        if (std::wstring_view(devBuf) == kDevUnsetSentinel) {
            GetPrivateProfileStringW(L"General", L"DEV", L"", devBuf, 32, path.c_str());
        }
        devMode = edpe::parseDevModeValue(std::wstring_view(devBuf));
        Profiler::instance().setEnabled(isProfilerEnabled());
        wchar_t dumpBuf[512]{};
        GetPrivateProfileStringW(L"Overlay", L"DumpShaders", L"", dumpBuf, 512, path.c_str());
        devDumpShaders.clear();
        for (const wchar_t* p = dumpBuf; *p; ++p) {
            if (*p >= 0x20 && *p <= 0x7E) {
                devDumpShaders.push_back(static_cast<char>(*p));
            }
        }

        uiPreset = std::clamp(static_cast<int>(GetPrivateProfileIntW(L"Appearance", L"Preset", 0, path.c_str())), 0, 4);
        const int defaultThemeForPreset = (uiPreset == 0) ? 1 : 0;
        uiColorTheme = std::clamp(static_cast<int>(GetPrivateProfileIntW(L"Appearance", L"ColorTheme", defaultThemeForPreset, path.c_str())), 0, 2);
        uiColorMode = std::clamp(static_cast<int>(GetPrivateProfileIntW(L"Appearance", L"ColorMode", 0, path.c_str())), 0, 1);
        uiCustomColors = GetPrivateProfileIntW(L"Appearance", L"CustomColors", 0, path.c_str()) != 0;

        wchar_t hexBuf[32]{};
        GetPrivateProfileStringW(L"Appearance", L"MenuAccentRgb", L"FF8C24", hexBuf, 32, path.c_str());
        uiMenuAccentRgb = parseHexRgb(hexBuf, 0xFF8C24u);
        GetPrivateProfileStringW(L"Appearance", L"MenuBgRgb", L"120E0A", hexBuf, 32, path.c_str());
        uiMenuBgRgb = parseHexRgb(hexBuf, 0x120E0Au);
        uiMenuAlpha = std::clamp(static_cast<int>(GetPrivateProfileIntW(L"Appearance", L"MenuAlpha", 94, path.c_str())), 10, 100);

        GetPrivateProfileStringW(L"Appearance", L"HudAccentRgb", L"FF8C24", hexBuf, 32, path.c_str());
        uiHudAccentRgb = parseHexRgb(hexBuf, 0xFF8C24u);
        GetPrivateProfileStringW(L"Appearance", L"HudBgRgb", L"120E0A", hexBuf, 32, path.c_str());
        uiHudBgRgb = parseHexRgb(hexBuf, 0x120E0Au);
        uiHudAlpha = std::clamp(static_cast<int>(GetPrivateProfileIntW(L"Appearance", L"HudAlpha", 87, path.c_str())), 10, 100);

        uiFrostEnabled = GetPrivateProfileIntW(L"Appearance", L"FrostEnabled", 1, path.c_str()) != 0;
        uiFrostBlurRadius = std::clamp(static_cast<int>(GetPrivateProfileIntW(L"Appearance", L"FrostBlurRadius", 20, path.c_str())), 0, 28);

        auto loadOptInt = [&](const wchar_t* key, int minV, int maxV) -> int {
            const int v = static_cast<int>(GetPrivateProfileIntW(L"Appearance", key, -1, path.c_str()));
            if (v < 0) return -1;
            return std::clamp(v, minV, maxV);
        };
        uiMenuLayout = loadOptInt(L"MenuLayout", 0, 5);
        uiMenuFixed = loadOptInt(L"MenuFixed", 0, 1);
        uiMenuRightSide = loadOptInt(L"MenuRightSide", 0, 1);
        uiMenuShape = loadOptInt(L"MenuShape", 0, 4);
        uiMenuRadius = loadOptInt(L"MenuRadius", 0, 20);
        uiMenuBorder = loadOptInt(L"MenuBorder", 0, 4);
        uiMenuFont = loadOptInt(L"MenuFont", 0, 3);
        uiMenuCardStyle = loadOptInt(L"MenuCardStyle", 0, 3);
        uiMenuScanlines = loadOptInt(L"MenuScanlines", 0, 1);
        uiMenuSwitches = loadOptInt(L"MenuSwitches", 0, 1);

        uiHudLayout = loadOptInt(L"HudLayout", 0, 4);
        uiHudShape = loadOptInt(L"HudShape", 0, 4);
        uiHudRadius = loadOptInt(L"HudRadius", 0, 20);
        uiHudBorder = loadOptInt(L"HudBorder", 0, 4);
        uiHudFont = loadOptInt(L"HudFont", 0, 3);
        uiHudScanlines = loadOptInt(L"HudScanlines", 0, 1);
        uiHudModHeader = loadOptInt(L"HudModHeader", 0, 1);
        uiHudModFt = loadOptInt(L"HudModFt", 0, 1);
        uiHudModGraph = loadOptInt(L"HudModGraph", 0, 1);
        uiHudModSpecs = loadOptInt(L"HudModSpecs", 0, 1);
        uiHudModMeters = loadOptInt(L"HudModMeters", 0, 1);

        debugViewActive = GetPrivateProfileIntW(L"Pipeline", L"DebugView", 0, path.c_str()) != 0;
        wchar_t bounceBuf[64]{};
        GetPrivateProfileStringW(L"Pipeline", L"MapBounceMode", L"auto", bounceBuf, 64, path.c_str());
        mapBounceMode = parseMapBounceModeString(bounceBuf);

        renderDocAnnotations = GetPrivateProfileIntW(L"RenderDoc", L"EnableAnnotations", 1, path.c_str()) != 0;
        // Allow forcing D3D11/D3D12 debug markers & object names when external tools (e.g., Linux
        // RenderDoc via ENABLE_VULKAN_RENDERDOC_CAPTURE=1 + DXVK_DEBUG=markers) attach without
        // loading Windows renderdoc.dll into the process.
        renderDocForceAnnotations = GetPrivateProfileIntW(L"RenderDoc", L"ForceAnnotations", 0, path.c_str()) != 0;
        RenderDocBridge::instance().setAnnotationsEnabled(renderDocAnnotations);
        RenderDocBridge::instance().setForceAnnotations(renderDocForceAnnotations);

        wrapDirectInputMouse = GetPrivateProfileIntW(L"Input", L"WrapDirectInputMouse", 1, path.c_str()) != 0;
        // Default SysKeyboard proxy off under Proton/Wine on Linux so remapped/virtual keys work reliably.
        const int defaultWrapKeyboard = isRunningUnderWine() ? 0 : 1;
        wrapDirectInputKeyboard = GetPrivateProfileIntW(L"Input", L"WrapDirectInputKeyboard", defaultWrapKeyboard, path.c_str()) != 0;

        wchar_t chainBuf[MAX_PATH]{};
        GetPrivateProfileStringW(L"Proxy", L"ChainDxgiDll", L"", chainBuf, MAX_PATH, path.c_str());
        std::wstring chainVal(chainBuf);
        while (!chainVal.empty() && std::iswspace(chainVal.front())) chainVal.erase(chainVal.begin());
        while (!chainVal.empty() && std::iswspace(chainVal.back())) chainVal.pop_back();
        chainDxgiDll = std::move(chainVal);

        reShadeDisableLoadingCheck = GetPrivateProfileIntW(L"Proxy", L"ReShadeDisableLoadingCheck", 1, path.c_str()) != 0;
        autoDiscoverProxy = GetPrivateProfileIntW(L"Proxy", L"AutoDiscoverProxy", 0, path.c_str()) != 0;
        wchar_t chainD3d11Buf[MAX_PATH]{};
        GetPrivateProfileStringW(L"Proxy", L"ChainD3D11Dll", L"Auto", chainD3d11Buf, MAX_PATH, path.c_str());
        std::wstring chainD3d11Val(chainD3d11Buf);
        while (!chainD3d11Val.empty() && std::iswspace(chainD3d11Val.front())) chainD3d11Val.erase(chainD3d11Val.begin());
        while (!chainD3d11Val.empty() && std::iswspace(chainD3d11Val.back())) chainD3d11Val.pop_back();
        chainD3D11Dll = chainD3d11Val.empty() ? L"Auto" : std::move(chainD3d11Val);

        wchar_t edhmModeBuf[32]{};
        GetPrivateProfileStringW(L"HUD", L"EdhmCompatMode", L"Auto", edhmModeBuf, 32, path.c_str());
        std::string edhmModeUtf8;
        for (const wchar_t* pCh = edhmModeBuf; *pCh != L'\0'; ++pCh) {
            if (*pCh < 128) edhmModeUtf8.push_back(static_cast<char>(*pCh));
        }
        edhmCompatMode = static_cast<int>(mod_compat::parseEdhmCompatMode(edhmModeUtf8));
        structuralHudMatch = GetPrivateProfileIntW(L"HUD", L"StructuralHudMatch", 1, path.c_str()) != 0;
        {
            wchar_t customPsBuf[2048]{};
            GetPrivateProfileStringW(L"HUD", L"CustomPixelShaders", L"", customPsBuf, 2048, path.c_str());
            customHudPixelShaders.clear();
            for (const wchar_t* pCh = customPsBuf; *pCh != L'\0'; ++pCh) {
                if (*pCh < 128) customHudPixelShaders.push_back(static_cast<char>(*pCh));
            }
            wchar_t customVsBuf[2048]{};
            GetPrivateProfileStringW(L"HUD", L"CustomVertexShaders", L"", customVsBuf, 2048, path.c_str());
            customHudVertexShaders.clear();
            for (const wchar_t* pCh = customVsBuf; *pCh != L'\0'; ++pCh) {
                if (*pCh < 128) customHudVertexShaders.push_back(static_cast<char>(*pCh));
            }
            customHudAllowlist.pixelShaders = edhm_hud::parseHexShaderHashList(customHudPixelShaders);
            customHudAllowlist.vertexShaders = edhm_hud::parseHexShaderHashList(customHudVertexShaders);
        }

        loadingScreenDancer = GetPrivateProfileIntW(L"LoadingScreen", L"DancerEnabled", 1, path.c_str()) != 0;
        loadingScreenDancerSpin = GetPrivateProfileIntW(L"LoadingScreen", L"DancerSpin", 1, path.c_str()) != 0;
        loadingScreenDancerAllHolograms = GetPrivateProfileIntW(L"LoadingScreen", L"DancerAllHolograms", 0, path.c_str()) != 0;
        GetPrivateProfileStringW(L"LoadingScreen", L"DancerSpeed", L"1.0", buf, 64, path.c_str());
        loadingScreenDancerSpeed = static_cast<float>(_wtof(buf));
        if (!std::isfinite(loadingScreenDancerSpeed) || loadingScreenDancerSpeed < 0.1f || loadingScreenDancerSpeed > 5.0f) {
            loadingScreenDancerSpeed = 1.0f;
        }

        iniCameraTraceEnabled = GetPrivateProfileIntW(L"Diagnostics", L"CameraTrace", 0, path.c_str()) != 0;
        const int traceMaxFramesVal = static_cast<int>(
            GetPrivateProfileIntW(L"Diagnostics", L"CameraTraceMaxFrames", 300, path.c_str()));
        iniCameraTraceMaxFrames = static_cast<unsigned>(std::clamp(traceMaxFramesVal, 10, 1000));
        iniCameraTraceMvReadback = GetPrivateProfileIntW(L"Diagnostics", L"CameraTraceMvReadback", 0, path.c_str()) != 0;
        iniCameraTraceOnFootOnly = GetPrivateProfileIntW(L"Diagnostics", L"CameraTraceOnFootOnly", 1, path.c_str()) != 0;
        wchar_t jumpTrapBuf[32]{};
        GetPrivateProfileStringW(L"Diagnostics", L"JumpDebugTrap", L"0", jumpTrapBuf, 32, path.c_str());
        iniJumpDebugTrap = (_wcsicmp(jumpTrapBuf, L"1") == 0 || _wcsicmp(jumpTrapBuf, L"true") == 0);
        iniRuntimeRvaScan = GetPrivateProfileIntW(L"Diagnostics", L"RuntimeRvaScan", 1, path.c_str()) != 0;

        cameraTraceEnabled = iniCameraTraceEnabled;
        cameraTraceMaxFrames = iniCameraTraceMaxFrames;
        cameraTraceMvReadback = iniCameraTraceMvReadback;
        cameraTraceOnFootOnly = iniCameraTraceOnFootOnly;
        jumpDebugTrap = iniJumpDebugTrap;
        runtimeRvaScan = iniRuntimeRvaScan;

        auto applyBoolEnvOverride = [](const wchar_t* name, bool& target) {
            wchar_t envBuf[16]{};
            const DWORD envLen = GetEnvironmentVariableW(
                name, envBuf, static_cast<DWORD>(sizeof(envBuf) / sizeof(envBuf[0])));
            if (envLen == 1 && envBuf[0] == L'1') {
                target = true;
            } else if (envLen == 1 && envBuf[0] == L'0') {
                target = false;
            }
        };
        applyBoolEnvOverride(L"EDPE_CAMERA_TRACE", cameraTraceEnabled);
        applyBoolEnvOverride(L"EDPE_CAMERA_TRACE_MV", cameraTraceMvReadback);
        applyBoolEnvOverride(L"EDPE_CAMERA_TRACE_ON_FOOT_ONLY", cameraTraceOnFootOnly);
        applyBoolEnvOverride(L"EDPE_JUMP_DEBUG_TRAP", jumpDebugTrap);
        applyBoolEnvOverride(L"EDPE_RUNTIME_RVA_SCAN", runtimeRvaScan);

        discordRpcEnabled = GetPrivateProfileIntW(L"Discord", L"Enabled", 1, path.c_str()) != 0;
        discordRpcShowDetails = GetPrivateProfileIntW(L"Discord", L"ShowDetails", 0, path.c_str()) != 0;

        checkForUpdates = GetPrivateProfileIntW(L"Update", L"CheckForUpdates", 1, path.c_str()) != 0;
        const int vramHeadroom = static_cast<int>(GetPrivateProfileIntW(L"Linux", L"VramHeadroomMB", 0, path.c_str()));
        linuxVramHeadroomMB = static_cast<uint32_t>(std::clamp(vramHeadroom, 0, 65536));
        amdVendorFix = GetPrivateProfileIntW(L"Linux", L"AmdVendorFix", 1, path.c_str()) != 0;
        gameVramCap = GetPrivateProfileIntW(L"Memory", L"GameVramCap", 1, path.c_str()) != 0;
        wchar_t vramResBuf[64]{};
        GetPrivateProfileStringW(L"Memory", L"VramReserveMB", L"Auto", vramResBuf, 64, path.c_str());
        vramReserveMB = edpe::vram_cap::parseVramReserveMB(vramResBuf);
        engineThreadAffinity = std::clamp(
            static_cast<int>(GetPrivateProfileIntW(L"Engine", L"ThreadAffinity", 1, path.c_str())),
            0, 2);
        int nexusVal = GetPrivateProfileIntW(L"Update", L"Nexus", -1, path.c_str());
        if (nexusVal < 0) {
            nexusVal = GetPrivateProfileIntW(L"General", L"Nexus", 0, path.c_str());
        }
        distributionNexus = (nexusVal > 0);

        keybinds.resetToDefaults();
        for (size_t i = 0; i < kKeybindActionCount; ++i) {
            const auto action = static_cast<KeybindAction>(i);
            const auto& meta = keybindActionMeta(action);
            const std::wstring defStr = formatKeybindW(meta.defaultBind);
            wchar_t kbBuf[64]{};
            GetPrivateProfileStringW(L"Keybinds", meta.iniKeyW, defStr.c_str(), kbBuf, 64, path.c_str());
            const Keybind parsed = parseKeybind(std::wstring_view(kbBuf), meta.defaultBind, meta.allowUnbind);
            if (!keybinds.set(action, parsed)) {
                keybinds.reset(action);
            }
        }
    }

    void save() {
        saveTo(getIniPath());
    }

    std::string serializeIni() const {
        std::string out;
        out.reserve(2048);
        auto appendSection = [&](const char* name) {
            if (!out.empty()) out += "\r\n";
            out += '[';
            out += name;
            out += "]\r\n";
        };
        auto appendInt = [&](const char* key, int val) {
            char line[96]{};
            std::snprintf(line, sizeof(line), "%s=%d\r\n", key, val);
            out += line;
        };
        auto appendUInt = [&](const char* key, unsigned val) {
            char line[96]{};
            std::snprintf(line, sizeof(line), "%s=%u\r\n", key, val);
            out += line;
        };
        auto appendBool = [&](const char* key, bool val) {
            out += key;
            out += val ? "=1\r\n" : "=0\r\n";
        };
        auto appendFloat = [&](const char* key, const char* fmt, float val) {
            char valBuf[64]{};
            std::snprintf(valBuf, sizeof(valBuf), fmt, val);
            out += key;
            out += '=';
            out += valBuf;
            out += "\r\n";
        };
        auto appendWide = [&](const char* key, const wchar_t* val) {
            out += key;
            out += '=';
            if (val && val[0]) {
                const int needed = WideCharToMultiByte(CP_UTF8, 0, val, -1, nullptr, 0, nullptr, nullptr);
                if (needed > 1) {
                    std::string utf8(static_cast<size_t>(needed - 1), '\0');
                    WideCharToMultiByte(CP_UTF8, 0, val, -1, utf8.data(), needed, nullptr, nullptr);
                    out += utf8;
                }
            }
            out += "\r\n";
        };
        auto appendStr = [&](const char* key, const char* val) {
            out += key;
            out += '=';
            if (val && val[0]) {
                out += val;
            }
            out += "\r\n";
        };

        appendSection("Upscaler");
        appendInt("Backend", upscalerBackend);
        appendInt("Mode", upscaleMode);
        appendInt("Preset", dlssPreset);
        appendBool("AutoSyncEliteConfig", autoSyncEliteConfig);
        appendBool("PreserveNativeUi", preserveNativeUi);
        appendBool("PreserveCockpitHud", preserveCockpitHud);
        appendBool("BloomDither", bloomDither);
        appendBool("HdrInput", hdrInput);
        appendFloat("Sharpness", "%.2f", sharpness);
        appendFloat("FsrVelocityFactor", "%.2f", fsrVelocityFactor);
        appendFloat("MipLodBiasOffset", "%.2f", mipLodBiasOffset);

        appendSection("TAA");
        appendFloat("MinAlpha", "%.3f", taaMinAlpha);
        appendFloat("MaxAlpha", "%.2f", taaMaxAlpha);
        appendFloat("BaseGamma", "%.2f", taaBaseGamma);
        appendFloat("LockMaxGamma", "%.2f", taaLockMaxGamma);
        appendFloat("RcasSharpness", "%.2f", taaRcasSharpness);
        appendBool("ForceAniso16x", taaForceAniso16x);
        appendInt("DebugView", taaDebugView);

        appendSection("DittoSR");
        appendInt("Preset", dittoSrPreset);
        appendFloat("FrameWeight", "%.2f", dittoSrFrameWeight);
        appendFloat("Sharpness", "%.2f", dittoSrSharpness);
        appendInt("SharpenMode", dittoSrSharpenMode);
        appendFloat("AntiShimmer", "%.2f", dittoSrAntiShimmer);
        appendBool("History10Bit", dittoSrHistory10Bit);
        appendInt("DebugView", dittoSrDebugView);

        appendSection("FrameGeneration");
        appendInt("Backend", frameGenBackend);
        appendInt("Multiplier", frameGenMultiplier);
        appendBool("DynamicMfg", frameGenDynamicMfg);
        appendFloat("DynamicTargetFps", "%.1f", frameGenDynamicTargetFps);
        appendBool("ReflexBoost", frameGenReflexBoost);
        appendBool("DilateMvec", frameGenDilateMvec);
        appendInt("DlssgPreset", frameGenDlssgPreset);

        appendSection("DRS");
        appendBool("Enabled", drsEnabled);
        appendFloat("TargetFps", "%.1f", drsTargetFps);
        appendFloat("MinScale", "%.3f", drsMinScale);
        appendFloat("MaxScale", "%.3f", drsMaxScale);

        appendSection("FrameLimiter");
        appendFloat("GameFpsLimit", "%.1f", gameFpsLimit);
        appendBool("VrrAutoCap", frameLimiterVrrAutoCap);
        appendBool("StandDownOnLoading", frameLimiterStandDownOnLoading);

        appendSection("Latency");
        appendInt("Mode", latencyMode);
        appendBool("D3D11FlipModel", latencyD3d11FlipModel);
        appendBool("WaitableSwapChain", latencyWaitableSwapChain);
        appendUInt("FlipBufferCount", latencyFlipBufferCount);
        appendUInt("MaxFrameLatency", latencyMaxFrameLatency);
        appendBool("FlashIndicator", latencyFlashIndicator);

        appendSection("Display");
        appendBool("ForcePerMonitorDpi", displayForcePerMonitorDpi);

        appendSection("Jitter");
        appendBool("Enabled", jitterEnabled);
        appendBool("InvertX", jitterInvertX);
        appendBool("InvertY", jitterInvertY);
        appendBool("SwapXY", jitterSwapXY);
        appendFloat("Scale", "%.2f", jitterScale);
        appendUInt("PhaseCount", jitterPhaseCount);
        appendWide("Mode", jitterModeToString(jitterMode));
        appendBool("LogEnabled", jitterLogEnabled);
        appendUInt("LogInterval", jitterLogInterval);
        appendUInt("LogFlushMs", jitterLogFlushMs);
        appendBool("DebugView", jitterDebugView);
        appendFloat("DebugSensitivity", "%.2f", jitterDebugSensitivity);
        appendFloat("DebugThreshold", "%.3f", jitterDebugThreshold);
        appendInt("DebugMode", jitterDebugMode);

        appendSection("HUD");
        appendBool("DebugView", hudDebugView);
        appendFloat("DebugOpacity", "%.2f", hudDebugOpacity);
        appendFloat("DebugThreshold", "%.3f", hudDebugThreshold);
        appendInt("DebugMode", hudDebugMode);
        appendBool("IsolateWeaponsFire", isolateWeaponsFire);
        appendStr("EdhmCompatMode", mod_compat::edhmCompatModeToString(static_cast<mod_compat::EdhmCompatMode>(edhmCompatMode)));
        appendBool("StructuralHudMatch", structuralHudMatch);
        if (!customHudPixelShaders.empty()) {
            appendStr("CustomPixelShaders", customHudPixelShaders.c_str());
        }
        if (!customHudVertexShaders.empty()) {
            appendStr("CustomVertexShaders", customHudVertexShaders.c_str());
        }

        appendSection("Motion");
        appendBool("ZeroMotion", zeroMotionVectors);
        appendBool("InvertX", motionInvertX);
        appendBool("InvertY", motionInvertY);
        appendFloat("Scale", "%.2f", motionScale);
        appendBool("ResidualFlow", residualFlowEnabled);
        appendBool("StationMotion", stationMotionEnabled);
        appendBool("SkinnedMotionClone", skinnedMotionCloneEnabled);
        appendBool("EmissiveReactive", emissiveReactiveEnabled);
        appendFloat("EmissiveReactiveScale", "%.2f", emissiveReactiveScale);

        appendSection("GBuffer");
        appendBool("ReactiveMask", gbufferReactiveMaskEnabled);
        appendFloat("ReactiveStrength", "%.2f", gbufferReactiveMaskStrength);
        appendBool("GeometricSpecularAA", gbufferSpecularAaEnabled);
        appendFloat("SpecularAaStrength", "%.2f", gbufferSpecularAaStrength);

        appendSection("NeuralRendering");
        appendBool("Enabled", neuralRenderingEnabled);
        appendWide("LibraryPath", neuralRenderingLibraryPath.c_str());
        appendInt("HookPoint", neuralRenderingHookPoint);
        appendInt("DetailStability", neuralRenderingDetailStability);
        appendInt("Style", neuralRenderingStyle);
        appendInt("Preset", neuralRenderingPreset);
        appendFloat("Intensity", "%.2f", neuralRenderingIntensity);
        appendFloat("LocalStructure", "%.2f", neuralRenderingLocalStructure);
        appendFloat("LocalTone", "%.2f", neuralRenderingLocalTone);

        appendSection("Optimizations");
        appendBool("OptimizedStations", optimizedStationsEnabled);
        appendBool("OptimizedStationSunShadows", optimizedStationSunShadowsEnabled);
        appendBool("StateFilter", stateFilterEnabled);
        appendBool("StateFilterCb", stateFilterCbEnabled);
        appendBool("StateFilterSrv", stateFilterSrvEnabled);
        appendBool("StateFilterNullSrvTrim", stateFilterNullSrvTrimEnabled);
        appendBool("DeferredLightCulling", deferredLightCullingEnabled);
        appendBool("FastVolumetricSpots", fastVolumetricSpotsEnabled);
        appendBool("FastSsao", fastSsaoEnabled);
        appendBool("FastClusteredIbl", fastClusteredIblEnabled);
        appendBool("FastRingVolumetrics", fastRingVolumetricsEnabled);
        appendBool("FastCockpitGlass", fastCockpitGlassEnabled);
        appendBool("AmortizeSunShadowC2", amortizeSunShadowC2Enabled);
        appendBool("TransientSurfacePool", transientSurfacePoolEnabled);
        appendBool("CbUploadCache", cbUploadCacheEnabled);
        appendBool("LocalizedUiScissor", localizedUiScissorEnabled);
        appendBool("RenderScaleGuardrails", renderScaleGuardrailsEnabled);
        appendBool("DisableSupercruiseDust", disableSupercruiseDust);
        appendBool("DisableNormalSpaceDust", disableNormalSpaceDust);

        appendSection("Quality");
        appendInt("ShadowAtlasPrecision", std::clamp(shadowAtlasPrecision, 0, 2));

        appendSection("Overlay");
        appendBool("ShowPerfOverlay", showPerfOverlay);
        appendBool("CaptureOverlayInComparison", captureOverlayInComparison);
        appendBool("EnableProfiler", enableProfiler);
        appendInt("Corner", perfOverlayCorner);
        appendFloat("Scale", "%.2f", perfOverlayScale);
        appendFloat("UiScale", "%.2f", uiScale);
        appendFloat("PosX", "%.1f", perfOverlayPosX);
        appendFloat("PosY", "%.1f", perfOverlayPosY);
        appendFloat("MenuPosX", "%.1f", menuPosX);
        appendFloat("MenuPosY", "%.1f", menuPosY);
        appendFloat("MenuWidth", "%.1f", menuWidth);
        appendFloat("MenuHeight", "%.1f", menuHeight);
        appendBool("DEV", devMode);
        if (devMode || !devDumpShaders.empty()) {
            out += "DumpShaders=";
            out += devDumpShaders;
            out += "\r\n";
        }

        auto appendHexRgb = [&](const char* key, uint32_t rgb) {
            char line[96]{};
            std::snprintf(line, sizeof(line), "%s=%06X\r\n", key, rgb & 0xFFFFFFu);
            out += line;
        };
        appendSection("Appearance");
        appendInt("Preset", uiPreset);
        appendInt("ColorTheme", uiColorTheme);
        appendInt("ColorMode", uiColorMode);
        appendBool("CustomColors", uiCustomColors);
        appendHexRgb("MenuAccentRgb", uiMenuAccentRgb);
        appendHexRgb("MenuBgRgb", uiMenuBgRgb);
        appendInt("MenuAlpha", uiMenuAlpha);
        appendHexRgb("HudAccentRgb", uiHudAccentRgb);
        appendHexRgb("HudBgRgb", uiHudBgRgb);
        appendInt("HudAlpha", uiHudAlpha);
        appendBool("FrostEnabled", uiFrostEnabled);
        appendInt("FrostBlurRadius", uiFrostBlurRadius);
        appendInt("MenuLayout", uiMenuLayout);
        appendInt("MenuFixed", uiMenuFixed);
        appendInt("MenuRightSide", uiMenuRightSide);
        appendInt("MenuShape", uiMenuShape);
        appendInt("MenuRadius", uiMenuRadius);
        appendInt("MenuBorder", uiMenuBorder);
        appendInt("MenuFont", uiMenuFont);
        appendInt("MenuCardStyle", uiMenuCardStyle);
        appendInt("MenuScanlines", uiMenuScanlines);
        appendInt("MenuSwitches", uiMenuSwitches);
        appendInt("HudLayout", uiHudLayout);
        appendInt("HudShape", uiHudShape);
        appendInt("HudRadius", uiHudRadius);
        appendInt("HudBorder", uiHudBorder);
        appendInt("HudFont", uiHudFont);
        appendInt("HudScanlines", uiHudScanlines);
        appendInt("HudModHeader", uiHudModHeader);
        appendInt("HudModFt", uiHudModFt);
        appendInt("HudModGraph", uiHudModGraph);
        appendInt("HudModSpecs", uiHudModSpecs);
        appendInt("HudModMeters", uiHudModMeters);

        appendSection("Pipeline");
        appendBool("DebugView", debugViewActive);
        appendWide("MapBounceMode", mapBounceModeToString(mapBounceMode));

        appendSection("RenderDoc");
        appendBool("EnableAnnotations", renderDocAnnotations);
        appendBool("ForceAnnotations", renderDocForceAnnotations);

        appendSection("Input");
        appendBool("WrapDirectInputMouse", wrapDirectInputMouse);
        appendBool("WrapDirectInputKeyboard", wrapDirectInputKeyboard);

        appendSection("Proxy");
        appendWide("ChainDxgiDll", chainDxgiDll.c_str());
        appendBool("ReShadeDisableLoadingCheck", reShadeDisableLoadingCheck);
        appendWide("ChainD3D11Dll", chainD3D11Dll.c_str());
        appendBool("AutoDiscoverProxy", autoDiscoverProxy);

        appendSection("LoadingScreen");
        appendBool("DancerEnabled", loadingScreenDancer);
        appendBool("DancerSpin", loadingScreenDancerSpin);
        appendBool("DancerAllHolograms", loadingScreenDancerAllHolograms);
        appendFloat("DancerSpeed", "%.2f", loadingScreenDancerSpeed);

        if (iniCameraTraceEnabled != false ||
            iniCameraTraceMaxFrames != 300u ||
            iniCameraTraceMvReadback != false ||
            iniCameraTraceOnFootOnly != true ||
            iniJumpDebugTrap != false ||
            iniRuntimeRvaScan != true) {
            appendSection("Diagnostics");
            appendBool("CameraTrace", iniCameraTraceEnabled);
            appendUInt("CameraTraceMaxFrames", iniCameraTraceMaxFrames);
            appendBool("CameraTraceMvReadback", iniCameraTraceMvReadback);
            appendBool("CameraTraceOnFootOnly", iniCameraTraceOnFootOnly);
            appendBool("JumpDebugTrap", iniJumpDebugTrap);
            appendBool("RuntimeRvaScan", iniRuntimeRvaScan);
        }

        appendSection("Discord");
        appendBool("Enabled", discordRpcEnabled);
        appendBool("ShowDetails", discordRpcShowDetails);

        appendSection("Linux");
        appendUInt("VramHeadroomMB", linuxVramHeadroomMB);
        appendBool("AmdVendorFix", amdVendorFix);

        appendSection("Memory");
        appendBool("GameVramCap", gameVramCap);
        if (vramReserveMB == 0u) {
            appendStr("VramReserveMB", "Auto");
        } else {
            appendUInt("VramReserveMB", vramReserveMB);
        }

        appendSection("Engine");
        appendInt("ThreadAffinity", std::clamp(engineThreadAffinity, 0, 2));

        appendSection("Update");
        appendBool("CheckForUpdates", checkForUpdates);
        appendBool("Nexus", distributionNexus);

        appendSection("Keybinds");
        appendStr("ToggleMenu", formatKeybind(keybinds.get(KeybindAction::ToggleMenu)).c_str());
        appendStr("TogglePerfHud", formatKeybind(keybinds.get(KeybindAction::TogglePerfHud)).c_str());
        appendStr("OpenUpdatePage", formatKeybind(keybinds.get(KeybindAction::OpenUpdatePage)).c_str());
        if (devMode || !keybinds.isDefault(KeybindAction::ToggleJitterRecord)) {
            appendStr("ToggleJitterRecord", formatKeybind(keybinds.get(KeybindAction::ToggleJitterRecord)).c_str());
        }
        if (devMode || iniJumpDebugTrap || !keybinds.isDefault(KeybindAction::JumpTrapManualDump)) {
            appendStr("JumpTrapDump", formatKeybind(keybinds.get(KeybindAction::JumpTrapManualDump)).c_str());
        }

        return out;
    }

    bool saveTo(const std::wstring& path) {
        if (path.empty()) return false;
        Profiler::instance().setEnabled(isProfilerEnabled());
        RenderDocBridge::instance().setAnnotationsEnabled(renderDocAnnotations);
        return writeFileAtomic(path, serializeIni());
    }

    static float getTargetSsaaMultiplier(int backend, int mode) {
        if (backend == 0 || backend == 3 || backend == 4 || mode <= 1) return 1.000000f;
        switch (mode) {
        case 2: return 0.666667f; // Quality (66.7%)
        case 3: return 0.580000f; // Balanced (58.0%)
        case 4: return 0.500000f; // Performance (50.0%)
        case 5: return 0.333333f; // Ultra Performance (33.3%)
        default: return 1.000000f;
        }
    }

    static bool parseEliteCustomConfigVersion(const std::wstring& filename, std::vector<uint32_t>& outVersion) {
        outVersion.clear();
        std::wstring lower = filename;
        for (auto& ch : lower) ch = static_cast<wchar_t>(towlower(ch));

        constexpr wchar_t kPrefix[] = L"custom.";
        constexpr wchar_t kSuffix[] = L".fxcfg";
        constexpr size_t kPrefixLen = (sizeof(kPrefix) / sizeof(kPrefix[0])) - 1;
        constexpr size_t kSuffixLen = (sizeof(kSuffix) / sizeof(kSuffix[0])) - 1;
        if (lower.size() <= kPrefixLen + kSuffixLen) return false;
        if (lower.compare(0, kPrefixLen, kPrefix) != 0) return false;
        if (lower.compare(lower.size() - kSuffixLen, kSuffixLen, kSuffix) != 0) return false;

        const std::wstring verStr = lower.substr(kPrefixLen, lower.size() - kPrefixLen - kSuffixLen);
        size_t pos = 0;
        while (pos <= verStr.size()) {
            const size_t dot = verStr.find(L'.', pos);
            const size_t end = (dot == std::wstring::npos) ? verStr.size() : dot;
            if (end == pos) {
                outVersion.clear();
                return false;
            }
            uint64_t val = 0;
            for (size_t i = pos; i < end; ++i) {
                const wchar_t ch = verStr[i];
                if (ch < L'0' || ch > L'9') {
                    outVersion.clear();
                    return false;
                }
                val = val * 10u + static_cast<uint64_t>(ch - L'0');
                if (val > (std::numeric_limits<uint32_t>::max)()) {
                    outVersion.clear();
                    return false;
                }
            }
            outVersion.push_back(static_cast<uint32_t>(val));
            if (dot == std::wstring::npos) break;
            pos = dot + 1;
        }
        return !outVersion.empty();
    }

    static std::filesystem::path resolveEliteGraphicsConfigPathInDir(const std::filesystem::path& gfxDir) {
        return findLatestCustomFxcfg(gfxDir);
    }

    static std::filesystem::path resolveEliteGraphicsConfigPath() {
        wchar_t localAppData[MAX_PATH]{};
        const DWORD envLen = GetEnvironmentVariableW(L"LOCALAPPDATA", localAppData, MAX_PATH);
        if (!envLen || envLen >= MAX_PATH) return {};

        std::filesystem::path gfxDir = std::filesystem::path(localAppData) /
            L"Frontier Developments" / L"Elite Dangerous" / L"Options" / L"Graphics";
        return resolveEliteGraphicsConfigPathInDir(gfxDir);
    }

    static float parseEliteSsaaMultiplierXml(const std::string& content) {
        constexpr char kOpenTag[] = "<SSAAMultiplier>";
        constexpr char kCloseTag[] = "</SSAAMultiplier>";
        const size_t start = content.find(kOpenTag);
        if (start == std::string::npos) return 0.0f;
        const size_t valStart = start + sizeof(kOpenTag) - 1;
        const size_t end = content.find(kCloseTag, valStart);
        if (end == std::string::npos || end <= valStart) return 0.0f;
        const std::string numStr = content.substr(valStart, end - valStart);
        char* parseEnd = nullptr;
        const float val = std::strtof(numStr.c_str(), &parseEnd);
        if (parseEnd == numStr.c_str() || !std::isfinite(val) || val <= 0.0f || val > 4.0f) {
            return 0.0f;
        }
        return val;
    }

    struct EliteGraphicsWarnings {
        int aaMode = 0;                 // 0 = Off, >0 = FXAA/SMAA active in Elite .fxcfg
        bool terrainCheckerboard = false;
        int aoQuality = -1;             // -1 = unknown, 0 = Off, 1 = Low (0.25x), 2 = Medium (0.5x), 3 = High (1.0x)
        float ssaaMultiplier = 0.0f;    // 0 = unknown, <1.0 = downscaled internal render resolution
    };

    static int parseEliteAaModeXml(const std::string& content) {
        constexpr char kOpenTag[] = "<AAMode>";
        constexpr char kCloseTag[] = "</AAMode>";
        const size_t start = content.find(kOpenTag);
        if (start == std::string::npos) return 0;
        const size_t valStart = start + sizeof(kOpenTag) - 1;
        const size_t end = content.find(kCloseTag, valStart);
        if (end == std::string::npos || end <= valStart) return 0;
        const std::string numStr = content.substr(valStart, end - valStart);
        char* parseEnd = nullptr;
        const long val = std::strtol(numStr.c_str(), &parseEnd, 10);
        if (parseEnd == numStr.c_str() || val < 0 || val > 16) return 0;
        return static_cast<int>(val);
    }

    static bool parseEliteTerrainCheckerboardXml(const std::string& content) {
        constexpr char kOpenTag[] = "<TerrainCheckerboardRenderingEnabled>";
        constexpr char kCloseTag[] = "</TerrainCheckerboardRenderingEnabled>";
        const size_t start = content.find(kOpenTag);
        if (start == std::string::npos) return false;
        const size_t valStart = start + sizeof(kOpenTag) - 1;
        const size_t end = content.find(kCloseTag, valStart);
        if (end == std::string::npos || end <= valStart) return false;
        std::string val = content.substr(valStart, end - valStart);
        while (!val.empty() && (val.front() == ' ' || val.front() == '\t' || val.front() == '\r' || val.front() == '\n')) val.erase(val.begin());
        while (!val.empty() && (val.back() == ' ' || val.back() == '\t' || val.back() == '\r' || val.back() == '\n')) val.pop_back();
        for (char& ch : val) {
            if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch - 'A' + 'a');
        }
        return (val == "true" || val == "1");
    }

    static int parseEliteAoQualityXml(const std::string& content) {
        constexpr char kOpenTag[] = "<AOQuality>";
        constexpr char kCloseTag[] = "</AOQuality>";
        const size_t start = content.find(kOpenTag);
        if (start == std::string::npos) return -1;
        const size_t valStart = start + sizeof(kOpenTag) - 1;
        const size_t end = content.find(kCloseTag, valStart);
        if (end == std::string::npos || end <= valStart) return -1;
        std::string numStr = content.substr(valStart, end - valStart);
        while (!numStr.empty() && (numStr.front() == ' ' || numStr.front() == '\t' || numStr.front() == '\r' || numStr.front() == '\n')) numStr.erase(numStr.begin());
        while (!numStr.empty() && (numStr.back() == ' ' || numStr.back() == '\t' || numStr.back() == '\r' || numStr.back() == '\n')) numStr.pop_back();
        if (numStr.empty()) return -1;
        char* parseEnd = nullptr;
        const long val = std::strtol(numStr.c_str(), &parseEnd, 10);
        if (parseEnd != numStr.c_str() + numStr.size() || val < 0 || val > 3) return -1;
        return static_cast<int>(val);
    }

    static EliteGraphicsWarnings readEliteGraphicsWarnings() {
        static ULONGLONG s_lastCheckTick = 0;
        static std::filesystem::path s_gfxDir;
        static std::filesystem::path s_cachedCfgPath;
        static FILETIME s_lastWriteTime{};
        static DWORD s_lastFileSize = 0;
        static bool s_hasReadOnce = false;
        static EliteGraphicsWarnings s_cached{};
        const ULONGLONG now = GetTickCount64();
        if (s_lastCheckTick != 0 && (now - s_lastCheckTick) < 5000ull) {
            return s_cached;
        }
        s_lastCheckTick = now;
        if (!edpe::isRunningInEliteProcess()) {
            s_cached = {};
            return s_cached;
        }
        if (s_gfxDir.empty()) {
            wchar_t localAppData[MAX_PATH]{};
            const DWORD envLen = GetEnvironmentVariableW(L"LOCALAPPDATA", localAppData, MAX_PATH);
            if (!envLen || envLen >= MAX_PATH) {
                s_cached = {};
                return s_cached;
            }
            s_gfxDir = std::filesystem::path(localAppData) /
                L"Frontier Developments" / L"Elite Dangerous" / L"Options" / L"Graphics";
        }

        WIN32_FILE_ATTRIBUTE_DATA attr{};
        bool haveAttr = false;
        if (!s_cachedCfgPath.empty()) {
            if (GetFileAttributesExW(s_cachedCfgPath.c_str(), GetFileExInfoStandard, &attr)) {
                haveAttr = true;
                if (s_hasReadOnce &&
                    attr.ftLastWriteTime.dwLowDateTime == s_lastWriteTime.dwLowDateTime &&
                    attr.ftLastWriteTime.dwHighDateTime == s_lastWriteTime.dwHighDateTime &&
                    attr.nFileSizeLow == s_lastFileSize) {
                    return s_cached;
                }
            } else {
                s_cachedCfgPath.clear();
            }
        }
        if (s_cachedCfgPath.empty()) {
            s_cachedCfgPath = resolveEliteGraphicsConfigPathInDir(s_gfxDir);
            if (s_cachedCfgPath.empty()) {
                s_cached = {};
                s_hasReadOnce = false;
                return s_cached;
            }
            if (GetFileAttributesExW(s_cachedCfgPath.c_str(), GetFileExInfoStandard, &attr)) {
                haveAttr = true;
                if (s_hasReadOnce &&
                    attr.ftLastWriteTime.dwLowDateTime == s_lastWriteTime.dwLowDateTime &&
                    attr.ftLastWriteTime.dwHighDateTime == s_lastWriteTime.dwHighDateTime &&
                    attr.nFileSizeLow == s_lastFileSize) {
                    return s_cached;
                }
            }
        }

        std::ifstream inFile(s_cachedCfgPath, std::ios::binary);
        if (!inFile) {
            s_cached = {};
            return s_cached;
        }
        std::string content((std::istreambuf_iterator<char>(inFile)), std::istreambuf_iterator<char>());
        s_cached = {};
        s_cached.aaMode = parseEliteAaModeXml(content);
        s_cached.terrainCheckerboard = parseEliteTerrainCheckerboardXml(content);
        s_cached.aoQuality = parseEliteAoQualityXml(content);
        s_cached.ssaaMultiplier = parseEliteSsaaMultiplierXml(content);
        if (haveAttr) {
            s_lastWriteTime = attr.ftLastWriteTime;
            s_lastFileSize = attr.nFileSizeLow;
            s_hasReadOnce = true;
        }
        return s_cached;
    }

    static float readEliteSsaaMultiplier() {
        if (!edpe::isRunningInEliteProcess()) return 0.0f;
        const std::filesystem::path cfgPath = resolveEliteGraphicsConfigPath();
        if (cfgPath.empty()) return 0.0f;
        std::ifstream inFile(cfgPath, std::ios::binary);
        if (!inFile) return 0.0f;
        std::string content((std::istreambuf_iterator<char>(inFile)), std::istreambuf_iterator<char>());
        return parseEliteSsaaMultiplierXml(content);
    }

    struct EliteDisplaySettings {
        uint32_t screenWidth = 0;
        uint32_t screenHeight = 0;
        int fullScreen = -1; // 0=Windowed, 1=Exclusive Fullscreen, 2=Borderless, -1=unknown
        bool valid = false;
    };

    static std::filesystem::path resolveEliteDisplaySettingsPath() {
        wchar_t localAppData[MAX_PATH]{};
        const DWORD envLen = GetEnvironmentVariableW(L"LOCALAPPDATA", localAppData, MAX_PATH);
        if (!envLen || envLen >= MAX_PATH) return {};

        return std::filesystem::path(localAppData) /
            L"Frontier Developments" / L"Elite Dangerous" / L"Options" / L"Graphics" / L"DisplaySettings.xml";
    }

    static EliteDisplaySettings parseEliteDisplaySettingsXml(const std::string& content) {
        auto parseIntTag = [&](const char* openTag, const char* closeTag, long minVal, long maxVal, long& outVal) -> bool {
            const size_t start = content.find(openTag);
            if (start == std::string::npos) return false;
            const size_t valStart = start + std::strlen(openTag);
            const size_t end = content.find(closeTag, valStart);
            if (end == std::string::npos || end <= valStart) return false;
            const std::string numStr = content.substr(valStart, end - valStart);
            char* parseEnd = nullptr;
            const long val = std::strtol(numStr.c_str(), &parseEnd, 10);
            if (parseEnd == numStr.c_str() || val < minVal || val > maxVal) return false;
            outVal = val;
            return true;
        };

        EliteDisplaySettings out{};
        long w = 0;
        long h = 0;
        if (parseIntTag("<ScreenWidth>", "</ScreenWidth>", 320, 7680, w) &&
            parseIntTag("<ScreenHeight>", "</ScreenHeight>", 240, 4320, h)) {
            out.screenWidth = static_cast<uint32_t>(w);
            out.screenHeight = static_cast<uint32_t>(h);
            out.valid = true;
        }
        long fs = -1;
        if (parseIntTag("<FullScreen>", "</FullScreen>", 0, 2, fs)) {
            out.fullScreen = static_cast<int>(fs);
        }
        return out;
    }

    static EliteDisplaySettings readEliteDisplaySettings(bool forceRefresh = false) {
        if (!edpe::isRunningInEliteProcess()) return {};

        static ULONGLONG s_lastCheckTick = 0;
        static FILETIME s_lastWriteTime{};
        static DWORD s_lastFileSize = 0;
        static bool s_hasReadOnce = false;
        static EliteDisplaySettings s_cached{};

        const ULONGLONG now = GetTickCount64();
        if (!forceRefresh && s_lastCheckTick != 0 && (now - s_lastCheckTick) < 250ull) {
            return s_cached;
        }
        s_lastCheckTick = now;

        static const std::filesystem::path s_dispPath = resolveEliteDisplaySettingsPath();
        if (s_dispPath.empty()) return s_cached;

        WIN32_FILE_ATTRIBUTE_DATA attr{};
        if (GetFileAttributesExW(s_dispPath.c_str(), GetFileExInfoStandard, &attr)) {
            if (s_hasReadOnce &&
                attr.ftLastWriteTime.dwLowDateTime == s_lastWriteTime.dwLowDateTime &&
                attr.ftLastWriteTime.dwHighDateTime == s_lastWriteTime.dwHighDateTime &&
                attr.nFileSizeLow == s_lastFileSize) {
                return s_cached;
            }
            s_lastWriteTime = attr.ftLastWriteTime;
            s_lastFileSize = attr.nFileSizeLow;
        }

        std::ifstream inFile(s_dispPath, std::ios::binary);
        if (!inFile) return s_cached;
        std::string content((std::istreambuf_iterator<char>(inFile)), std::istreambuf_iterator<char>());
        s_cached = parseEliteDisplaySettingsXml(content);
        s_hasReadOnce = true;
        return s_cached;
    }

    static float computeEffectiveMipLodBias(int backend, int mode, float eliteSsaaMultiplier, float userOffset) {
        if (backend == 0) return 0.0f;
        const float ratio = (std::isfinite(eliteSsaaMultiplier) && eliteSsaaMultiplier > 0.0f && eliteSsaaMultiplier < 1.0f)
            ? eliteSsaaMultiplier
            : getTargetSsaaMultiplier(backend, mode);
        const float baseBias = (ratio > 0.0f && ratio < 1.0f) ? std::log2(ratio) : 0.0f;
        const float cleanOffset = std::isfinite(userOffset) ? std::clamp(userOffset, -2.0f, 2.0f) : 0.0f;
        return std::clamp(baseBias + cleanOffset, -3.0f, 2.0f);
    }

    bool isRunningInEliteProcess() const {
        return edpe::isRunningInEliteProcess();
    }

    // Applies EDPE's startup sync rules to Elite Dangerous's Custom.*.fxcfg XML content.
    // Returns true if content was modified.
    // - When upscalerBackend == 0 (Bypass), never modifies Elite's config.
    // - When upscalerBackend != 0, always disables Cobra's internal FSR1/CAS (<UpscalingQuality>)
    //   and post-process AA (<AAMode>) across all modes including Native AA (mode 0/1) so they do
    //   not conflict with EDPE temporal reconstruction.
    // - Only overwrites <SSAAMultiplier> when an explicit sub-native mode (target < 1.0) is set;
    //   when mode <= 1 (default/unset or Native AA), preserves the user's in-game Supersampling so
    //   EDPE does not reset it back to 1.000000 on every launch.
    static bool applyEliteGraphicsConfigSyncXml(std::string& content, int backend, int mode) {
        if (backend == 0 || content.empty()) return false;

        bool modified = false;
        auto replaceTag = [&](const char* openTag, const char* closeTag, const char* newFullTag) {
            const size_t start = content.find(openTag);
            if (start == std::string::npos) return;
            const size_t end = content.find(closeTag, start);
            if (end == std::string::npos) return;
            const size_t fullLen = (end - start) + std::strlen(closeTag);
            if (content.compare(start, fullLen, newFullTag) != 0) {
                content.replace(start, fullLen, newFullTag);
                modified = true;
            }
        };

        const float mult = getTargetSsaaMultiplier(backend, mode);
        if (mult < 1.0f) {
            char ssaaTag[64]{};
            std::snprintf(ssaaTag, sizeof(ssaaTag), "<SSAAMultiplier>%.6f</SSAAMultiplier>", mult);
            replaceTag("<SSAAMultiplier>", "</SSAAMultiplier>", ssaaTag);
        }

        // Ensure Cobra's internal FSR1/CAS upscaler and SMAA/FXAA are off whenever EDPE reconstructs.
        replaceTag("<UpscalingQuality>", "</UpscalingQuality>", "<UpscalingQuality>0</UpscalingQuality>");
        replaceTag("<AAMode>", "</AAMode>", "<AAMode>0</AAMode>");

        return modified;
    }

    // Synchronizes Elite Dangerous's Custom.*.fxcfg with the active EDPE upscaler configuration.
    bool syncEliteGraphicsConfig(std::wstring* outSyncedFilename = nullptr) const {
        if (outSyncedFilename) outSyncedFilename->clear();
        if (!autoSyncEliteConfig || upscalerBackend == 0 || !isRunningInEliteProcess()) return false;

        const std::filesystem::path cfgPath = resolveEliteGraphicsConfigPath();
        if (cfgPath.empty()) return false;
        if (outSyncedFilename) *outSyncedFilename = cfgPath.filename().wstring();

        std::ifstream inFile(cfgPath, std::ios::binary);
        if (!inFile) return false;
        std::string content((std::istreambuf_iterator<char>(inFile)), std::istreambuf_iterator<char>());
        inFile.close();
        if (content.empty()) return false;

        if (!applyEliteGraphicsConfigSyncXml(content, upscalerBackend, upscaleMode)) return true;

        return writeFileAtomic(cfgPath, content);
    }

    std::wstring getIniPath() const {
        wchar_t modulePath[MAX_PATH]{};
        const DWORD len = GetModuleFileNameW(nullptr, modulePath, MAX_PATH);
        if (!len || len >= MAX_PATH) return L"edpe.ini";
        std::filesystem::path p(modulePath);
        return (p.parent_path() / L"edpe.ini").wstring();
    }

    int upscalerBackend = 0;
    int upscaleMode = 0;
    int dlssPreset = 0; // 0=Auto(K), 5=E(CNN Fast), 10=J, 11=K, 12=L, 13=M
    float sharpness = 0.0f;
    float fsrVelocityFactor = 0.50f;
    float mipLodBiasOffset = 0.0f;
    float taaMinAlpha = 0.045f;
    float taaMaxAlpha = 0.25f;
    float taaBaseGamma = 1.25f;
    float taaLockMaxGamma = 2.25f;
    float taaRcasSharpness = 0.30f;
    bool taaForceAniso16x = true;
    int taaDebugView = 0; // 0=Off, 1=Disocclusion, 2=ThinFeatureLock, 3=LumaInstability, 4=SampleCount
    int dittoSrPreset = 0; // 0=Stability, 1=Default (DittoSR), 2=Motion
    float dittoSrFrameWeight = 1.0f;
    float dittoSrSharpness = 0.60f;
    int dittoSrSharpenMode = 0; // 0=CAS, 1=RCAS, 2=Off
    float dittoSrAntiShimmer = -1.0f; // <0=Auto, 0=Off, 0..0.90=manual
    bool dittoSrHistory10Bit = false;
    int dittoSrDebugView = 0; // 0=Off, 1=Motion, 2=NewFrameShare, 3=Stability, 4=ClipCutConf
    bool autoSyncEliteConfig = true;
    bool preserveNativeUi = true;
    bool preserveCockpitHud = true;
    bool bloomDither = true;
    bool hdrInput = false;

    int frameGenBackend = 0; // 0=Off, 1=AMD FSR FG, 2=NVIDIA DLSS-G
    int frameGenMultiplier = 2; // 2..4 (clamped by backend capability)
    bool frameGenDynamicMfg = false;
    float frameGenDynamicTargetFps = 0.0f;
    bool frameGenReflexBoost = false;
    bool frameGenDilateMvec = false;
    int frameGenDlssgPreset = 3; // 1=Preset A (Standard), 2=Preset B (UI Recomposition), 3=Preset C (FG Lite - Default)

    float gameFpsLimit = 0.0f;
    bool frameLimiterVrrAutoCap = false;
    bool frameLimiterStandDownOnLoading = true;

    static bool defaultD3d11FlipModelEnabled() {
        return isCurrentSystemD3d11FlipSupported(
            isRunningUnderWine(), GetModuleHandleW(L"renderdoc.dll") != nullptr);
    }

    int latencyMode = 0; // 0=Off, 1=On, 2=On+Boost
    bool latencyD3d11FlipModel = defaultD3d11FlipModelEnabled();
    bool latencyWaitableSwapChain = false;
    unsigned latencyFlipBufferCount = 2;
    unsigned latencyMaxFrameLatency = 0;
    bool latencyFlashIndicator = false;
    bool displayForcePerMonitorDpi = true;

    static int parseJitterModeString(const wchar_t* s) {
        if (!s || !s[0]) return 0;
        if (_wcsicmp(s, L"d3d11") == 0 || wcscmp(s, L"1") == 0) return 1;
        if (_wcsicmp(s, L"upstream") == 0 || wcscmp(s, L"2") == 0) return 2;
        return 0; // auto
    }

    static const wchar_t* jitterModeToString(int mode) {
        switch (mode) {
        case 1: return L"d3d11";
        case 2: return L"upstream";
        default: return L"auto";
        }
    }

    bool jitterEnabled = true;
    bool jitterInvertX = false;
    bool jitterInvertY = false;
    bool jitterSwapXY = false;
    float jitterScale = 1.0f;
    unsigned jitterPhaseCount = 8;
    int jitterMode = 0; // 0=auto (upstream->d3d11 fallback), 1=d3d11, 2=upstream
    bool jitterLogEnabled = false;
    unsigned jitterLogInterval = 10;
    unsigned jitterLogFlushMs = 1000;

    bool jitterDebugView = false;
    float jitterDebugSensitivity = 1.5f;
    float jitterDebugThreshold = 0.02f;
    int jitterDebugMode = 0;

    bool hudDebugView = false;
    float hudDebugOpacity = 1.0f;
    float hudDebugThreshold = 0.02f;
    int hudDebugMode = 0;
    bool isolateWeaponsFire = true;

    bool zeroMotionVectors = false;
    bool motionInvertX = false;
    bool motionInvertY = false;
    float motionScale = 1.0f;
    bool residualFlowEnabled = false;
    bool stationMotionEnabled = true;
    bool skinnedMotionCloneEnabled = false;
    bool optimizedStationsEnabled = true;
    bool optimizedStationSunShadowsEnabled = true;
    bool stateFilterEnabled = true;
    bool stateFilterCbEnabled = true;
    bool stateFilterSrvEnabled = true;
    bool stateFilterNullSrvTrimEnabled = true;
    bool deferredLightCullingEnabled = true;
    bool fastVolumetricSpotsEnabled = true;
    bool fastSsaoEnabled = true;
    bool fastClusteredIblEnabled = true;
    bool fastRingVolumetricsEnabled = true;
    bool fastCockpitGlassEnabled = true;
    bool amortizeSunShadowC2Enabled = true;
    bool transientSurfacePoolEnabled = true;
    bool cbUploadCacheEnabled = true;
    bool localizedUiScissorEnabled = true;
    bool renderScaleGuardrailsEnabled = true;
    bool disableSupercruiseDust = false;
    bool disableNormalSpaceDust = false;
    // [Quality] VIS-02 directional sun-shadow atlas precision (0=Off, 1=R24G8, 2=R32 default; restart required).
    int shadowAtlasPrecision = 2;
    int shadowAtlasPrecisionActive = 2;
    bool shadowAtlasPrecisionActiveLocked = false;
    bool emissiveReactiveEnabled = true;
    float emissiveReactiveScale = 0.85f;
    bool gbufferReactiveMaskEnabled = true;
    float gbufferReactiveMaskStrength = 0.65f;
    bool gbufferSpecularAaEnabled = false;
    float gbufferSpecularAaStrength = 0.25f;
    bool neuralRenderingEnabled = false;
    std::wstring neuralRenderingLibraryPath;
    int neuralRenderingHookPoint = 0;        // 0=Render (pre-upscale), 1=Upscaled (post-upscale)
    int neuralRenderingDetailStability = 1;  // 0=Off, 1=Auto, 2=Always
    int neuralRenderingStyle = 0;            // 0=Default, 1=Natural, 2=Cinematic
    int neuralRenderingPreset = 0;           // 0..3
    float neuralRenderingIntensity = 1.0f;   // [0.0, 2.0]
    float neuralRenderingLocalStructure = 1.0f; // [0.0, 2.0]
    float neuralRenderingLocalTone = 1.0f;   // [0.0, 2.0]

    bool showPerfOverlay = false;
    bool captureOverlayInComparison = false;
    bool enableProfiler = false;
    int perfOverlayCorner = 0; // 0=Top-Left, 1=Top, 2=Top-Right, 3=Left, 4=Right, 5=Bottom-Left, 6=Bottom, 7=Bottom-Right
    float perfOverlayScale = 1.0f;
    float uiScale = 1.0f;
    float perfOverlayPosX = -1.0f;
    float perfOverlayPosY = -1.0f;
    float menuPosX = -1.0f;
    float menuPosY = -1.0f;
    float menuWidth = -1.0f;
    float menuHeight = -1.0f;
    bool devMode = false;
    bool isDevModeEnabled() const noexcept { return edpe::isDevModeEnabled(devMode); }
    bool isProfilerEnabled() const noexcept { return edpe::isDevFeatureActive(isDevModeEnabled(), enableProfiler); }
    int effectiveTaaDebugView() const noexcept { return edpe::effectiveDevDebugView(isDevModeEnabled(), taaDebugView, 4); }
    int effectiveDittoSrDebugView() const noexcept { return edpe::effectiveDevDebugView(isDevModeEnabled(), dittoSrDebugView, 4); }
    bool isJitterLogEnabled() const noexcept { return edpe::isDevFeatureActive(isDevModeEnabled(), jitterLogEnabled); }
    bool isJitterDebugViewEnabled() const noexcept { return edpe::isDevFeatureActive(isDevModeEnabled(), jitterDebugView); }
    bool isHudDebugViewEnabled() const noexcept { return edpe::isDevFeatureActive(isDevModeEnabled(), hudDebugView); }
    bool isZeroMotionVectorsEnabled() const noexcept { return edpe::isDevFeatureActive(isDevModeEnabled(), zeroMotionVectors); }
    bool isLatencyFlashIndicatorEnabled() const noexcept { return edpe::isDevFeatureActive(isDevModeEnabled(), latencyFlashIndicator); }
    bool isPipelineDebugViewEnabled() const noexcept { return edpe::isDevFeatureActive(isDevModeEnabled(), debugViewActive); }
    bool isCaptureOverlayInComparisonEnabled() const noexcept { return edpe::isDevFeatureActive(isDevModeEnabled(), captureOverlayInComparison); }
    KeybindSet keybinds;
    std::string devDumpShaders; // [Overlay] DumpShaders (DEV=1): "", "all"/"*", "ps", "cs", "vs", "targets", or hex hashes

    static uint32_t parseHexRgb(const wchar_t* s, uint32_t fallback) {
        if (!s || !s[0]) return fallback & 0xFFFFFFu;
        while (*s && std::iswspace(*s)) ++s;
        if (*s == L'#') ++s;
        if (s[0] == L'0' && (s[1] == L'x' || s[1] == L'X')) s += 2;
        if (!*s) return fallback & 0xFFFFFFu;
        wchar_t* endPtr = nullptr;
        const unsigned long val = std::wcstoul(s, &endPtr, 16);
        if (endPtr == s) return fallback & 0xFFFFFFu;
        return static_cast<uint32_t>(val & 0xFFFFFFu);
    }

    // [Appearance] — F5 Menu & F7 HUD preset, theme, color studio, and builder overrides
    int uiPreset = 0;            // 0=SiG Hybrid, 1=Minimal Glass, 2=Cockpit Hologram, 3=Tactical RTSS, 4=Sidebar Rail + Bar HUD
    int uiColorTheme = 1;        // 0=Slate, 1=ED Amber, 2=High Contrast
    int uiColorMode = 0;         // 0=Linked, 1=Separate
    bool uiCustomColors = false;
    uint32_t uiMenuAccentRgb = 0xFF8C24u;
    uint32_t uiMenuBgRgb = 0x120E0Au;
    int uiMenuAlpha = 94;        // 10..100
    uint32_t uiHudAccentRgb = 0xFF8C24u;
    uint32_t uiHudBgRgb = 0x120E0Au;
    int uiHudAlpha = 87;         // 10..100
    bool uiFrostEnabled = true;
    int uiFrostBlurRadius = 20;  // 0..28

    // Builder overrides (-1 = inherit from active preset)
    int uiMenuLayout = -1;       // 0=TopTabs, 1=Sidebar, 2=Drawer, 3=Bento, 4=BottomDeck, 5=MfdBottom
    int uiMenuFixed = -1;        // -1/0/1
    int uiMenuRightSide = -1;    // -1/0/1
    int uiMenuShape = -1;        // 0=Rounded, 1=Chamfer, 2=Cyber, 3=Sharp, 4=Pill
    int uiMenuRadius = -1;       // 0..20
    int uiMenuBorder = -1;       // 0=Subtle, 1=Accent, 2=Spine, 3=Dashed, 4=None
    int uiMenuFont = -1;         // 0=Sans, 1=Proggy, 2=Tactical, 3=Mono
    int uiMenuCardStyle = -1;    // 0=Elevated, 1=AccentBar, 2=Flat, 3=Wireframe
    int uiMenuScanlines = -1;    // -1/0/1
    int uiMenuSwitches = -1;     // -1/0/1

    int uiHudLayout = -1;        // 0=Vertical, 1=Pill, 2=BarBottom, 3=Split2Col, 4=Micro
    int uiHudShape = -1;         // 0..4
    int uiHudRadius = -1;        // 0..20
    int uiHudBorder = -1;        // 0..4
    int uiHudFont = -1;          // 0..3
    int uiHudScanlines = -1;     // -1/0/1
    int uiHudModHeader = -1;     // -1/0/1
    int uiHudModFt = -1;         // -1/0/1
    int uiHudModGraph = -1;      // -1/0/1
    int uiHudModSpecs = -1;      // -1/0/1
    int uiHudModMeters = -1;     // -1/0/1

    bool debugViewActive = false;
    int mapBounceMode = 0; // 0=auto, 1=on, 2=off

    static int parseMapBounceModeString(const wchar_t* s) {
        if (!s || !s[0]) return 0;
        if (_wcsicmp(s, L"on") == 0 || wcscmp(s, L"1") == 0) return 1;
        if (_wcsicmp(s, L"off") == 0 || wcscmp(s, L"2") == 0) return 2;
        return 0; // auto
    }

    static const wchar_t* mapBounceModeToString(int mode) {
        switch (mode) {
        case 1: return L"on";
        case 2: return L"off";
        default: return L"auto";
        }
    }

    bool renderDocAnnotations = true;
    bool renderDocForceAnnotations = false;

    bool wrapDirectInputMouse = true;
    bool wrapDirectInputKeyboard = !isRunningUnderWine();

    std::wstring chainDxgiDll;
    bool reShadeDisableLoadingCheck = true;
    std::wstring chainD3D11Dll = L"Auto";
    bool autoDiscoverProxy = false;
    int edhmCompatMode = 0; // 0=Auto, 1=Force, 2=Off
    bool structuralHudMatch = true;
    std::string customHudPixelShaders;
    std::string customHudVertexShaders;
    edhm_hud::CustomHudShaderAllowlist customHudAllowlist;

    bool loadingScreenDancer = true;
    bool loadingScreenDancerSpin = true;
    bool loadingScreenDancerAllHolograms = false;
    float loadingScreenDancerSpeed = 1.0f;

    bool cameraTraceEnabled = false;
    unsigned cameraTraceMaxFrames = 300;
    bool cameraTraceMvReadback = false;
    bool cameraTraceOnFootOnly = true;
    bool jumpDebugTrap = false;
    bool runtimeRvaScan = true;
    bool drsEnabled = false;
    float drsTargetFps = 0.0f;    // 0 = Auto (refresh/cap-derived rendered FPS), else [30, 360]
    float drsMinScale = 0.50f;    // [0.333333, 1.00]
    float drsMaxScale = 1.00f;    // [drsMinScale, 1.00]

    bool iniCameraTraceEnabled = false;
    unsigned iniCameraTraceMaxFrames = 300;
    bool iniCameraTraceMvReadback = false;
    bool iniCameraTraceOnFootOnly = true;
    bool iniJumpDebugTrap = false;
    bool iniRuntimeRvaScan = true;

    bool discordRpcEnabled = true;
    bool discordRpcShowDetails = false;

    uint32_t linuxVramHeadroomMB = 0u;
    bool amdVendorFix = true;
    bool gameVramCap = true;
    uint32_t vramReserveMB = 0u; // 0 = Auto, >0 = manual MB (forces cap on >= 16 GiB)
    int engineThreadAffinity = 1; // 0 = Off, 1 = Auto (Hybrid/X3D), 2 = Prefer Single CCD
    bool checkForUpdates = true;
    bool distributionNexus = false;
};

} // namespace edpe
