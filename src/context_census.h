#pragma once

#include <dxgi.h>
#include <d3d11.h>
#include <atomic>
#include <cstdint>
#include <mutex>
#include "skinned_motion_tracker.h"

extern std::atomic<bool> g_is_evaluating_upscaler;
extern std::atomic<int> g_evaluating_upscaler_depth;
extern std::recursive_mutex g_scene_ctx_mutex;

struct EvaluatingUpscalerGuard {
    EvaluatingUpscalerGuard() {
        if (g_evaluating_upscaler_depth.fetch_add(1, std::memory_order_acq_rel) == 0) {
            g_is_evaluating_upscaler.store(true, std::memory_order_release);
        }
    }
    ~EvaluatingUpscalerGuard() {
        if (g_evaluating_upscaler_depth.fetch_sub(1, std::memory_order_acq_rel) == 1) {
            g_is_evaluating_upscaler.store(false, std::memory_order_release);
        }
    }
    EvaluatingUpscalerGuard(const EvaluatingUpscalerGuard&) = delete;
    EvaluatingUpscalerGuard& operator=(const EvaluatingUpscalerGuard&) = delete;
};

bool ContextCensusSelectSwapChain(IDXGISwapChain* swap_chain, UINT flags);
bool ContextCensusIsObservedSwapChain(IDXGISwapChain* swap_chain);
void ContextCensusOnPresent(IDXGISwapChain* swap_chain, unsigned long long frame, UINT flags);
void ContextCensusAfterPresent(IDXGISwapChain* swap_chain, UINT flags);
void ContextCensusAfterOverlay(IDXGISwapChain* swap_chain, UINT flags);
bool ContextCensusSetInternalOmBypass(bool active);
void ContextCensusHookDeferredContext(ID3D11DeviceContext* context);
void ContextCensusHookContext(ID3D11DeviceContext* context);
void ContextCensusRegisterDevice(ID3D11Device* device, ID3D11DeviceContext* immContext);
bool ContextCensusIsDeviceRegistered(ID3D11Device* device);
void ContextCensusMarkSmoothMotionDevice(ID3D11Device* device, ID3D11DeviceContext* immContext);
bool ContextCensusIsSmoothMotionDevice(ID3D11Device* device);
void ContextCensusLogPresentDevice(IDXGISwapChain* swapChain, ID3D11Device* presentDevice);
unsigned long long ContextCensusGetDsvBinds();
void ContextCensusOnSwapChainRelease(IUnknown* object);
void ContextCensusOnResize(IDXGISwapChain* swap_chain);
void ContextCensusOnResourceCreated(ID3D11Resource* resource);
void ContextCensusSetResourceCreateHooksActive(bool active);
void ContextCensusSetStateFilterCreateHooksActive(bool samplerHooked, bool srvHooked);
void ContextCensusOnVertexShaderCreated();
void ContextCensusOnPixelShaderCreated();
void ContextCensusOnSamplerStateCreated();
void ContextCensusOnShaderResourceViewCreated();
void ContextCensusOnRasterizerStateCreated();
void ContextCensusOnBlendStateCreated();
void ContextCensusOnDepthStencilStateCreated();
bool ContextCensusRequestBindSequence();
bool ContextCensusBindSequenceAvailable();
bool ContextCensusRequestDepthSnapshot(unsigned index);
bool ContextCensusDepthSnapshotAvailable(unsigned index);
bool ContextCensusRequestCameraPair(unsigned index);
bool ContextCensusRequestMotionPair(unsigned index);
ID3D11ShaderResourceView* ContextCensusTakeMotionSnapshot(UINT* width, UINT* height);
ID3D11ShaderResourceView* ContextCensusTakeMotionColorSnapshot(UINT* width, UINT* height);
ID3D11ShaderResourceView* ContextCensusTakeMotionEarlyColorSnapshot(UINT* width, UINT* height);
ID3D11ShaderResourceView* ContextCensusTakeMotionDepthSnapshot(UINT* width, UINT* height, unsigned* index = nullptr);
ID3D11ShaderResourceView* ContextCensusTakeHudMaskSnapshot(UINT* width, UINT* height);
int ContextCensusSceneDepthCandidate();
ID3D11DepthStencilView* ContextCensusTakeDepthSnapshot(unsigned* index,
    ID3D11RenderTargetView** color_view = nullptr);

