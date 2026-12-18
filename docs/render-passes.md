# EDPE Render Passes & Pipeline Architecture

**Updated:** 2026-12-18 (original census: 2026-10-19)  
**Target:** Elite Dangerous Odyssey (2D Direct3D 11 + D3D11↔D3D12 Interop)  
**Status:** `VERIFIED` (Audited directly against `src/` on branch `feat/phase-17`).

This document provides the complete reference of all render and compute passes in EDPE: how Cobra engine passes are observed and intercepted, and how EDPE's temporal reconstruction, native UI, Frame Generation, and diagnostic passes execute.

---

## 1. High-Level Frame Lifecycle & Pass Execution Order

Each frame executes across two major stages:
1. **Engine Pass Interception (`ID3D11DeviceContext` / `ID3D11Device` Hooks):** Observes constant-buffer uploads (`CbMapBounce` + camera extraction + Halton jitter), sampler creation/binding (`SamplerBiasManager`), G-buffer binding, deferred lighting, viewmodel/celestial/station draws (`WeaponMotionTracker`, `CelestialMotionTracker`, `StationMotionTracker`), loading-screen hologram replacement (`LoadingMeshReplacer`), and live native-resolution HUD draws (`UiLayer`).
2. **EDPE Reconstruction & Presentation Pipeline (Inside `observedPresent`):** Executes compute motion vectors + optional residual optical flow, temporal reconstruction (NVIDIA DLSS/DLAA, AMD FSR 3.1.2 / 4.1.2, Intel XeSS 3.0.2, DittoSR 0.7.0, classic TAA, or Native D3D11 TAAv2), post-upscale sharpening & bloom dithering, native 3-layer UI composition, optional debug views (`DEV=1` via `F5 -> Debug -> Debug View` / `F9`), optional D3D11↔D3D12 Frame Generation (`AMD FSR FG` / `NVIDIA DLSS-G`), Dear ImGui (`F5`/`F7`), `Present` (with optional D3D11 Flip Model & `MaxFrameLatency`), and post-`Present` low-latency pacing (`LatencyManager` / `ILatencyBackend` / `FrameLimiter`).

```mermaid
flowchart TD
    subgraph CobraEngine["Phase 1: Cobra Engine Rendering (Intercepted via D3D11 Hooks)"]
        CBMap["CB1/CB0 Map/Unmap (5360/5376B & 192/208B)<br/>CbMapBounce + Camera Latch + Halton Jitter<br/>(or Upstream CobraCameraInject)"]
        Samplers["PSSetSamplers<br/>SamplerBiasManager (MipLODBias + 16x Aniso)"]
        GBuffer["4-MRT G-Buffer + Reversed-Z DSV #2<br/>+ WeaponMotionTracker (SO 0x10)<br/>+ Celestial / Station Trackers"]
        Lighting["Deferred Lighting -> Clean Pre-HUD HDR (R11G11B10F)"]
        HudRedirect["Live Cockpit HUD & Menu Redirection<br/>UiLayer (HDR / LDR / Multiply) + Tonemap Re-issue<br/>+ Visor Delta + Holo Remap + Supercruise Bars"]
    end

    subgraph EdpePresent["Phase 2: EDPE Reconstruction & Presentation (Inside observedPresent)"]
        MotionGen["Pass 1: Compute MotionPass<br/>OutMotion (R16G16F), OutDepth (R32F),<br/>OutClass (R8_UINT), OutReactive (R8_UNORM)"]
        RFlow["Pass 1b: ResidualFlowPass (Optional)<br/>5-Pass Sparse Coarse-to-Fine Optical Flow"]
        UpscaleEval["Pass 2: Temporal Reconstruction<br/>DLSS / FSR 3.1.2 & 4.1.2 / XeSS 3.0.2 / DittoSR 0.7.0 / TAA & TAAv2"]
        Sharpen["Pass 2b: SharpenPass (Optional)<br/>Post-Upscale HDR/LDR Sharpening"]
        UiComp["Pass 3: Native UI Composition<br/>UiLayer::composite / UiCompositePass"]
        DebugViews["Pass 4: Optional Debug Views (DEV=1)<br/>JitterDebugPass / HudDebugPass / MotionClassDebugPass"]
        FG["Pass 5: Optional Frame Generation (Phases 13-15)<br/>FgUiPackPass -> D3D11D3D12Bridge -> AMD FSR FG / NVIDIA DLSS-G<br/>-> D3D12ProxyPresenter"]
        ImGui["Pass 6: Dear ImGui (F5) & Perf HUD (F7)"]
        Present["IDXGISwapChain::Present"]
        Limiter["Post-Present: LatencyManager & FrameLimiter<br/>(NVAPI Reflex / Anti-Lag 2 DX11 / VRR Cap / Stand-Down)"]
    end

    CBMap --> Samplers --> GBuffer --> Lighting --> HudRedirect --> MotionGen
    MotionGen --> RFlow --> UpscaleEval --> Sharpen --> UiComp --> DebugViews --> FG --> ImGui --> Present --> Limiter
```

