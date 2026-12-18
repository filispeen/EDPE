# EDPE — Architecture & Roadmap (`PLAN.md`)

Authoritative technical roadmap for **EDPE (Elite Dangerous Performance Enhanced)**, a standalone rendering-performance mod for the **2D Direct3D 11 renderer of Elite Dangerous** (`EliteDangerous64.exe`).

- **Governance, build/test commands & engineering rules:** see `AGENTS.md`.
- **Verified current implementation, benchmarks & test inventory:** see `STATUS.md`.
- **Detailed per-phase research & input contracts:** see `docs/`.

---

## 1. Goal & Scope

Add modern temporal reconstruction, Frame Generation, and low-latency pacing to Elite Dangerous without depending on native Cobra engine support:

- **Temporal Upscaling, Anti-Aliasing & G-Buffer / Neural Rendering:** NVIDIA DLAA / DLSS SR, AMD FSR 3.1.2 (D3D11), Native D3D11 TAA / TAAv2, AMD FSR 4.1.2 *(by DoctorEvil)*, DittoSR 0.7.0 *(native D3D11 SM 5.0)*, and Intel XeSS 3.0.2 *(DP4a verified; XMX on Intel Arc awaiting hardware check)* *(shipped, Phases 7–11 & 16)*; Neural Rendering (`DLSS-NR`) & G-Buffer Reconstruction *(Phase 18)*.
- **Frame Generation (via D3D11/D3D12 interop):** AMD FSR Frame Generation *(verified)*; NVIDIA Streamline DLSS-G *(verified, capability-gated; Multi Frame Generation on Blackwell awaiting hardware check)*.
- **Low Latency, Frame Pacing & Stability:** Native D3D11 Flip Model (`PRES-01`), `SetMaximumFrameLatency` queue control (`PLAT-03`), VRR-aware `FrameLimiter` + loading stand-down, F7 0.1% Low / jitter / queue telemetry, NVIDIA Reflex (NVAPI D3D11 + Streamline `sl.reflex`/`sl.pcl`), AMD Anti-Lag 2 (DX11/DX12), and D3D12-only Intel XeLL research *(Phase 17)*.
- **Ecosystem & Optimization Tracks:** Proxy chaining (`[Proxy] ChainDxgiDll` prototype shipped) and ReShade / EDHM / 3Dmigoto compatibility *(Phase 19)*; internal CPU/GPU/VRAM Waves 1–4 & `station_opt` hangar culling *(shipped)*; game-side D3D11/DXGI optimization backlog (`docs/elite_dangerous_optimization_roadmap.md`).

Rendering-only scope: never modify gameplay, networking, or anti-cheat behavior.

---

## 2. Core Pipeline & Abstractions

All Elite-specific observation (color, reversed-Z depth, CB0 camera/projection, Halton jitter, camera-depth/kinematic motion vectors, HUD isolation, history resets) is owned by EDPE and shared across all vendor backends.

```mermaid
flowchart TD
    ED["Elite Dangerous (D3D11)"] --> Hooks["EDPE D3D11/DXGI Hooks"]
    Hooks --> Color["Clean Scene Color"]
    Hooks --> Depth["Reversed-Z Depth (DSV #2)"]
    Hooks --> Cam["Camera / Projection (CB0)"]

    Cam --> Jitter["Halton (2,3) Jitter"]
    Jitter --> Motion["MotionPass (R16G16_FLOAT + Direct UAVs)"]
    Color --> Inputs["TemporalFrameInputs"]
    Depth --> Inputs
    Motion --> Inputs

    subgraph Upscalers ["IUpscalerBackend"]
        DLSS["NVIDIA DLAA / DLSS SR"]
        FSR["AMD FSR 3.1.2 (D3D11)"]
        TAA["Native D3D11 TAA / TAAv2"]
        Ditto["DittoSR 0.7.0 (Native D3D11)"]
        DX12SR["D3D12 Bridge SR<br/>(FSR 4.1.2 / XeSS 3.0.2)"]
    end

    Inputs --> DLSS & FSR & TAA & Ditto & DX12SR
    DLSS & FSR & TAA & Ditto & DX12SR --> World["Native-Res HUD-Less World"]

    World --> UIComp["UiLayer / UiCompositePass"]
    World --> Bridge["D3D11D3D12Bridge<br/>(Unified Shared D3D12 + Direct UAVs)"]
    UIComp --> Bridge

    Bridge --> FG{"IFrameGenerationBackend<br/>(AMD FSR FG / NVIDIA DLSS-G)"}
    FG --> Proxy["D3D12ProxyPresenter"]
    UIComp -- "FG Off" --> Present["D3D11 Present"]
    Proxy --> Present
```