// Phase 5: Projection Jitter Injection controls and diagnostics
void ContextCensusSetJitterEnabled(bool enabled);
bool ContextCensusGetJitterEnabled();
void ContextCensusSetJitterTestOverride(bool override);
bool ContextCensusGetJitterTestOverride();
bool ContextCensusIsJitterActive();
void ContextCensusGetActiveJitter(float* pixelX, float* pixelY, float* ndcX, float* ndcY,
    unsigned long long* frameIndex = nullptr);
unsigned ContextCensusGetJitteredWritesCount();
unsigned ContextCensusGetJitterRejectionsCount();

// Jitter and Motion Runtime Tuning (Phase 5 / DLAA stability)
void ContextCensusSetJitterInvertX(bool invert);
bool ContextCensusGetJitterInvertX();
void ContextCensusSetJitterInvertY(bool invert);
bool ContextCensusGetJitterInvertY();
void ContextCensusSetJitterSwapXY(bool swap);
bool ContextCensusGetJitterSwapXY();
void ContextCensusSetJitterScale(float scale);
float ContextCensusGetJitterScale();
void ContextCensusSetJitterPhaseCount(unsigned count);
unsigned ContextCensusGetJitterPhaseCount();
unsigned ContextCensusGetActiveJitterPhaseCount();
void ContextCensusSetJitterMode(int mode);
int ContextCensusGetJitterMode();
const char* ContextCensusGetActiveJitterRouteName();
void ContextCensusGetPhaseAuditStats(unsigned long long* outChecked, unsigned long long* outMismatched, float* outLastErrNdc);

void ContextCensusSetZeroMotion(bool zero);
bool ContextCensusGetZeroMotion();
void ContextCensusSetMotionInvertX(bool invert);
bool ContextCensusGetMotionInvertX();
void ContextCensusSetMotionInvertY(bool invert);
bool ContextCensusGetMotionInvertY();
void ContextCensusSetMotionScale(float scale);
float ContextCensusGetMotionScale();
void ContextCensusSetResidualFlowEnabled(bool enabled);
bool ContextCensusGetResidualFlowEnabled();
void ContextCensusSetStationMotionEnabled(bool enabled);
bool ContextCensusGetStationMotionEnabled();
void ContextCensusSetEmissiveReactiveEnabled(bool enabled);
bool ContextCensusGetEmissiveReactiveEnabled();
void ContextCensusSetEmissiveReactiveScale(float scale);
float ContextCensusGetEmissiveReactiveScale();
void ContextCensusGetMotionEnhancementStatus(bool* outResidualFlowRan, bool* outEmissiveCaptured, uint32_t* outCelestialCount);
void ContextCensusSetPreserveNativeUi(bool preserve);
bool ContextCensusGetPreserveNativeUi();
void ContextCensusSetPreserveCockpitHud(bool preserve);
bool ContextCensusGetPreserveCockpitHud();
void ContextCensusSetBloomDither(bool enable);
bool ContextCensusGetBloomDither();
void ContextCensusSetSharpness(float sharpness);
float ContextCensusGetSharpness();
void ContextCensusRefreshMipLodBias();
void ContextCensusApplyTaaSettings();
void ContextCensusApplyDittoSrSettings();
void ContextCensusGetSceneRenderSize(UINT* outWidth, UINT* outHeight);
void ContextCensusGetReconOutputSize(UINT* width, UINT* height);
void ContextCensusRequestComparisonCapture();
bool ContextCensusIsComparisonCapturePending();
const wchar_t* ContextCensusComparisonProgress();
bool ContextCensusConsumeComparisonCaptureRequest();
ID3D11Texture2D* ContextCensusGetBackbufferCopyTexture();
ID3D11RenderTargetView* ContextCensusGetBackbufferCopyRtv();

