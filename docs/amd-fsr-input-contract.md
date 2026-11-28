# AMD FSR Temporal Input Contract

**Updated:** 2026-11-28 (original research: 2026-09-27)  
**Target:** Elite Dangerous Odyssey 2D (Direct3D 11)  
**Implementation:** [`src/temporal_inputs.h`](../src/temporal_inputs.h) (`translateToAmd`), [`src/upscaler_backend.cpp`](../src/upscaler_backend.cpp) (`AmdUpscalerBackend`), [`tools/fetch_ffx_dx11.py`](../tools/fetch_ffx_dx11.py)  
**Status:** `VERIFIED IN-GAME` — Native D3D11 FidelityFX FSR 3.1.2 (Native AA & Super Resolution) active in production; AMD FSR 3.1.6 Frame Generation active over D3D12 interop (see [`phase-14-amd-fsr-frame-generation-research.md`](phase-14-amd-fsr-frame-generation-research.md)); AMD FSR 4.1.2 planned via D3D12 interop (Phase 16B).

---

## 1. SDK-Documented Inputs and Boundary

- FSR 3.1 receives current-frame color and single-component depth at render resolution, 2D motion at render resolution by default, and an output at presentation resolution. Motion describes a current pixel's position in the previous frame in screen pixels (`prev - cur`). `motionVectorScale` converts stored units into that convention.
- Render-resolution color and depth reflect the applied subpixel Halton `(2,3)` jitter; motion excludes jitter. The applied jitter offset is passed at dispatch in render-pixel units. A camera cut or teleport sets `reset = true` for its first frame.
- Creation flags describe inverted and infinite depth independently (`FFX_FSR3UPSCALER_ENABLE_DEPTH_INVERTED`, `FFX_FSR3UPSCALER_ENABLE_DEPTH_INFINITE`), along with HDR and auto-exposure (`FFX_FSR3UPSCALER_ENABLE_HIGH_DYNAMIC_RANGE`, `FFX_FSR3UPSCALER_ENABLE_AUTO_EXPOSURE`).
- Reactive and transparency/composition masks are optional inputs with distinct meanings; supplying a reactive mask reduces ghosting on emissive and disoccluded regions. Frame delta is passed in milliseconds.
- Official AMD FidelityFX SDK 2.x signed DLLs (`ffx_api`) target DirectX 12 (used by EDPE for Phase 14 Frame Generation and planned Phase 16B FSR 4.1.2). For zero-interop D3D11 upscaling, EDPE uses the pinned native D3D11 FidelityFX FSR 3.1.2 backend (`external/ffx-dx11`, fetched and built by `tools/fetch_ffx_dx11.py`).

---

## 2. Verified Production Mapping in EDPE (`VERIFIED`)

Implemented in `AmdUpscalerBackend` (`src/upscaler_backend.cpp`) behind PIMPL isolation so FidelityFX host headers never leak into Cobra hooks:

| EDPE `TemporalFrameInputs` | `AmdFsrInputParams` / `FfxFsr3Upscaler` Field | Verified Production Configuration |
| :--- | :--- | :--- |
| `color` (pre-HUD scene) | `dispatchDesc.color` | Sub-native inputs copied with `copyWithSubNativeEdgeClamp` (clamping 1 px right/bottom border to prevent Cobra atmosphere edge ringing). |
| `depth` (`DSV #2` / canonical `R32_FLOAT`) | `dispatchDesc.depth` + creation flags | `FFX_FSR3UPSCALER_ENABLE_DEPTH_INVERTED \| FFX_FSR3UPSCALER_ENABLE_DEPTH_INFINITE` (matches reversed-Z, $B = 0.025$, clear `0.0`). |
| `motionVectors` (`R16G16_FLOAT`) | `dispatchDesc.motionVectors`, `motionVectorScale` | Current-to-previous render pixels (`+Y` down, unjittered) from compute `MotionPass` + optional `ResidualFlowPass`. Scale defaults to `(1.0, 1.0)`. |
| `reactiveMask` (`R8_UNORM`) | `dispatchDesc.reactive` | Supplied from `MotionPass` `OutReactive` (disocclusion + emissive RTV3 scaled by `[Motion] EmissiveReactiveScale`, default `0.85`). |
| `colorIsHdr` | Creation flags | When `colorIsHdr == true`, enables `FFX_FSR3UPSCALER_ENABLE_HIGH_DYNAMIC_RANGE \| FFX_FSR3UPSCALER_ENABLE_AUTO_EXPOSURE`. |
| `jitterX`, `jitterY` | `dispatchDesc.jitterOffset` | Halton `(2,3)` render-pixel offsets via `translateToAmd()`. |
| `frameTimeMs`, `reset` | `dispatchDesc.frameTimeDelta`, `dispatchDesc.reset` | Frame delta in ms; `reset = true` on camera cuts / scene transitions. |
| `FsrVelocityFactor` (`edpe.ini`) | `FFX_FSR3UPSCALER_CONFIGURE_UPSCALE_KEY_FVELOCITYFACTOR` | Configurable via `[Upscaler] FsrVelocityFactor` (clamped `[0.0, 1.0]`, default `0.50`). |
| Post-sharpening | `dispatchDesc.enableSharpening = false` | FSR internal RCAS is disabled; EDPE applies unified post-upscale sharpening via `SharpenPass` / `UiLayer` (`[Upscaler] Sharpness`). |
| Texture Mip LOD Bias | `SamplerBiasManager` | Automatic `log2(renderWidth / outputWidth) + MipLodBiasOffset` remapped lock-free in `PSSetSamplers`. |

---

## 3. Lifecycle & Fail-Open Guarantees

- **Scratch & Context Management:** Managed via `ffxGetScratchMemorySizeDX11(FFX_FSR3UPSCALER_CONTEXT_COUNT)` and `ffxGetInterfaceDX11`. Contexts are cleanly destroyed and recreated on render/output dimension or HDR-flag changes.
- **Native UI Separation:** Clean pre-HUD scene color is upscaled first; cockpit holographic HUD and 2D menus are composited post-upscale at native resolution via `UiLayer` / `UiCompositePass`.
- **Fail-Open:** If FidelityFX initialization or `ffxFsr3UpscalerContextDispatch` fails, `UpscalerManager` stands down reconstruction, disables jitter, restores the original game frame, and presents normally. Verified in `tests/temporal_inputs.cpp` and `tests/upscaler_dejitter_test.cpp`.
