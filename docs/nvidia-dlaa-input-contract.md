# NVIDIA D3D11 DLAA / DLSS Super Resolution Input Contract

**Updated:** 2026-11-28 (original research: 2026-09-27)  
**Target:** Elite Dangerous Odyssey 2D (Direct3D 11)  
**Implementation:** [`src/temporal_inputs.h`](../src/temporal_inputs.h) (`translateToNvidia`), [`src/ngx_context.h`](../src/ngx_context.h), [`src/ngx_context.cpp`](../src/ngx_context.cpp), [`src/upscaler_backend.cpp`](../src/upscaler_backend.cpp) (`NvidiaUpscalerBackend`)  
**Status:** `VERIFIED IN-GAME` — NVIDIA DLAA (1.0×) and DLSS Super Resolution (`Quality`–`Ultra Performance`) active in production (~0.3 ms GPU time at 2560×1440 on RTX 3060).

---

## 1. SDK Revision & Provenance (`VERIFIED`)

- **SDK:** Official [NVIDIA/DLSS](https://github.com/NVIDIA/DLSS) (`v310.9.16`), staged locally in gitignored `external/DLSS/` (headers + `nvsdk_ngx_d.lib` dynamic CRT `/MD` + `nvngx_dlss.dll` copied post-build alongside `dxgi.dll`).
- **License:** NVIDIA RTX SDK proprietary license; no SDK binaries or headers are committed to EDPE.
- **Project ID:** EDPE initializes NGX via `NVSDK_NGX_D3D11_Init_with_ProjectID` using EDPE's dedicated GUID `48d353f3-d07b-4048-876b-09f8622f5a27` and `NVSDK_NGX_ENGINE_TYPE_CUSTOM` (`src/ngx_context.cpp`). EDVR's Project ID is never reused.

---

## 2. Verified Production Input Mapping (`VERIFIED`)

`translateToNvidia()` (`src/temporal_inputs.h`) and `NgxContext` (`src/ngx_context.cpp`) enforce the following verified contract:

| EDPE `TemporalFrameInputs` | NGX Parameter / Flag | Verified Production Behavior |
| :--- | :--- | :--- |
| `color` (pre-HUD scene) | `pInColor` | Sub-native inputs copied with `copyWithSubNativeEdgeClamp` (1 px border clamp preventing Cobra atmosphere edge ringing). |
| `depth` (`DSV #2` / canonical `R32_FLOAT`) | `pInDepth` + `NVSDK_NGX_DLSS_Feature_Flags_DepthInverted` | Reversed-Z ($B = 0.025$, clear `0.0`). |
| `motionVectors` (`R16G16_FLOAT`) | `pInMotionVectors` + `MVLowRes`, `InMVScaleX/Y` | Render-resolution current-to-previous pixel displacement (`+Y` down, unjittered) from compute `MotionPass` (bypassing `ResidualFlowPass` on DLSS); scale `(1.0, 1.0)`. |
| `jitterX`, `jitterY` | `InJitterOffsetX`, `InJitterOffsetY` | Halton `(2,3)` offsets in input/render pixels. |
| `colorIsHdr` | `NVSDK_NGX_DLSS_Feature_Flags_IsHDR` | Set conditionally when linear pre-tonemap HDR input is active (`[Upscaler] HdrInput=1`); omitted for tonemapped LDR backbuffer path. |
| `reset` | `InReset` (`1` / `0`) | Resets temporal history on camera cuts / scene transitions. |
| `renderWidth/Height`, `outputWidth/Height` | `NGX_D3D11_CREATE_DLSS_EXT` | `input == output` for `DLAA` (`NVSDK_NGX_PerfQuality_Value_DLAA`); `input < output` for `Quality` / `Balanced` / `Performance` / `UltraPerformance` via Cobra `<SSAAMultiplier>`. |

---

## 3. Preset Selection, Auto Mapping & DRS Override Detection (`VERIFIED`)

- **Supported Presets:** `Auto` (`0`), `E`, `J`, `K`, `L`, `M`.
- **DLSS 4.5 Auto Mapping & Explicit Selection (`resolveDlssPresetForMode` in `src/ngx_context.cpp`):**
  - `Auto` (`0`) follows NVIDIA DLSS 4.5 defaults from `nvsdk_ngx_defs.h`: Preset `K` (`11`) for `DLAA` / `UltraQuality` / `Quality` / `Balanced`, Preset `M` (`13`) for `Performance`, and Preset `L` (`12`) for `UltraPerformance`.
  - Explicit presets (`E`, `J`, `K`, `L`, `M`) are honored across **all** scaling modes without silent clamping (with automatic fail-safe fallback to Preset `K` and an explicit UI/log warning if an older `nvngx_dlss.dll` fails feature creation).
- **NVIDIA App / DRS Override Detection:** `NgxContext` parses NGX diagnostic output to detect global NVIDIA App / Driver Profile (`DRS`) preset overrides (`drsGlobalPresetOverride`, `overriddenPresetValue`), logs a warning when the driver overrides EDPE's requested preset, and displays `[DRS Override -> Preset X]` in the `F5` status readout.
- **RenderDoc Guard:** When `renderdoc.dll` is loaded in-process, `NgxContext` explicitly blocks `NVSDK_NGX_D3D11_Init` and logs a message advising AMD FSR or TAAv2 while capturing.
- **Streamline Interop:** Verified alongside `NvidiaStreamlineFgBackend` in `tests/ngx_streamline_interop_test.cpp`.

---

## 4. Historical Reference — Standalone NGX Lifecycle Probe (2026-09-27 & 2026-10-07)

- **2026-09-27 initial probe:** An early unlogged prototype stalled >20 s inside `NVSDK_NGX_D3D11_Shutdown1` -> `NvTelemetryAPI64!UninitializeTelemetry`.
- **2026-10-07 controlled probe (`tools/ngx_probe/`, [`docs/ngx_probe-results.md`](ngx_probe-results.md)):** Five isolated lifecycle variants (V1–V5, 2 runs each on RTX 3060) all completed cleanly (`0x0`, shutdown ~27 ms, zero hangs), unblocking in-game integration.
- **2026-10-16 in-game verification:** Live 2560×1440 DLAA verified in Elite Dangerous Odyssey (~0.3 ms GPU time, zero jitter vibration), followed by DLSS Super Resolution (`v0.2.1`) and native-resolution HUD isolation (`v0.7.0`).