### Key Vendor-Neutral Contracts
- **Upscaling (`src/temporal_inputs.h`, `src/upscaler_backend.h`):** `TemporalFrameInputs`, `UpscalerBackend` (`None`, `NvidiaDlss`, `AmdFsr` [3.1.2 / 4.1.2 provider], `Taa`, `BasicTaa`, `DittoSr`, `IntelXess`), `UpscaleMode` (`Native`, `NativeAA`, `Quality`, `Balanced`, `Performance`, `UltraPerformance`), `IUpscalerBackend`, `UpscalerManager`.
- **Frame Generation (`src/fg_backend.h`):** Strictly decoupled from `UpscalerBackend` so cross-vendor SR + FG (e.g. DLSS SR + AMD FSR FG) works whenever vendor capabilities allow. Core types: `FrameGenerationBackend` (`Off`, `AmdFsrFg`, `NvidiaDlssG`), `FrameGenerationInputs` (bridged D3D12 `hudlessColor`, `packedUiColorAndAlpha` / 3-layer UI, `depth`, `motionVectors`, camera matrices, monotonic `frameIndex`, `isPauseOrMenu`), `IFrameGenerationBackend`, `FrameGenerationManager`.
- **Low Latency & Pacing (Phase 17):** Proposed `ILatencyBackend` (`latency_backend.h`) + `LatencyManager` (`latency_manager.h` / `latency_manager.cpp`) decoupling NVIDIA Reflex (NVAPI D3D11 / Streamline `sl.reflex`), AMD Anti-Lag 2 (DX11 / DX12), and Intel XeLL (D3D12-only, P2) from Cobra hooks, arbitrated with `FrameLimiter` (`src/frame_limiter.h` / `src/frame_limiter.cpp`) under a single-owner zero-double-sleep state machine.
- **Control Surface (`src/ui.cpp`, `src/perf_overlay.cpp`):** Dear ImGui (`F5` settings panel, `F7` real-time telemetry HUD). Unsupported options are capability-gated and greyed out with explanations.

---

## 3. Completed Phases (0–16, `v0.0.1`–`v0.9.0`)

Full verified details, shader hashes, GPU timings, and test targets live in `STATUS.md` and `docs/`.