// Subpixel Jitter Debug View (Full-screen grayscale game scene + green jitter pixels)
void ContextCensusSetJitterDebugView(bool enable);
bool ContextCensusGetJitterDebugView();
void ContextCensusToggleJitterDebugView();
void ContextCensusSetJitterDebugSensitivity(float sensitivity);
float ContextCensusGetJitterDebugSensitivity();
void ContextCensusSetJitterDebugThreshold(float threshold);
float ContextCensusGetJitterDebugThreshold();
void ContextCensusSetJitterDebugMode(int mode);
int ContextCensusGetJitterDebugMode();

namespace edpe {
struct FgSceneSnapshot;
struct GBufferTrackerDiagnostics;
}
bool ContextCensusGetFgSnapshot(edpe::FgSceneSnapshot* outSnapshot);

struct ContextCensusPacingState {
    bool hasPrimarySceneDepth = false;
    bool isPauseOrModalMenu = false;
    bool isLoadingHologram = false;
};
ContextCensusPacingState ContextCensusGetPacingState();

// Cockpit HUD & UI Mask Debug View (Full-screen grayscale game scene + amber HUD & cyan UI mask pixels)
void ContextCensusSetHudDebugView(bool enable);
bool ContextCensusGetHudDebugView();
void ContextCensusSetMotionClassDebugView(bool enable);
bool ContextCensusGetMotionClassDebugView();
bool ContextCensusGetMotionClassStats(uint32_t outCounts[8], uint32_t* outTotalSamples);
void ContextCensusToggleHudDebugView();
void ContextCensusSetHudDebugOpacity(float opacity);
float ContextCensusGetHudDebugOpacity();
void ContextCensusSetHudDebugThreshold(float threshold);
float ContextCensusGetHudDebugThreshold();
void ContextCensusSetHudDebugMode(int mode);
int ContextCensusGetHudDebugMode();
float ContextCensusGetHudMaskCoverage();
unsigned ContextCensusGetHudDrawsReplayed();
void ContextCensusSetAmortizeSunShadowC2(bool enabled);
bool ContextCensusGetAmortizeSunShadowC2();
edpe::SkinnedMotionStats ContextCensusGetSkinnedMotionStats();

// Phase 18.1: DEV=1 G-Buffer Audit Debug View
void ContextCensusSetGBufferDebugView(bool enable);
bool ContextCensusGetGBufferDebugView();
void ContextCensusSetGBufferDebugMode(int mode);
int ContextCensusGetGBufferDebugMode();
void ContextCensusSetGBufferNormalEncoding(int encoding);
int ContextCensusGetGBufferNormalEncoding();
bool ContextCensusGetGBufferDiagnostics(edpe::GBufferTrackerDiagnostics* outDiag);

// MEM-01 Phase 1 (Read-Only DEV=1 stutter & GPU-04 audit telemetry)
void ContextCensusMem01SetPostSwapChain(bool active);
void ContextCensusMem01RecordCreateShader(uint8_t stageKind, size_t bytecodeBytes, double ms);
void ContextCensusMem01RecordCreateTexture2D(const D3D11_TEXTURE2D_DESC& desc, double ms);
void ContextCensusMem01RecordCreateBuffer(const D3D11_BUFFER_DESC& desc, double ms);

// Read-only jump/micro-teleport diagnostic trap manual dump (Ctrl+Shift+F9)
void ContextCensusTriggerJumpTrapManualDump();

#ifdef EDPE_TEST_EXPORTS
// Bounce-state summary for the developer test module timeline marker (tools/test_module).
void EdpeDebugBounceSummary(wchar_t* out, size_t count);
#endif