---

## 2. Engine Passes Observed & Intercepted by EDPE

### Pass 0: Dynamic Camera Constant Buffer Upload, Bounce Pool & Jitter Injection
- **Modules:** [`src/context_census.cpp`](../src/context_census.cpp), [`src/elite_camera.h`](../src/elite_camera.h), [`src/temporal_math.h`](../src/temporal_math.h), [`src/cb_map_bounce.h`](../src/cb_map_bounce.h), [`src/cobra_camera_inject.h`](../src/cobra_camera_inject.h).
- **Hook mechanism:** `VTableHook` / `CodeHook` replaces `ID3D11DeviceContext::Map` (slot 14) and `Unmap` (slot 15), or optionally uses upstream Cobra RVA hooks (`[Jitter] Mode=auto|upstream|d3d11`).
- **Adaptive Bounce Pool (`CbMapBounce`):** Redirects eligible `Map(WRITE_DISCARD)` buffers (`192 B`, `208 B`, `272..4096 B`, `5376 B`) through an 8-slot 64-byte-aligned cached RAM pool on Wine/DXVK or slow WC BAR drivers before flushing sequentially to the real pointer on `Unmap`.
- **Camera Extraction & Jitter:**
  - Parses 5376-byte `CB0` via `parseEliteCamera` / `parseEliteCameraWithCb1Fallback` (handling planetary-surface `cb1[277..279]` rotation splits and `cb1[35..38]` ADS viewmodel vs world disambiguation).
  - Rejects planar cockpit reflections, `512×512` radar sub-renders, and spinning settlement beacons via `isReflectionOrAuxiliaryCamera` and `isMainCameraGeometryValid`.
  - Injects Halton `(2,3)` subpixel jitter into `cb1[270..273]` (`words[1080..1095]`) and 192/208-byte `cb0[4..7]` (using `DeferredCb0ViewportJitterScope` when `hasLargeEliteTransposeTranslation` detects Galaxy Map float32 cancellation).

### Pass 0b: Sampler Mip LOD Bias & Anisotropy (`SamplerBiasManager`)
- **Modules:** [`src/sampler_bias_manager.h`](../src/sampler_bias_manager.h), [`src/sampler_bias_manager.cpp`](../src/sampler_bias_manager.cpp), [`src/d3d11_proxy.cpp`](../src/d3d11_proxy.cpp).
- **Operation:** Registers eligible linear/anisotropic samplers at `CreateSamplerState` (up to 512) and remaps them lock-free in `PSSetSamplers` to apply `log2(renderWidth / outputWidth) + MipLodBiasOffset` (clamped `>= -0.25` for native 1.0× TAA) and optional 16× anisotropy (`[TAA] ForceAniso16x=1`).

### Pass 1: Main Scene 4-MRT Geometry Pass (G-Buffer) & Object Motion Trackers
- **Trigger:** `OMSetRenderTargets` binds 4 simultaneous RTVs + reversed-Z depth `DSV #2`:
  - **RTV0:** `R10G10B10A2_UNORM` (Albedo / specular)
  - **RTV1:** `R8G8B8A8_UNORM` (World normals)
  - **RTV2:** `R8G8B8A8_UNORM` (Roughness / metalness)
  - **RTV3:** `R11G11B10_FLOAT` (HDR Emissive / illumination — also fed to `MotionPass` for reactive mask generation)
  - **DSV #2:** `R32G8X24_TYPELESS` / `D32_FLOAT_S8X24_UINT` (Reversed-Z: near `1.0`, far `0.0`, $B = 0.025$)
