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
- **Low Latency:** NVIDIA Reflex (On / On+Boost) and AMD Anti-Lag / Anti-Lag 2 — standalone and coupled with FG *(Phase 17)*.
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
- **Low Latency (Phase 17):** `ILatencyBackend` decoupling NVIDIA Reflex (NvAPI / Streamline) and AMD Anti-Lag / Anti-Lag 2 from hooks.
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

### Phase 17 — Low-Latency Framework (NVIDIA Reflex & AMD Anti-Lag / Anti-Lag 2)
Reference: `docs/phase-17-low-latency-framework-research.md`.

Eliminates the 2–3 frame D3D11/driver render queue in GPU-bound scenes (starports, settlements, asteroid belts, Conflict Zones) both **standalone** (Native/DLAA/DLSS/FSR/XeSS/TAA) and **coupled with Frame Generation**.

- **NVIDIA Reflex (`NvidiaReflexBackend`):**
  - Native D3D11 via NvAPI (`NvAPI_D3D_SetSleepMode`, `NvAPI_D3D_Sleep`, `NvAPI_D3D_SetLatencyMarker`); delegate to `sl.reflex` when Streamline DLSS-G is active.
  - Modes: `Off`, `On` (sleep pacing before input sampling), `On + Boost` (max GPU clock pinning).
  - Markers: `SIMULATION_START` (message pump), `INPUT_SAMPLE` (prior to mouse/KB/DirectInput/RawInput polling), `SIMULATION_END`, `RENDER_SUBMIT_START`, `RENDER_SUBMIT_END`, `PRESENT_START`, `PRESENT_END`. Dispatch `NvAPI_D3D_Sleep` before `SIMULATION_START`/`INPUT_SAMPLE`.
  - Optional 16×16 white flash box on left click for NVIDIA Reflex Analyzer / LDAT.
- **AMD Anti-Lag / Anti-Lag 2 (`AmdAntiLagBackend`):**
  - Driver-level Anti-Lag (ADLX) and Anti-Lag 2 SDK (`amd_anti_lag.h` / `amdAntiLag2SetLatencyMarker`, native D3D11 & D3D12).
  - Modes: `Off`, `Anti-Lag`, `Anti-Lag 2`.
- **Vendor-Neutral Interface (`ILatencyBackend`):**
  ```cpp
  enum class LatencyMode { Off, On, OnBoost, AntiLag2 };
  enum class LatencyMarker {
      SimulationStart, SimulationEnd, InputSample,
      RenderSubmitStart, RenderSubmitEnd, PresentStart, PresentEnd
  };
  struct LatencyTelemetry {
      float gameToRenderLatencyMs, simToPresentLatencyMs, renderSubmitLatencyMs, driverQueueLatencyMs;
      bool reflexAvailable, antiLagAvailable, antiLag2Available;
  };
  class ILatencyBackend {
  public:
      virtual ~ILatencyBackend() = default;
      virtual bool Initialize(ID3D11Device* device) = 0;
      virtual void Shutdown() = 0;
      virtual bool SetMode(LatencyMode mode) = 0;
      virtual void SetMarker(LatencyMarker marker, uint64_t frameId) = 0;
      virtual void Sleep() = 0;
      virtual LatencyTelemetry GetTelemetry() = 0;
  };
  ```
- **Detection, Config & UI:** Auto-detect adapter PCI vendor (`0x10DE` / `0x1002` / `0x8086`), grey out unsupported vendor modes, fail open on SDK/driver errors. Persist in `edpe.ini` (`[Latency] Mode=1`, `FlashIndicator=0`). Display latency metrics in `F5` UI and status indicator (`Reflex: BOOST` / `Anti-Lag 2`) in `F7` HUD.
- **Optional D3D11 Flip Model Upgrade (`edpe.ini` `[Latency] D3D11FlipModel`):** Upgrade Cobra's borderless/windowed BitBlt swapchain (`R8G8B8A8_UNORM`, `SampleDesc.Count == 1`) in `src/dxgi_observer.cpp` to `DXGI_SWAP_EFFECT_FLIP_DISCARD` + `DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING` so Windows 10 / LTSC (and Win11 without Windowed Optimizations) promote borderless presentation to **Independent Flip** bypassing DWM even when Frame Generation is off. Preserve `ALLOW_TEARING` across `ResizeBuffers`, guard `DXGI_PRESENT_ALLOW_TEARING` against fullscreen (`GetFullscreenState == TRUE`) and `DXGI_PRESENT_TEST`, bypass under `renderdoc.dll` and Wine/Proton, and fail open to the original swapchain descriptor on error.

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
- **`P0` Quick Wins:** `PRES-01` (Native D3D11 Flip Model when FG is Off), `PRES-02` (Standalone D3D11 Low Latency / Phase 17A), `PLAT-03` (`SetMaximumFrameLatency` fallback).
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
