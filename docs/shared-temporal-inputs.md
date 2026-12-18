# Shared Temporal Input Layer & Upscaler Backend Architecture

**Updated:** 2026-12-18 (initial implementation: 2026-10-15)  
**Scope:** Phase 7 & production multi-backend reconstruction ([`PLAN.md`](../PLAN.md), [`AGENTS.md`](../AGENTS.md))  
**Implementation:** [`src/temporal_inputs.h`](../src/temporal_inputs.h), [`src/upscaler_backend.h`](../src/upscaler_backend.h), [`src/upscaler_backend.cpp`](../src/upscaler_backend.cpp), [`src/ngx_context.cpp`](../src/ngx_context.cpp), [`src/amd_fsr4_engine.cpp`](../src/amd_fsr4_engine.cpp), [`src/intel_xess_engine.cpp`](../src/intel_xess_engine.cpp), [`src/dittosr_pass.cpp`](../src/dittosr_pass.cpp), [`src/taa_pass.cpp`](../src/taa_pass.cpp), [`src/sharpen_pass.cpp`](../src/sharpen_pass.cpp), [`src/sampler_bias_manager.cpp`](../src/sampler_bias_manager.cpp)  
**Status:** `VERIFIED IN-GAME` — All `IUpscalerBackend` paths (`None`, `NvidiaDlss`, `AmdFsr` 3.1.2 / 4.1.2, `Taa` / `BasicTaa`, `DittoSr` 0.7.0, `IntelXess` 3.0.2) implemented and unit-tested in Elite Dangerous Odyssey.

---

## 1. Architectural Principle

Per [`AGENTS.md`](../AGENTS.md) and [`PLAN.md`](../PLAN.md):

```mermaid
flowchart TD
    Game["Elite Dangerous / Cobra (D3D11)"] --> Obs["EDPE Renderer Observation<br/>(Pre-HUD Color, DSV #2 Depth, CB0 Camera, Stencil, Emissive)"]
    Obs --> Gen["EDPE Temporal Input Generation<br/>(Halton Jitter, Compute MotionPass, Weapon/Celestial/Station Motion, ResidualFlow, Reset)"]
    Gen --> Inputs["Shared TemporalFrameInputs"]

    Inputs --> Null["NullUpscalerBackend<br/>(Native Bypass)"]
    Inputs --> NV["NvidiaUpscalerBackend<br/>(NGX DLAA / DLSS SR)"]
    Inputs --> AMD["AmdUpscalerBackend<br/>(FidelityFX FSR 3.1.2 D3D11)"]
    Inputs --> TAA["TaaUpscalerBackend<br/>(Native D3D11 TAAv2 Compute)"]

    NV & AMD & TAA --> Sharp["SharpenPass / UiLayer Post-Process"]
    Sharp --> UI["UiLayer / UiCompositePass<br/>(Native-Res HUD & Menus)"]
```

1. **EDPE owns all temporal reconstruction inputs:** Depth discovery, projection jitter (D3D11 CB or upstream Cobra hook), camera matrices, multi-source motion vectors, pixel classification, reactive mask, and reset detection belong exclusively to EDPE.
2. **Vendors live behind backend abstractions (`IUpscalerBackend`):** Neither NGX nor FidelityFX types leak into Cobra hooks or swapchain presentation logic.
3. **Fail-open contract:** If temporal evaluation fails or inputs fail `TemporalFrameInputs::isValid()`, `UpscalerManager` stands down reconstruction, disables jitter, and presents the untouched original frame.

---

## 2. Shared Structures (`src/temporal_inputs.h`)

### `UpscalerBackend` & `UpscaleMode`
- `UpscalerBackend`: `None = 0`, `NvidiaDlss = 1`, `AmdFsr = 2` (FSR 3.1.2 D3D11 & FSR 4.1.2 D3D12 bridge; `edpe.ini` `Backend=2`/`5`), `Taa = 3` (Modded TAA / TAAv2), `BasicTaa = 4` (classic TAA), `DittoSr = 5` (native D3D11 SM 5.0 DittoSR 0.7.0; `edpe.ini` `Backend=6`), `IntelXess = 6` (Intel XeSS 3.0.2 over `D3D11D3D12Bridge`; `edpe.ini` `Backend=7`).
- `UpscaleMode`: `Native (1.0×)`, `NativeAA (1.0×)`, `Quality (1.5×)`, `Balanced (1.7×)`, `Performance (2.0×)`, `UltraPerformance (3.0×)`.
- `calculateRenderResolution()` computes even-aligned render dimensions capped to output dimensions.
- `selectModeByRatio(renderWidth, outputWidth)` maps Cobra's actual `<SSAAMultiplier>` render ratio back to the matching `UpscaleMode` (`>=0.62` Quality, `>=0.54` Balanced, `>=0.42` Performance, else UltraPerformance).
- `copyWithSubNativeEdgeClamp()` copies sub-native scene color while clamping the 1 px right column (`x = w - 1`) and bottom row (`y = h - 1`) from interior neighbors, preventing Cobra's 1 px unpopulated black atmosphere edge from ringing inside upscalers.