- **Companion Dynamic Object Trackers (see [`motion-pipeline-architecture.md`](motion-pipeline-architecture.md)):**
  - `WeaponMotionTracker` (`src/weapon_motion.cpp`): D3D11 Stream-Output capture of stencil `0x10` opaque first-person weapon/tool draws (24 MiB double-buffered SO pool).
  - `CelestialMotionTracker` (`src/celestial_motion.cpp`): Supercruise planet body tracking (`Status.json` bit 4 gate, VS `0xE409CC47AB266661` on 4.5+ / `0x72BDD292154158AD` legacy).
  - `StationMotionTracker` (`src/station_motion.cpp`): Rigid-body cluster solver over Cobra's 336-byte `t33` instance pool for rotating starports.
  - `LoadingMeshReplacer` (`src/loading_mesh.cpp`): Optional skinned-mesh replacement for the `indexCount = 231870` loading hologram (`[LoadingScreen]`).

### Pass 2: Deferred Lighting & Pre-HUD Clean Scene Color
- Cobra transitions from 4-MRT to single `RTV0` (`R11G11B10_FLOAT` HDR or `R8G8B8A8_UNORM` LDR) for clustered deferred lighting, post-processing, and tonemapping.
- Built-in FXAA/MLAA/SMAA post-process passes are blocked while EDPE temporal reconstruction is active.
- EDPE latches the clean pre-HUD scene color (`s_clean_hdr_scene_texture` / `scene_ldr_source`) and applies `copyWithSubNativeEdgeClamp` on sub-native inputs.

