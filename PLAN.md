# EDPE — Architecture & Roadmap (`PLAN.md`)

Authoritative technical roadmap for **EDPE (Elite Dangerous Performance Enhanced)**, a standalone rendering-performance mod for the **2D Direct3D 11 renderer of Elite Dangerous** (`EliteDangerous64.exe`).

- **Governance, build/test commands & engineering rules:** see `AGENTS.md`.
- **Verified current implementation, benchmarks & test inventory:** see `STATUS.md`.
- **Detailed per-phase research & input contracts:** see `docs/`.

---

## 1. Goal & Scope

Add modern temporal reconstruction, Frame Generation, and low-latency pacing to Elite Dangerous without depending on native Cobra engine support:

- **Temporal Upscaling & Anti-Aliasing:** NVIDIA DLAA / DLSS SR, AMD FSR 3.1.2 (D3D11), Native D3D11 TAA / TAAv2, AMD FSR 4.1.2 *(by DoctorEvil)*, DittoSR 0.7.0 *(native D3D11 SM 5.0)*, and Intel XeSS 3.0.2 *(DP4a verified; XMX on Intel Arc awaiting hardware check)* *(shipped, Phases 7–11 & 16)*; NVIDIA DLSS-NR *(Phase 18)*.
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

### Phase 18 — NVIDIA DLSS-NR (Neural Rendering / Ray Reconstruction)
Reference: `docs/phase-18-nvidia-dlss-rr-research.md`.

- **Goal:** Prototype `NVSDK_NGX_Feature_RayReconstruction` (via NGX or D3D12/Streamline bridge) to replace handcrafted temporal/spatial denoisers for specular reflections and ambient lighting alongside SR.
- **Required Cobra Discovery:** Isolate G-Buffer view/world surface normals, roughness/specular material targets, and noisy radiance targets (SSR / ambient lighting) during the deferred pass, paired with DSV #2 depth, motion vectors, jitter, camera matrices, and exposure.
- **Validation & Fallback:** Verify cleaner reflections on cockpit canopies, planetary ice/water, and station interiors; fail open to standard DLSS SR / DLAA whenever G-Buffer targets or Tensor Core support are unavailable.

---

### Phase 19 — Third-Party Mod & Ecosystem Compatibility
Reference: `docs/phase-19-mod-compatibility-research.md`.

Ensure seamless co-existence with **ReShade**, **EDHM (3Dmigoto)**, **RTSS**, **Special K**, and **Steam/Discord** overlays.

- **Proxy DLL Chaining (`edpe.ini` `[Proxy]`):**
  - `[Proxy] ChainDxgiDll` is implemented and forwards DXGI exports to a named chained wrapper (e.g. `dxgi_reshade.dll`), failing open to `system32\dxgi.dll`.
  - Remaining: auto-discovery (`ReShade64.dll`, `dxgi_reshade.dll`, `d3d11_edhm.dll`) and `D3D11CreateDevice*` chaining diagnostics.
- **Critical Pipeline Order:**
  ```mermaid
  flowchart TD
      Scene["Low-Res 3D Scene"] --> Latch["EDPE Latch (Color, DSV #2, CB0, Jitter)"]
      Latch --> EDHM["EDHM / 3Dmigoto Cockpit & HUD Shaders"]
      EDHM --> Recon["EDPE Temporal Reconstruction (DLSS / FSR / XeSS / TAA)"]
      Recon --> UIComp["EDPE UiCompositePass (Native-Res HUD)"]
      UIComp --> ReShade["ReShade Post-Processing"]
      ReShade --> Overlays["EDPE ImGui + ReShade / RTSS Overlays"]
      Overlays --> Present["IDXGISwapChain::Present"]
  ```
  - **ReShade must run post-upscale** (pre-upscale bloom/grain/LUT corrupts temporal history). Document DSV #2 reversed-Z depth alignment for ReShade's Generic Depth add-on.
- **EDHM / 3Dmigoto Resiliency:** Avoid brittle single PS hashes for HUD classification; combine RT format/bind order, depth-stencil & blend states, constant-buffer layout, and optional user hash wildcards so custom cockpit themes stay crisp at native resolution.
- **Cooperative Input & Diagnostics:** Standard `WndProc` subclassing (`SetWindowLongPtrW`/`CallWindowProcW`) preserving ReShade (`Home`), EDHM (`F11`), and flight controls. Detect loaded modules (`ReShade64.dll`, `d3d11.dll`/3Dmigoto, `RTSSHooks64.dll`, `SpecialK64.dll`, `gameoverlayrenderer64.dll`, `DiscordHook64.dll`) and report chaining/hook-order status in `F5` UI and `edpe.log`.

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
- `docs/roadmap-research-overview.md` & `docs/phase-13`..`phase-19-*-research.md` — interop, FG, XeSS, low latency, DLSS-NR, and mod compatibility research.
