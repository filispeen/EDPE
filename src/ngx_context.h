#pragma once

#include <cstdint>
#include <d3d11.h>

namespace edpe {

// NGX context management.
// Handles NVIDIA DLSS Super Resolution and DLAA initialization, evaluation,
// and shutdown through the NVIDIA NGX D3D11 SDK.
//
// Critical constraints (per nvidia-dlaa-input-contract.md, 2026-09-27):
// 1. SDK probe hung >20s in NVSDK_NGX_D3D11_Shutdown1; cause unknown.
//    Do NOT rely on threading to hide this hang — move the entire probe
//    into a separate OS process with an external timeout. The SDK shutdown
//    thread may remain active after return; do not depend on process exit
//    to cleanly terminate NGX resources.
// 2. Successful Init is NOT sufficient for Elite runtime usage. Must also
//    verify: feature creation, evaluation, resource release, and shutdown.
//    Then validate Elite input conventions (see ELITE_INPUT_CONVENTIONS below).
// 3. Input conventions MUST be verified in Elite before NGX is consumed as
//    production input: jitter sign/motion-scale/depth-flag/reset semantics.
//    Equality of input/output dimensions (DLAA mode) removes scaling issues
//    but does not satisfy these convention requirements.
// 4. Fail open: if any requirement cannot be satisfied, disable affected
//    upscaler, disable jitter, restore original frame, Present normally.
//    Never black-screen Elite because a research assumption failed.
//
// ELITE_INPUT_CONVENTIONS — must be validated before any runtime NGX use:
//   • Jitter: EDPE Halton sequence (render pixels) vs NGX expects jitter in
//     input/render pixels. Must match sign and scale at the NGX boundary.
//   • Motion vectors: EDPE generates camera+depth motion in render-resolution
//     pixels (DXGI_FORMAT_R16G16_FLOAT). NGX expects MV scale conversion
//     (scale X/Y may be zero, substituted as 1.0 by SDK helper).
//   • Depth: EDPE depth format observed as R32G8X24_TYPELESS / D32_FLOAT_S8X24_UINT
//     or R24G8_TYPELESS / D24_UNORM_S8_UINT. NGX expects DepthInverted flag
//     evidence from actual resources.
//   • Reset: EDPE camera/projection changes detected via constant-buffer
//     inspection. NGX InReset=1 requests history reset on complete scene change.
//   • HUD: Copied HDR color visibly includes the HUD; NGX must handle or
//     ELPE must strip HUD before NGX evaluation (validated separately).
//
// Design principle: every subsystem must answer "Did it run? Which backend?
// What dimensions? What formats? What temporal conventions? Why did it fail?
// What did it cost?" (per AGENTS.md diagnostics section).
//
// Testing approach:
//   • NGX lifecycle (Init/Eval/Shutdown) must be validated in an ISOLATED
//     D3D11 test process with a wall-clock timeout on Shutdown1 (≥30s).
//     If Shutdown1 does not return within the timeout, terminate the process.
//     Do NOT attempt to hide the hang via threading — the SDK shutdown thread
//     may remain active. The isolated test proves (or disproves) safe shutdown
//     for the production Elite injector.
//
// Do not consume NGX as production input in Elite until:
//   (a) Shutdown lifecycle is validated in isolated process, AND
//   (b) All Elite input conventions are verified (see nvidia-dlaa-input-contract.md).

struct NvidiaDlssInputParams;
enum class UpscaleMode : uint32_t;

struct DlssOptimalSettings {
    uint32_t optimalWidth = 0;
    uint32_t optimalHeight = 0;
    uint32_t minWidth = 0;
    uint32_t minHeight = 0;
    uint32_t maxWidth = 0;
    uint32_t maxHeight = 0;
    bool supported = false;
};

struct NgxOverrideInfo {
    bool dllOverrideEnabled = false;
    bool drsGlobalPresetOverride = false;
    bool presetOverrideApplied = false;
    bool presetOverrideIsLatest = false;
    uint32_t overriddenPresetValue = 0; // 0 = none, 5 = E, 10 = J, 11 = K, 12 = L, 13 = M
    char dlssVersion[32] = {};
};

const char* ngxPresetDisplayNameA(uint32_t preset);
const wchar_t* ngxPresetDisplayNameW(uint32_t preset);
bool parseNgxLogLineForOverrides(const char* line, NgxOverrideInfo* info);
uint32_t resolveDlssPresetForMode(uint32_t requestedPreset, UpscaleMode mode);

// NGX context management.
// Handles NVIDIA DLSS Super Resolution and DLAA initialization, evaluation,
// and shutdown through the NVIDIA NGX D3D11 SDK.
class NgxContext {
public:
    static bool initialize(ID3D11Device* device, ID3D11DeviceContext* context);
    static void shutdown();

    static bool is_dlss_available();
    static bool is_dlaa_available();

    static uint32_t get_quality_mode();
    static void set_quality_mode(uint32_t mode);

    // Preset values: 0 = Auto (K for DLAA/Quality/Balanced, M for Perf, L for UltraPerf),
    // 5 = Preset E (CNN Fast), 10 = Preset J, 11 = Preset K, 12 = Preset L, 13 = Preset M
    static uint32_t get_preset();
    static void set_preset(uint32_t preset);

    static uint32_t get_render_width();
    static uint32_t get_render_height();
    static uint32_t get_output_width();
    static uint32_t get_output_height();

    static bool reset_requested();
    static void set_reset_requested(bool reset);

    static bool queryOptimalSettings(uint32_t outputWidth, uint32_t outputHeight,
        UpscaleMode mode, DlssOptimalSettings* outSettings);

    // Feature lifecycle
    static bool ensureDlssFeature(ID3D11DeviceContext* context,
        uint32_t renderWidth, uint32_t renderHeight,
        uint32_t outputWidth, uint32_t outputHeight,
        UpscaleMode mode, bool isHdr = false, uint32_t preset = 0);
    static bool ensureDlaaFeature(ID3D11DeviceContext* context, uint32_t width, uint32_t height, bool isHdr = false);
    static void releaseFeature();

    // Evaluation
    static bool evaluateDlss(ID3D11DeviceContext* context,
        const NvidiaDlssInputParams& params,
        ID3D11Resource* colorIn,
        ID3D11Resource* outputUav,
        ID3D11Resource* depthIn,
        ID3D11Resource* motionIn,
        uint32_t renderWidth,
        uint32_t renderHeight,
        uint32_t outputWidth,
        uint32_t outputHeight,
        UpscaleMode mode,
        uint32_t preset = 0,
        ID3D11Resource* biasCurrentColorMask = nullptr);

    static bool evaluateDlaa(ID3D11DeviceContext* context,
        const NvidiaDlssInputParams& params,
        ID3D11Resource* colorIn,
        ID3D11Resource* outputUav,
        ID3D11Resource* depthIn,
        ID3D11Resource* motionIn,
        uint32_t width,
        uint32_t height);

    static const wchar_t* get_status_message();
    static bool has_evaluated();

    static NgxOverrideInfo get_override_info();
    static uint32_t get_active_preset();
    static UpscaleMode get_active_upscale_mode();
    static bool is_preset_fallback();
    static uint32_t get_fallback_requested_preset();
    static uint32_t get_effective_runtime_preset();
    static bool is_preset_overridden();
};

} // namespace edpe