### Pass 3: Live Native-Resolution Cockpit HUD & Menu Redirection (`UiLayer`)
- **Modules:** [`src/ui_layer.h`](../src/ui_layer.h), [`src/ui_layer.cpp`](../src/ui_layer.cpp), [`src/shaders/ui_layer_composite_cs.hlsl`](../src/shaders/ui_layer_composite_cs.hlsl).
- Intercepts matched Pass 35 cockpit holographic HUD draws and redirects them at **native output resolution** (with subpixel projection unjittering) into three offscreen layers: `hdrLayerTex_` (`R16G16B16A16_FLOAT`), `ldrLayerTex_` (`R8G8B8A8_UNORM`), and `multLayerTex_` (`R8G8B8A8_UNORM`).
- Excludes frosted blurred-scene HUD backdrops (`0x59A23EE4E4F29063` / `0x72B92CF7CB0182D0` on 4.5+; legacy `0xA4D03619D631B186` / `0x0146ABCC53240479`, Issue #34) and pre-sky planetary rings (Issue #11) from `hdrLayerTex_`.
- Supports **Tonemap Re-issue** (`E = T(H)` + `blackFloorCs_`), **3D Hologram `cb13` remap** (`beginHoloRemap`), **Supercruise Bars Geometry Shader** (`beginSupercruiseBars`), and **On-foot Helmet Visor Delta** (`EID 18188`).

---

## 3. Custom EDPE Render & Compute Passes (Executed During `Present`)

Executed in sequence inside [`observedPresent`](../src/dxgi_observer.cpp):

### Pass 1: Compute Motion Vector Generation (`edpe::MotionPass`)
- **Modules:** [`src/motion_pass.h`](../src/motion_pass.h), [`src/motion_pass.cpp`](../src/motion_pass.cpp), [`src/motion_shader.h`](../src/motion_shader.h).
- **Dispatch:** `[numthreads(8, 8, 1)]` compute shader (+ `[16, 16, 1]` `cs_cockpit_tiles` pre-pass) isolated via `ID3DDeviceContextState`.
- **Outputs:** `OutMotion` (`R16G16_FLOAT`, `prev - cur` render pixels), `OutDepth` (`R32_FLOAT`, canonical world-near reversed-Z), `OutClass` (`R8_UINT`, 8 `MotionPixelClass` categories), and `OutReactive` (`R8_UNORM`, disocclusion + emissive RTV3 reactive mask).

### Pass 1b: Sparse Coarse-to-Fine Residual Optical Flow (`edpe::ResidualFlowPass`, Optional)
- **Modules:** [`src/residual_flow_pass.h`](../src/residual_flow_pass.h), [`src/residual_flow_pass.cpp`](../src/residual_flow_pass.cpp), [`src/residual_flow_shader.h`](../src/residual_flow_shader.h).
- **Gating:** Opt-in via `[Motion] ResidualFlow=1` (default `0`). Runs 5 compute passes (`pyr0`, `pyr1`, `coarse`, `refine`, `apply`) on Modded TAA and AMD FSR to refine confidence-gated moving unvectored world objects while protecting `Sky`, `CockpitStatic`, `Weapon`, `Celestial`, `OffscreenFG`, and `Reset` classes (bypassed on NVIDIA DLSS and classic TAA).

### Pass 2: Temporal Reconstruction / Upscaling (`edpe::UpscalerManager`)
- **Modules:** [`src/upscaler_backend.h`](../src/upscaler_backend.h), [`src/upscaler_backend.cpp`](../src/upscaler_backend.cpp), [`src/ngx_context.cpp`](../src/ngx_context.cpp), [`src/taa_pass.cpp`](../src/taa_pass.cpp).
- **Backends:**
  1. **NVIDIA DLSS / DLAA (`NvidiaUpscalerBackend`):** Official NGX `v310.9.16`, Presets `Auto` (`K`/`M`/`L` per mode)/`E`/`J`/`K`/`L`/`M` (with fail-safe fallback to `K` & DRS override detection).
  2. **AMD FidelityFX FSR 3.1.2 & 4.1.2 (`AmdUpscalerBackend`, `Fsr4Engine`):** Native D3D11 FSR 3.1.2 compute pipeline (`reactiveMask`, configurable `FsrVelocityFactor`) and D3D11↔D3D12 bridged AMD FSR 4.1.2.
  3. **Intel XeSS 3.0.2 (`IntelXessEngine`):** Dynamic `libxess.dll` over `D3D11D3D12Bridge` (XMX on Intel Arc, DP4a cross-vendor).
  4. **DittoSR 0.7.0 (`DittoSrPass`):** Native D3D11 SM 5.0 4-pass compute temporal upscaler with fused motion and CAS/RCAS sharpening.
  5. **Native D3D11 TAA & TAAv2 (`TaaUpscalerBackend` / `TaaPass`):** Classic single-pass TAA and 5-pass compute TAAv2 (`prepass`, `patch_div`, `resolve`, non-feedback `post_rcas`, `debug`). See [`taa-v2-architecture.md`](taa-v2-architecture.md).
- **Post-Sharpening (`SharpenPass`):** Optional HDR/LDR post-upscale sharpening (`src/sharpen_pass.cpp`).
- **Async GPU Timing:** Measured via non-blocking disjoint timestamp query ring (`timingRing_`).

### Pass 3: Native UI Composition (`UiLayer` / `UiCompositePass`)
- **Modules:** [`src/ui_layer.cpp`](../src/ui_layer.cpp), [`src/ui_composite_pass.cpp`](../src/ui_composite_pass.cpp).
- Composites the 3-layer native HUD (`hdrLayerTex_`, `ldrLayerTex_`, `multLayerTex_`), visor delta (`tVisorLdr - tCleanLdr`), and 2D menu overlays onto the reconstructed 3D world via `UiLayer::composite()` (CS UAV) or `UiLayer::compositeToRtv()` (direct PS RTV).

### Pass 4: Diagnostic Debug Views (`DEV=1`, `F5 -> Debug -> Debug View` / `F9`)
- **Subpixel Jitter Debug View (`JitterDebugPass` + `JitterViewRecorder`):** Fullscreen subpixel jitter visualization + 5-second `F9` luminance/exposure correlation recorder (`jitter_view.log`).
- **Cockpit HUD & UI Debug View (`HudDebugPass`):** 5 visual modes (`0`=Combined, `1`=Cockpit HUD Only, `2`=Menu Diff Only, `3`=Split Heatmap, `4`=Binary Mask).
- **Motion Class Debug View (`MotionClassDebugPass`):** 8-class color overlay + GPU compute histogram (`MotionClassStats`).
- **TAAv2 Debug Views (`[TAA] DebugView=1..4`):** Disocclusion, Thin-Feature Lock, Luma Instability, Sample Count (strictly read-only outside temporal history).

### Pass 5: D3D11↔D3D12 Interop & Frame Generation (Phases 13–15, Optional)
- **Modules:** [`src/fg_ui_pack_pass.cpp`](../src/fg_ui_pack_pass.cpp), [`src/d3d12_bridge.cpp`](../src/d3d12_bridge.cpp), [`src/d3d12_presenter.cpp`](../src/d3d12_presenter.cpp), [`src/fg_backend.cpp`](../src/fg_backend.cpp), [`src/amd_fsr_fg_backend.cpp`](../src/amd_fsr_fg_backend.cpp), [`src/nvidia_sl_fg_backend.cpp`](../src/nvidia_sl_fg_backend.cpp), [`src/fg_integration.cpp`](../src/fg_integration.cpp).
- `FgUiPackPass` packs `UiLayer` into premultiplied UI; `D3D11D3D12Bridge` shares HUD-less color, canonical `R32_FLOAT` depth, `R16G16_FLOAT` MVs, and packed UI via NT handles + `ID3D11Fence`/`ID3D12Fence`; `AmdFsrFgBackend` (verified in-game 2×) or `NvidiaStreamlineFgBackend` (capability-gated) presents through `D3D12ProxyPresenter`.

### Pass 6: Dear ImGui (`F5`), Performance HUD (`F7`), `Present` & Low-Latency Pacing
- **Modules:** [`src/ui.cpp`](../src/ui.cpp), [`src/perf_overlay.cpp`](../src/perf_overlay.cpp), [`src/latency_manager.cpp`](../src/latency_manager.cpp), [`src/frame_limiter.cpp`](../src/frame_limiter.cpp), [`src/d3d11_flip_model.h`](../src/d3d11_flip_model.h), [`src/max_frame_latency.cpp`](../src/max_frame_latency.cpp).
- Renders the `F7` real-time frametime graph & pacing/latency HUD (66.66 ms rate-limited, including 1% / 0.1% lows, jitter, Flip/MPO & vendor latency breakdown) and `F5` settings panel (plus optional `DEV=1` Reflex Flash Indicator), calls `IDXGISwapChain::Present` (with Flip Model `ALLOW_TEARING` when active), and executes single-owner post-`Present` pacing via `LatencyManager::onPostPresent` (NVAPI Reflex D3D11, AMD Anti-Lag 2 DX11, or `FrameLimiter` with VRR auto-cap and loading/watchdog stand-down).

---

## 4. Summary Matrix of All Render & Compute Passes

| Pass | Phase / Trigger | Type | Inputs | Outputs | Implementation |
| :--- | :--- | :--- | :--- | :--- | :--- |
| **CB Upload, Bounce & Jitter** | Pre-Pass (`Map`/`Unmap` or RVA) | Hook | Dynamic `CB0` (`5376B`, `192/208B`) | Jittered CB / cached camera | [`context_census.cpp`](../src/context_census.cpp), [`cb_map_bounce.h`](../src/cb_map_bounce.h), [`cobra_camera_inject.h`](../src/cobra_camera_inject.h) |
| **Sampler Mip Bias** | `CreateSamplerState` / `PSSetSamplers` | Hook | Game `ID3D11SamplerState` | Biased / 16× Aniso variants | [`sampler_bias_manager.cpp`](../src/sampler_bias_manager.cpp) |
| **4-MRT G-Buffer & Trackers** | `OMSetRenderTargets` / `Draw*` | Hook | Scene geometry, stencil `0x10`/`0x80`, `t33` | `DSV #2`, `RTV3`, `WeaponMotion`, `CelestialRecord[]` | [`weapon_motion.cpp`](../src/weapon_motion.cpp), [`celestial_motion.cpp`](../src/celestial_motion.cpp), [`station_motion.cpp`](../src/station_motion.cpp) |
| **Live HUD Redirection** | Pass 35 `Draw*` / Pass 52 Tonemap | Hook | Matched HUD draws, visor `EID 18188` | `hdrLayerTex_`, `ldrLayerTex_`, `multLayerTex_` | [`ui_layer.cpp`](../src/ui_layer.cpp) |
| **Compute MotionPass** | `Present` (`tryTemporalUpscale`) | Compute | Depth, PrevDepth, Camera, Weapon, Celestial, Emissive | `OutMotion`, `OutDepth`, `OutClass`, `OutReactive` | [`motion_pass.cpp`](../src/motion_pass.cpp) |
| **ResidualFlowPass** | `Present` (Optional) | Compute (5-pass) | Color, Base MV, Depth, `OutClass` | Refined `OutMotion` (`R16G16F`) | [`residual_flow_pass.cpp`](../src/residual_flow_pass.cpp) |
| **Temporal Upscaler** | `Present` (`tryTemporalUpscale`) | Vendor / Compute | `TemporalFrameInputs` | Reconstructed world | [`upscaler_backend.cpp`](../src/upscaler_backend.cpp), [`ngx_context.cpp`](../src/ngx_context.cpp), [`taa_pass.cpp`](../src/taa_pass.cpp) |
| **Post-Upscale Sharpen** | `Present` (Optional) | VS/PS | Reconstructed world | Sharpened world | [`sharpen_pass.cpp`](../src/sharpen_pass.cpp) |
| **Native UI Composite** | `Present` (`tryTemporalUpscale`) | CS / PS | Reconstructed world + 3-layer UI + Visor delta | Composited backbuffer | [`ui_layer.cpp`](../src/ui_layer.cpp), [`ui_composite_pass.cpp`](../src/ui_composite_pass.cpp) |
| **Debug Views (`F5 Debug`/`F9`)** | `Present` (`DEV=1`) | VS/PS/CS | Color, History, MV, `OutClass`, HUD layers | Diagnostic backbuffer + logs/histograms | [`jitter_debug_pass.cpp`](../src/jitter_debug_pass.cpp), [`hud_debug_pass.cpp`](../src/hud_debug_pass.cpp), [`motion_class_debug_pass.cpp`](../src/motion_class_debug_pass.cpp) |
| **Frame Generation** | `Present` (Phases 13–15) | D3D12 Interop | Shared HUD-less, Depth, MV, Packed UI | Interpolated D3D12 Flip Swapchain | [`fg_integration.cpp`](../src/fg_integration.cpp), [`amd_fsr_fg_backend.cpp`](../src/amd_fsr_fg_backend.cpp), [`nvidia_sl_fg_backend.cpp`](../src/nvidia_sl_fg_backend.cpp) |
| **ImGui, Perf HUD & Latency Pacing** | `Present` (`UiOnPresent` / tail) | DX11 / CPU / Vendor | ImGui draw lists, telemetry, pacing state | Final frame + single-owner paced next frame | [`ui.cpp`](../src/ui.cpp), [`perf_overlay.cpp`](../src/perf_overlay.cpp), [`latency_manager.cpp`](../src/latency_manager.cpp), [`frame_limiter.cpp`](../src/frame_limiter.cpp) |

---

## 5. Related Deep-Dive References

- Empirical RenderDoc pass-by-pass census (`menu.rdc` vs `gameplay.rdc`): [`renderdoc-pipeline-analysis.md`](renderdoc-pipeline-analysis.md)
- TAAv2 5-pass compute design: [`taa-v2-architecture.md`](taa-v2-architecture.md)
- MotionPass, Weapon/Celestial/Station trackers & ResidualFlow: [`motion-pipeline-architecture.md`](motion-pipeline-architecture.md)
- Runtime subsystems, Cobra injection, CbMapBounce, SamplerBias, FrameLimiter & `edpe.ini`: [`runtime-subsystems-and-config.md`](runtime-subsystems-and-config.md)