### `TemporalFrameInputs`
- **Primary resources:** `color` / `colorSrv`, `depth` / `depthSrv`, `prevDepthSrv`, `motionVectors` / `motionSrv`.
- **Semantic & auxiliary masks:**
  - `reactiveMask` / `reactiveMaskSrv` (`DXGI_FORMAT_R8_UNORM`, render resolution) from `MotionPass` (consumed by AMD FSR 3.1.2/4.1.2, DittoSR, and TAAv2).
  - `motionClass` / `motionClassSrv` (`DXGI_FORMAT_R8_UINT`, render resolution) from `MotionPass` (consumed by TAAv2 and `ResidualFlowPass`).
  - Optional `transparencyMask` / `exposure`.
- **Dimensions & timing:** `renderWidth`, `renderHeight`, `outputWidth`, `outputHeight`, `frameTimeMs`, `sharpness`, `reset`.
- **Temporal offsets:** `jitterX`, `jitterY`, `prevJitterX`, `prevJitterY` (Halton `(2,3)` render-pixel offsets).
- **Camera & conventions:** `cameraNow`, `cameraPrevious`, `depthInverted = true`, `depthInfinite = true`, `motionJittered = false`, `motionIsLowRes = true`, `colorIsHdr = true`, `motionScaleX = 1.0f`, `motionScaleY = 1.0f`.

---

## 3. Convention Translation Contracts

### NVIDIA DLSS / DLAA (`translateToNvidia`)
- **Jitter:** Passed directly in render pixels (`jitterX`, `jitterY`).
- **Motion Vectors:** Render-pixel displacement with scale `(motionScaleX, motionScaleY)` (default `(1.0, 1.0)`).
- **Flags:** `DepthInverted = depthInverted`, `MVLowRes = motionIsLowRes`, `MVJittered = motionJittered`, `IsHDR = colorIsHdr`, `InReset = reset`.

### AMD FidelityFX FSR 3.1.2 (`translateToAmd`)
- **Jitter:** Render-pixel offsets (`jitterX`, `jitterY`).
- **Motion Vectors:** Screen-pixel scale `(motionScaleX, motionScaleY)` (default `(1.0, 1.0)`).
- **Flags:** `FFX_FSR3UPSCALER_ENABLE_DEPTH_INVERTED`, `FFX_FSR3UPSCALER_ENABLE_DEPTH_INFINITE`, conditional `HIGH_DYNAMIC_RANGE | AUTO_EXPOSURE`, `reactiveMask` passed via `dispatchDesc.reactive`, `FVELOCITYFACTOR` configurable (`0.50` default), internal RCAS disabled (`enableSharpening = false`).

### Native D3D11 TAAv2 (`TaaUpscalerBackend`)
- Consumes `colorSrv`, `motionSrv`, `depthSrv`, `prevDepthSrv`, `reactiveMaskSrv`, `motionClassSrv`, `jitterX/Y`, `prevJitterX/Y`, `cameraNow`/`cameraPrevious`, and `TaaSettings`.
- Recommends Halton phase count from a **16-phase base** scaled by resolution ratio (`recommendedJitterPhaseCount`). See [`docs/taa-v2-architecture.md`](taa-v2-architecture.md).

---

## 4. Upscaler Manager, Sharpening & Sampler Bias (`src/upscaler_backend.h/.cpp`)

- **`IUpscalerBackend`:** Pure virtual interface (`initialize`, `shutdown`, `evaluate`, `isAvailable`, `isModeSupported`, `resetHistory`, `recommendedJitterPhaseCount`).
- **`UpscalerManager`:** Singleton coordinator managing the four backends, `SharpenPass` post-sharpening, asynchronous disjoint GPU timestamp query ring (`timingRing_`), `UpscalerDiagnostics`, and fail-open fallback.
- **Sampler Bias Coupling:** `SamplerBiasManager` (`src/sampler_bias_manager.h/.cpp`) automatically shifts eligible game texture samplers by `log2(renderWidth / outputWidth) + MipLodBiasOffset` (clamped `>= -0.25` for native 1.0× TAA) and optionally forces 16× anisotropic filtering.
- **Dear ImGui integration ([`src/ui.cpp`](../src/ui.cpp)):** Exposes backend/mode/preset selectors, sharpness, FSR velocity factor, TAAv2 tuning sliders, live GPU timings, and vendor unavailability reasons.

---

## 5. Verification Evidence

Tested via `ctest` (`tests/temporal_inputs.cpp`, `tests/upscaler_dejitter_test.cpp`, `tests/taa_motion_ghosting_test.cpp`, `tests/sharpen_pass_test.cpp`, `tests/sampler_bias_test.cpp`):
1. **Resolution math:** Verified 1:1 for Native/NativeAA, 1708×960 for 1440p Quality, 1280×720 for 1440p Performance, 1920×1080 for 4K Performance, even-pixel rounding, and `selectModeByRatio`.
2. **Input validation & convention translation:** Verified rejection of null/NaN/inverted inputs and exact `translateToNvidia` / `translateToAmd` parameter mapping.
3. **De-jitter & fail-open behavior:** Verified subpixel de-jitter alignment, safe bypass in `None` mode, and automatic fallback on backend evaluation failure.