| Phase | Scope | Status | Key Outcome / Artifacts |
|------:|-------|--------|-------------------------|
| 0 | Reconnaissance | Complete | 2D D3D11 pipeline & MRT layout documented (`docs/render-pipeline-observations.md`). |
| 1 | D3D11 / DXGI Injection | Verified | `dxgi.dll` proxy, `Present` hook, Win32+DX11 Dear ImGui (`F5`/`F7`), fail-open lifecycle, `ShaderCache`, `ContextShadowState`. |
| 2 | Resource Census | Complete | `ContextCensus` tracking RT/DSV/SRV binds, 5360/5376B `cb1`, draws, copies (`src/context_census.cpp`). |
| 3 | Scene Depth | Verified | Authoritative DSV #2 (`R32G8X24_TYPELESS`, reversed-Z, clear `0.0`, $B=0.025$). |
| 4 | Camera & Projection | Verified | `parseEliteCamera()` (`src/elite_camera.h`) supporting 5360B (Elite 4.5+) and 5376B (`<= 4.4`) `cb1`; primary camera latched once per frame (`docs/camera-reconstruction.md`). |
| 5 | Projection Jitter | Verified | Halton `(2,3)` subpixel offsets via upstream Cobra hook (`cobra_camera_inject.h`, `4.5+` RVA `0x0594B10` / `<= 4.4` `0x05921F0`) or CB0 fallback; automatic stand-down when inactive. |
| 6 | Motion Vectors | Verified | FXC-precompiled `MotionPass` (`R16G16_FLOAT` + direct shared UAVs) with skybox, `cs_cockpit_tiles`, `WeaponMotionTracker`, `CelestialMotionTracker`, Kabsch SVD `StationMotionTracker`, and optional `ResidualFlowPass`. |
| 7 | Shared Temporal Layer | Verified | `TemporalFrameInputs`, `IUpscalerBackend`, `UpscalerManager`, unit-tested convention translations. |
| 8 | NVIDIA DLAA | Verified | Official NGX SDK (`v310.9.16`), EDPE-owned GUID, ~0.3 ms GPU time at 1440p (`docs/nvidia-dlaa-input-contract.md`). |
| 9 | NVIDIA DLSS SR | Verified | Low-res scene reconstruction (`Quality`–`UltraPerformance`, presets `Auto`/`E`/`J`/`K`/`L`/`M`). |
| 10 | True Render Scaling | Verified | Cobra native `<SSAAMultiplier>` auto-sync (preserving `<SSAAMultiplier>` on default `Mode=0`, disabling in-game AA/FSR1) & depth-dimension detection. |
| 11 | AMD FSR & Native TAA | Verified | Native D3D11 FidelityFX FSR 3.1.2 (`AmdUpscalerBackend`, `docs/amd-fsr-input-contract.md`) + native D3D11 `TaaPass` / `TAAv2`. |
| 12 | Native-Res HUD & Polish | Verified | Pre-HUD clean scene latch, 3-layer `UiLayer` (`hdr`/`ldr`/`mult`, Elite 4.5 hashes) & linear-light `UiCompositePass`, `flare_stab.h` (#32), and TPDF `BloomDither` (`tonemap_dither.h`). |
| 13 | D3D11/D3D12 Interop | Verified | Unified shared `ID3D12Device` `D3D11D3D12Bridge` (NT handles + shared fences + direct `MotionPass` UAVs, ~0.08 ms copy) & `D3D12ProxyPresenter` child Flip-model swapchain (`docs/phase-13-d3d11-d3d12-interop-research.md`). |
| 14 | AMD FSR Frame Gen | Verified | `AmdFsrFgBackend` (DX12 `ffx_api` PrepareV2/FG with `amd_fsr_fg_logic.h` version negotiation), `FgUiPackPass` (`RGBA16F` premultiplied UI), `FgRuntime`, menu stand-down (`docs/phase-14-amd-fsr-frame-generation-research.md`). |
| 15 | NVIDIA Streamline / DLSS-G | Verified (capability-gated) | `NvidiaStreamlineFgBackend` (Streamline v2.14.16: `Reflex`, `PCL`, `DLSS-G`), dynamic capability probing, on-foot HUD (#50) and skinned viewmodel/cockpit (#51) ghosting fixes; clean fail-open on unsupported GPUs (`docs/phase-15-nvidia-streamline-dlssg-research.md`). |
| 16 | XeSS 3.0.2, FSR 4.1.2 & DittoSR 0.7.0 | Verified (except Arc XMX) | **AMD FSR 4.1.2** (`Fsr4Engine`, by DoctorEvil) verified in-game; **DittoSR 0.7.0** (`DittoSrPass`) implemented natively on D3D11 SM 5.0; **Intel XeSS 3.0.2** (`IntelXessEngine`, `libxess.dll` over `D3D11D3D12Bridge`, DP4a + XMX) implemented & DP4a-verified (`docs/phase-16-intel-xess-research.md`). |

Additional shipped subsystems beyond the original 16 phases:
- **Waves 1–4 CPU/GPU/VRAM Optimizations (`docs/v0.8.2-optimizations.md`):** Disk DXBC `ShaderCache`, `ContextShadowState`, FXC `MotionPass` precompilation, `UiBlurPass` zero-copy/scissor, packed TAA/DittoSR targets, lazy VRAM release, and unified D3D12 bridge handoff.
- **Optimized Stations (`src/station_opt.cpp`):** Build-gated hangar exterior culling and D16 sun shadow cascade / deferred sun lighting skip for Elite 4.5 build 337337.
- **UX, Updates & Patch Tools:** `DiscordRpc`, `UpdateChecker` (themed 7s `F1` popup + dual GitHub/Nexus release archives), and game-update maintenance scripts (`docs/game_update_checklist.md`, `tools/findedpeoffsets.java`, `tools/remap_dxbc_hashes.py`).

---

## 4. Active & Upcoming Phases (17–19 & Optimization Backlog)

### Remaining Phase 15–16 Hardware Validation
- **Intel XeSS XMX (`Phase 16A`):** Validate hardware XMX kernel execution on physical Intel Arc GPUs (universal DP4a path is implemented and tested).
- **NVIDIA DLSS-G MFG (`Phase 15`):** Validate `3x`/`4x` Multi Frame Generation on RTX 50+ Blackwell hardware with HAGS / `vkd3d-proton`, keeping Reflex coupled and capability-gated.

---

### Phase 17 — Low-Latency, Frame Pacing & Stability
Reference: `docs/phase-17-low-latency-framework-research.md`.

Eliminates the 2–3 frame D3D11/driver render queue, DWM composition copies, and frametime microstutters across both **standalone D3D11 (`No-FG`)** and **Frame Generation (`FSR-FG`, `DLSS-G`)**, while preserving strict fail-open behavior on Windows 10/11 and Linux/Proton.

- **Shipped Foundations (Verified in `v0.9.0`):**
  - Asynchronous post-`Present` hybrid CPU Game FPS limiter (`src/frame_limiter.h` / `src/frame_limiter.cpp`, `CREATE_WAITABLE_TIMER_HIGH_RESOLUTION` + spin-wait, `[FrameLimiter] GameFpsLimit`).
  - Streamline `sl.reflex` + `sl.pcl` coupled to DLSS-G (`src/nvidia_sl_fg_backend.cpp`, `[FrameGeneration] ReflexBoost`) with `FrameLimiter` mutual exclusion (`src/dxgi_observer.cpp`).
  - D3D12 Flip-model proxy presenter with `ALLOW_TEARING` and MPO Independent Flip when FG is active (`src/d3d12_presenter.h` / `src/d3d12_presenter.cpp`).
  - 360-sample 1% Low FPS telemetry in `F7` HUD (`src/perf_overlay.h` / `src/perf_overlay.cpp`).

- **Phased Implementation Plan (`17.1` → `17.5`):**
  1. **Phase 17.1 (`P0`) — Swapchain & Queue Foundation (`PRES-01`, `PLAT-03`):**
     - Native D3D11 Flip Model upgrade (`[Latency] D3D11FlipModel=0|1`, default `1` on Windows 10 1607+/11 with auto-bypass on older Windows, Wine/Proton, and RenderDoc; `FlipBufferCount=2|3`) in `src/dxgi_observer.cpp` and `src/d3d11_proxy.cpp` (plus hooking `IDXGISwapChain1::Present1`) for Borderless `DXGI_SWAP_EFFECT_FLIP_DISCARD` + `ALLOW_TEARING` / MPO Independent Flip when FG is Off. Guarded against Exclusive Fullscreen (`GetFullscreenState`), `DXGI_PRESENT_TEST`, `renderdoc.dll`, and Wine/Proton; fails open to the unmodified descriptor on error.
     - Fallback `IDXGIDevice1::SetMaximumFrameLatency` control (`[Latency] MaxFrameLatency=0|1|2|3`, Windows-only) capturing `cobraLatency_` at init and restoring it automatically whenever disabled or when Reflex, Anti-Lag 2, or FG activates.
  2. **Phase 17.2 (`P0`) — Pacing Hardening, VRR Auto-Cap & F7 Telemetry:**
     - Add loading-screen / occluded stand-down (`[FrameLimiter] StandDownOnLoading=1`) and VRR-aware auto-cap (`[FrameLimiter] VrrAutoCap=0|1`, formula `R - R^2 / 3600`, divided by FG multiplier `M` when FG is active) to `src/frame_limiter.h` / `src/frame_limiter.cpp`.
     - Implement the single-owner **Pacing Ownership State Machine** (proposed `latency_manager.h` / `latency_manager.cpp`) guaranteeing zero double-sleep across `No-FG`, `FSR-FG`, and `DLSS-G`.
     - Extend `PerfTracker` (`src/perf_overlay.h` / `src/perf_overlay.cpp`) with a 1000-sample 15 Hz ring for **0.1% Low FPS**, **p99 frametime**, **jitter (ms)**, active Flip/Latency badge, and optional vendor queue/PCL breakdown.
  3. **Phase 17.3 (`P0`) — Vendor-Neutral `ILatencyBackend` & Standalone D3D11 SDKs (`PRES-02`):**
     - Introduce proposed `ILatencyBackend` (`latency_backend.h`: `initialize(ID3D11Device*, ID3D12Device*)`, `configure(LatencyMode, maxFpsCap, fgActive)`, `sleep(nextFrameId)`, `setMarker(LatencyMarker, frameId)`, `queryTelemetry()`).
     - **NVIDIA Reflex D3D11:** Dynamic `nvapi64.dll` (`NvAPI_D3D_SetSleepMode`, `NvAPI_D3D_Sleep`, `NvAPI_D3D_SetLatencyMarker`, `NvAPI_D3D_GetLatency`), `On` / `On + Boost`, markers across `dxgi_observer.cpp`, `dinput_proxy.h`/`input_hook.cpp` (deduplicated `InputSample`), and `context_census.cpp` (`RenderSubmitStart` at first primary 3D `cb1` latch), plus `DEV=1` `FlashIndicator` for FLM/LDAT.
     - **AMD Anti-Lag 2 D3D11:** MIT header-only `ffx_antilag2_dx11.h` (`amdxx64.dll` dynamic query, `Update(ctx, enabled, maxFPS)`, `Alt+Shift+L` OSD, fail-open on pre-RDNA / Linux DXVK).
  4. **Phase 17.4 (`P1`) — FG-Coupled D3D12 Latency, Interop Stutter Audit & Opt-In Waitable SwapChain:**
     - **AMD Anti-Lag 2 DX12:** `ffx_antilag2_dx12.h` in `AmdFsrFgBackend` (`maxFPS=0` due to `AntiLag2-SDK#3`, keeping `FrameLimiter` as FPS-cap owner; `MarkEndOfFrameRendering` before FG dispatch; DXGI private-data binding so FSR SDK 2.4+ owns `SetFrameGenFrameType`).
     - **Streamline Unification:** Route `InputSample` into `slPCLSetMarker` and surface `slReflexGetState` (`sl::ReflexState::frameReport[64]`) in F7 HUD.
     - **Interop & Stutter Hardening:** Coalesce `FgRuntime` resize `waitAllGpuIdle()` stalls, audit `D3D11D3D12Bridge::cpuWaitCount()`, investigate the ~175 ms FG-enable DWM transient (`src/fg_integration.cpp`), and optionally add Borderless-only `[Latency] WaitableSwapChain=0|1` (finite `1000 ms` timeout, blocks Exclusive Fullscreen, skipped during FG/Reflex).
  5. **Phase 17.5 (`P2 / Research`) — Intel XeLL (`libxell.dll`, D3D12-Only):**
     - Capability-gated D3D12-only `IntelXeLLBackend` when `D3D11D3D12Bridge` has an active `ID3D12Device` (XeSS 3.0.2 / FSR FG); permanently hidden/disabled in pure No-FG D3D11 mode.

- **Acceptance Criteria & Compatibility:**
  - Single-owner pacing invariant holds across all live `No-FG` / `FSR-FG` / `DLSS-G` / `V-Sync` / `VRR` / `Alt-Tab` / loading transitions with zero double-sleep, zero `DXGI_ERROR_INVALID_CALL`, and zero deadlocks.
  - PresentMon confirms `Hardware: Independent Flip` / `Hardware Composed: Independent Flip` under `PRES-01`, `RenderQueue <= 1` under `PLAT-03`, and `< 3 ms` `osRenderQueueMs` under `PRES-02` in GPU-bound starports/settlements.
  - All new `[Latency]` and `[FrameLimiter]` options default to fail-open (`Off`) and preserve `[FrameGeneration] ReflexBoost` and `[FrameLimiter] GameFpsLimit` backward compatibility; covered by unit tests (`d3d11_flip_model_test`, `max_frame_latency_test`, `frame_limiter_test`, `pacing_arbitration_test`, `perf_overlay_metrics_test`, `latency_backend_test`).

---

### Phase 18 — Neural Rendering (DLSS-NR) & G-Buffer Reconstruction (`18.1` Live DXBC-Verified; `18.2`–`18.3` Implemented & Unit-Tested)
Reference: `docs/phase-18-nvidia-dlss-rr-research.md`.

- **Goal:** Leverage Cobra's verified 4-MRT G-Buffer (`RTV0..3`, `DSV #2`, `SceneCbLayout` 5360/5376B) through a vendor-neutral `GBufferFrameInputs` layer to improve specular stability and temporal reconstruction across **all GPUs** (Windows & Linux/Proton), while preparing clean 3D/G-Buffer inputs for official **NVIDIA DLSS-NR (DLSS 5 — 3D-Guided Neural Rendering, `sl.dlss_nr`)** once its public SDK ships.
- **Explicitly Rejected (No-DXR Raster Fit):** **NVIDIA DLSS-RR (`nvngx_dlssd.dll` / `sl.dlss_d.dll`)**, **AMD FSR Ray Regeneration 1.2.1 (`amd_fidelityfx_denoiser_dx12.dll`)**, legacy `ffx_denoiser`, **NVIDIA NRD** (proprietary license, pre-lighting demodulated only), and **Intel OIDN** are rejected — ray-tracing denoisers make no sense on Cobra's purely rasterized D3D11 pipeline.
- **Phased Execution Plan (`18.1` → `18.3`):**
  1. **Phase 18.1 (`P0`, LIVE DXBC-VERIFIED) — Read-Only G-Buffer & DXBC Verification:** Verified via live Elite Dangerous 4.5.x RenderDoc Pass 23–24 DXBC disassembly (`RTV0` `R10G10B10A2_TYPELESS`/`UNORM` `UAV=1`: `.r` perceptual roughness `clamp(r, 0.05, 1.0)` with GGX `alpha^2 = r^4`, `.gb` Lambert Azimuthal view-space unit normal; `RTV1` `R8G8B8A8_TYPELESS`/`UNORM`: `.rgb` diffuse albedo + `.a` flags; `RTV2` `R8G8B8A8_TYPELESS`/`UNORM` `UAV=1`: `.rgb` specular `F0` + `.a` AO); 100% green `|N| in [0.99, 1.01]` and zero HUD contamination confirmed in `DEV=1` `F5 -> Debug -> Debug View`.
  2. **Phase 18.2 (`P0`/`P1`, IMPLEMENTED) — Cross-Vendor Native D3D11 G-Buffer Enhancements:** Ship G-Buffer-guided reactive/specular masking (`18.2a`, `<= 0.15 ms` at 1440p, reading `RTV0.r`/`RTV0.gb`/`RTV2.rgb` to enhance `OutReactive` for DLSS SR, FSR 3.1.2/4.1.2, XeSS 3.0.2, DittoSR, and TAAv2) and opt-in pre-lighting Geometric Specular Anti-Aliasing (`18.2b`, Tokuyoshi/Kaplanyan projected-space variance filter on `RTV0.r` in GGX `alpha^2 = r^4` space while preserving `RTV0.gba` verbatim, `<= 0.20 ms` at 1440p), both `vkd3d-shader`-compliant.
  3. **Phase 18.3b (`P0`/`P1`, IMPLEMENTED & UNIT-TESTED; AWAITING LIVE RTX 20–50 PROBE) — Direct User-Staged NVIDIA DLSS 5 Neural Rendering (`nvngx_dlssnr.dll`, NGX Feature 18):** Direct integration via `D3D11D3D12Bridge` (lazy NR shared slots), `GBufferUnpackPass` (unpacks Cobra 4.5.x `RTV0..2` to `NormalRough`/`Albedo`/`Material`), and `NvidiaDlssNrBackend` (`_nvngx.dll` NGX Feature 18 proxy with `HookPoint=Render|Upscaled`, `DetailStability`, `Style`, `Intensity`/`LocalStructure`/`LocalTone`, strictly pre-`UiLayer`, zero ReShade/`LumeniteFX`, zero bundled binaries, strict fail-open). See `docs/phase-18-dlss5-nr-abi-spec.md`.
- **Acceptance & Fail-Open:** All G-Buffer hooks remain strictly vendor-neutral and fail open to existing upscalers (`DLSS SR` / `FSR` / `XeSS` / `DittoSR` / `TAAv2`) whenever G-Buffer latches or optional vendor DLLs are unavailable.

---

### Phase 19 — Third-Party Mod & Ecosystem Compatibility
Reference: `docs/phase-19-mod-compatibility-research.md`.

Ensure seamless co-existence with **EDHM-UI / 3Dmigoto**, **ReShade (v5/v6)**, **Special K**, **RTSS**, **Steam / Discord / NVIDIA / AMD overlays**, and **Linux / Proton (DXVK, MangoHud, vkBasalt, Gamescope)** across both `No-FG` (Phase 17 Low Latency) and `FG-Active` (`D3D12ProxyPresenter`).

- **Shipped Foundations (Verified in `v0.9.0`):**
  - `[Proxy] ChainDxgiDll` (`resolveBackendDxgi()` in `src/dxgi_proxy.cpp`, `LoadChainedOrSystemDll()` in `src/system_dll.h`) with self-load protection and fail-open fallback to `System32\dxgi.dll`.
  - Structural frosted-backdrop DXBC detection (`isFrostedBackdropPixelShader()` in `src/dxbc_fanout.h`) and 16 VS-only + 28 paired `(vsHash, psHash)` HUD rules (`src/context_census.cpp`, `src/ui_layer.cpp`).
- **Critical Pipeline Order (`No-FG` vs. `FG-Active`):**
  ```mermaid
  flowchart TD
      Scene["Low-Res 3D Scene + DSV #2"] --> EDHM["Optional EDHM / 3Dmigoto (ChainD3D11Dll)"]
      EDHM --> Recon["EDPE Temporal Reconstruction (DLSS / FSR / XeSS / DittoSR / TAAv2)"]
      Recon --> UIComp["EDPE 3-Layer UiLayer (Native-Res HUD)"]
      UIComp --> Branch{"Frame Generation Active?"}
      Branch -- "No-FG" --> ReShade["Optional ReShade64.dll (ChainDxgiDll, Post-Upscale)"]
      ReShade --> Present11["D3D11 Present (BitBlt / Phase 17.1 Flip Model) + Single-Owner Pacing"]
      Branch -- "FG-Active" --> Bridge["D3D11D3D12Bridge + FgUiPackPass -> FSR FG / DLSS-G"]
      Bridge --> Present12["D3D12ProxyPresenter (EDPE_FgOverlay, System dxgi.dll) + D3D12/Vulkan Overlays"]
  ```
  - **ReShade must run post-upscale** (pre-upscale bloom/grain/LUT corrupts temporal history). Under active FG, `D3D12ProxyPresenter` skips D3D11 `Present` and bypasses `ChainDxgiDll` safely (Windows ReShade + FG requires Phase 19.4 Add-on bridge; on Linux/Proton, `vkBasalt` runs post-DXVK/vkd3d-proton in both `No-FG` and `FG`).
- **Phased Implementation Plan (`19.1` → `19.4`):**
  1. **Phase 19.1 (`P0`) — Proxy Hardening, Cooperative `d3d11.dll` Forwarding & `nvapi64.dll` Isolation:**
     - Add `[Proxy] ReShadeDisableLoadingCheck=1` before `LoadChainedOrSystemDll()`, opt-in `[Proxy] AutoDiscoverProxy=0|1`, and fail-open `DXGIDeclareAdapterRemovalSupport` forwarding.
     - Add `[Proxy] ChainD3D11Dll=Auto|Off|<path>` in `src/d3d11_proxy.cpp` so outer `D3D11CreateDevice*` calls forward to local `d3d11.dll` (fixing the silent EDHM/3Dmigoto bypass) while inner calls (`t_d3d11CreateDepth > 1`) resolve `System32\d3d11.dll`.
     - Pin Phase 17.3 NVAPI Reflex to `LoadSystemDll(L"nvapi64.dll")` (avoiding 3Dmigoto's local `nvapi64.dll` wrapper) and add runtime module scanning (`F5` status + `--- Mod Ecosystem ---` in `edpe.log`, Special K Flip/Waitable stand-down, RTSS/Special K pacing warnings).
  2. **Phase 19.2 (`P0`) — EDHM Tier-1 Context-Gated VS Fallback:**
     - Unify HUD shader matching between `src/context_census.cpp` and `src/ui_layer.cpp`, and arm `[HUD] EdhmCompatMode=Auto|Force|Off` (allowing `VS-only` fallback on paired HUD VS hashes only when Pass 35 HDR HUD phase is latched and `DepthWriteMask == ZERO`).
  3. **Phase 19.3 (`P1`) — `VIS-04` Structural HUD Matcher, Diagnostics & Allowlists:**
     - Add `[HUD] StructuralHudMatch=1` (state-based HUD checks + resolution-independent `renderW/8` blurred `t0` frosted-backdrop exclusion), read-only `d3dx.ini` diagnostics, `[HUD] CustomPixelShaders` / `CustomVertexShaders`, `DEV=1` Pass 35 unmatched shader capture, and documented Linux/Proton `WINEDLLOVERRIDES` / `vkBasalt` / `MangoHud` workflows.
  4. **Phase 19.4 (`P2 / Research`) — ReShade v6 Add-on Bridge for FG & Depth Interop:**
     - Optional `.addon64` companion using `reshade::api::effect_runtime` to run ReShade effects and `Home` menu cleanly alongside `D3D12ProxyPresenter` FG and expose `DSV #2`.

---

### Game-Side Optimization Backlog (`docs/elite_dangerous_optimization_roadmap.md`)
Tracks prioritized D3D11/DXGI fixes and pipeline optimizations beyond the shipped Waves 1–4 internal optimizations, `station_opt`, `flare_stab.h`, and `tonemap_dither.h`:
- **`P0` Quick Wins:** `PRES-01` (Native D3D11 Flip Model when FG is Off), `PRES-02` (Standalone D3D11 Low Latency / Phase 17.3), `PLAT-03` (`SetMaximumFrameLatency` fallback).
- **`P1` High Impact:** `VIS-04` (hash-resilient EDHM HUD detection), `VIS-01` (post-sRGB TPDF dithering on >8-bit targets), `VIS-02` (Pass 06 shadow atlas precision), `GPU-01`/`GPU-02` (settlement/concourse pass simplification & extended state filtering), `PLAT-01`/`PLAT-02` (Linux/Proton DXVK VRAM & live interop profiling).
- **`P2` Research Needed:** `VIS-03` (orbit lines), `GPU-03`/`GPU-04` (env probe/radar amortization & upload stall audit), `PRES-03` (optional 10-bit SDR swapchain).

---

## 5. Deep-Dive Research Index (`docs/`)

- `docs/render-pipeline-observations.md`, `docs/render-passes.md`, `docs/renderdoc-pipeline-analysis.md` — Cobra D3D11 renderer RE.
- `docs/camera-reconstruction.md`, `docs/motion-vector-prototype.md`, `docs/map-jitter-analysis.md`, `docs/motion-pipeline-architecture.md` — camera, jitter, and multi-source motion pipeline.
- `docs/shared-temporal-inputs.md`, `docs/elite-input-conventions.md`, `docs/nvidia-dlaa-input-contract.md`, `docs/amd-fsr-input-contract.md` — temporal input contracts.
- `docs/taa-v2-architecture.md`, `docs/runtime-subsystems-and-config.md`, `docs/linux-proton-and-renderdoc-research.md` — TAAv2, runtime subsystems, `edpe.ini` reference, and Wine/Proton/RenderDoc notes.
- `docs/v0.8.2-optimizations.md`, `docs/elite_dangerous_optimization_roadmap.md`, `docs/game_update_checklist.md` — optimization audit, game-side backlog, and Elite patch update checklist.
- `docs/roadmap-research-overview.md` & `docs/phase-13`..`phase-19-*-research.md` — interop, FG, XeSS, low latency, Phase 18 DLSS-NR / G-Buffer reconstruction, and mod compatibility research.
