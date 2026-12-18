# Phase 17 Technical Analysis & Architecture: Low-Latency, Frame Pacing & Stability

**Updated:** 2026-12-18 (initial architecture: 2026-12-15)
**Branch / Baseline:** `feat/phase-17` (based on `v0.9.0`)
**Scope:** Phase 17 ([PLAN.md](../PLAN.md) §4, `AGENTS.md` Low Latency & Fail-Open Invariants, and [elite_dangerous_optimization_roadmap.md](elite_dangerous_optimization_roadmap.md) `PRES-01`, `PRES-02`, `PLAT-03`)
**Status:** `17.1–17.5 IMPLEMENTED & UNIT-TESTED (in-game hardware verification pending)`
- **Already Verified & Shipped Foundations:** Post-`Present` hybrid CPU Game FPS limiter (`src/frame_limiter.h` / `src/frame_limiter.cpp`, `[FrameLimiter] GameFpsLimit`), Streamline `sl.reflex` + `sl.pcl` coupled to DLSS-G (`src/nvidia_sl_fg_backend.cpp`, `[FrameGeneration] ReflexBoost`), Flip-model D3D12 proxy presenter with `ALLOW_TEARING` (`src/d3d12_presenter.h` / `src/d3d12_presenter.cpp`), and 360-sample 1% Low FPS telemetry in F7 HUD (`src/perf_overlay.h` / `src/perf_overlay.cpp`).
- **Implemented & Unit-Tested (`17.1`–`17.5`):** Native D3D11 Flip Model (`PRES-01`), opt-in borderless Waitable SwapChain (`WaitableSwapChain=0`), `IDXGIDevice1::SetMaximumFrameLatency` queue cap (`PLAT-03`), VRR-aware auto-cap & loading/menu stand-down, F7 0.1% Low / p99 / jitter / queue telemetry, vendor-neutral `ILatencyBackend` (NVAPI Reflex D3D11, Streamline `sl.reflex`/`sl.pcl` InputSample & live telemetry, AMD Anti-Lag 2 DX11 & FG-coupled DX12, and D3D12-only Intel XeLL via dynamic `libxell.dll`).

---

## 1. Codebase Audit & Current Frame Pipeline State

### 1.1 Pre-Phase-17 Baseline Swapchain & Presentation Model (`v0.9.0` Baseline)

| Presentation Mode | Active Modules | SwapEffect & Buffers | Tearing / MPO | Latency & Pacing Today |
| :--- | :--- | :--- | :--- | :--- |
| **No-FG (Native D3D11)** | `src/dxgi_observer.cpp`, `src/d3d11_proxy.cpp` | Cobra's unmodified descriptor: legacy BitBlt `DXGI_SWAP_EFFECT_DISCARD` in Borderless Windowed (`R8G8B8A8_UNORM`, `SampleDesc.Count == 1`). | No `ALLOW_TEARING`; DWM composition copy on Win10 / LTSC (and Win11 without Windowed Optimizations). | DXGI default `MaxFrameLatency = 3`; optional post-`Present` CPU `FrameLimiter`; **no** standalone Reflex, Anti-Lag 2, or queue cap. |
| **AMD FSR Frame Generation** | `src/fg_integration.cpp`, `src/d3d12_presenter.cpp`, `src/amd_fsr_fg_backend.cpp` | `FgRuntime` child `WS_CHILD` HWND (`src/fg_integration.cpp:314, 397`) presented by `D3D12ProxyPresenter`: `DXGI_SWAP_EFFECT_FLIP_DISCARD`, `BufferCount = 3` (`sanitizeFlipSwapChainDesc`, clamped `[2..4]`). | `DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING` + `DXGI_PRESENT_ALLOW_TEARING` when `syncInterval == 0`; `Hardware Composed: Independent Flip`. | `FrameLimiter` active post-`Present` (GPU-bound queue unthrottled when uncapped); **no** `ffx_antilag2_dx12.h` integration yet. |
| **NVIDIA Streamline DLSS-G** | `src/fg_integration.cpp`, `src/d3d12_presenter.cpp`, `src/nvidia_sl_fg_backend.cpp` | Same `D3D12ProxyPresenter` Flip-model swapchain (`BufferCount = 3`, `ALLOW_TEARING`), upgraded via Streamline manual hooking. | Same `ALLOW_TEARING` + MPO Independent Flip. | `sl.reflex` (`eLowLatency` / `eLowLatencyWithBoost`) + `sl.pcl` (`eSimulationStart`..`ePresentEnd`) + `slReflexSleep` post-`Present`. Delegates `GameFpsLimit` to `sl::ReflexOptions::frameLimitUs` and disables CPU `FrameLimiter` (`src/dxgi_observer.cpp:313`). |

### 1.2 Per-Frame Synchronization Point Map (`VERIFIED`)

```mermaid
sequenceDiagram
    participant Game as "EliteDangerous64.exe (Cobra D3D11)"
    participant Obs as "dxgi_observer.cpp"
    participant Census as "context_census.cpp"
    participant Bridge as "D3D11D3D12Bridge / D3D12ProxyPresenter"
    participant FG as "FSR-FG / DLSS-G"
    participant Pacer as "FrameLimiter / sl.reflex"

    Game->>Obs: IDXGISwapChain::Present(syncInterval, flags)
    Note over Obs: Skip if !ContextCensusSelectSwapChain or DXGI_PRESENT_TEST
    Obs->>Census: ContextCensusOnPresent (MotionPass -> IUpscalerBackend -> UiCompositePass)
    Note over Census: Non-blocking GetData(DONOTFLUSH) & Map(DO_NOT_WAIT)<br/>Flush() only on crossDevice shared-mutex path
    Obs->>Obs: UiOnPresent (Dear ImGui) -> ContextCensusAfterOverlay
    Obs->>FG: FgRuntime::setFrameLimitFps -> FgRuntime::onPresent
    alt No-FG (presentedViaFgProxy == false)
        Obs->>Game: original(Present) [D3D11 BitBlt / Exclusive FS]
    else FSR-FG or DLSS-G (presentedViaFgProxy == true)
        FG->>Bridge: waitForSharedSlotOnD3D11(ctx4, slot) [GPU wait]
        FG->>Bridge: CopyResource(sharedInputs_[slot], backbuffer)
        Bridge->>Bridge: beginCommandList() [4-slot ring; CPU wait 5000ms only on wrap]
        Bridge->>FG: prePresentFgCallback (PrepareV2 / DLSS-G tag)
        Bridge->>Bridge: CopyResource(backBuffer, sharedD3D12)
        Bridge->>Bridge: ctx4->Signal(d11ToD12Fence11_) + ctx4->Flush()
        Bridge->>Bridge: queue->Wait(d11ToD12) -> ExecuteCommandLists -> Signal(d12ToD11)
        Bridge->>FG: prePresentMarkerCb (DLSS-G: eRenderSubmitEnd + ePresentStart)
        Bridge->>FG: swapChain_->Present(syncInterval, presentFlags)
        Bridge->>FG: postPresentMarkerCb (DLSS-G: ePresentEnd -> slReflexSleep -> eSimulationStart)
        Bridge->>Bridge: signalD3D12Queue() -> slotPresentFence_[slot]
    end
    Obs->>Census: ContextCensusAfterPresent
    alt !(presentedViaFgProxy && isReflexFrameLimiterActive())
        Obs->>Pacer: FrameLimiter::waitForNextFrame() [Hybrid High-Res Timer + Spin]
    end
    Obs->>Obs: PerfTracker::onPresentEnd()
```

### 1.3 Pre-Phase-17 Baseline Findings & Latency / Instability Sources (Addressed by `17.1`–`17.3`)

1. **Unmodified D3D11 Swapchain in No-FG Mode:** `src/dxgi_observer.cpp:135-166` (`observedCreateSwapChain`, `observedCreateSwapChainForHwnd`) and `src/d3d11_proxy.cpp:714-729` (`D3D11CreateDeviceAndSwapChain`) pass Cobra's descriptor untouched. Furthermore, `IDXGISwapChain1::Present1` (vtable slot 22) is not hooked in `src/dxgi_observer.cpp` (only `Present` slot 8 and `ResizeBuffers` slot 13).
2. **2–3 Frame Render Queue in GPU-Bound Scenes (No-FG & FSR-FG):** Without Reflex, Anti-Lag 2, or `SetMaximumFrameLatency`, D3D11 queues up to 3 frames ahead in GPU-bound starports, planetary settlements, and Conflict Zones (+25–50 ms input-to-photon latency).
3. **Unthrottled Loading / Pause Pacing:** `FrameLimiter::waitForNextFrame()` (`src/frame_limiter.cpp:149`) currently runs unconditionally on every non-test `Present` (except when Streamline Reflex limiter is active), even during loading screens or occluded states.
4. **D3D11→D3D12 Interop Sync Points (`src/d3d12_bridge.cpp`, `src/fg_integration.cpp`):**
   - `submitAfterD3D11Signal` (`src/d3d12_bridge.cpp:606-608`) issues `ctx4->Flush()` per FG frame to release the D3D11→D3D12 shared fence to the GPU scheduler (necessary for cross-API handoff, but must not be duplicated elsewhere on the hot path).
   - `FgRuntime` calls `presenter_.waitAllGpuIdle()` (`src/fg_integration.cpp:511, 548, 602, 666, 764`) whenever shared textures resize or FG tears down; keeping resolution/format transitions coalesced avoids multi-frame stalls.
   - `src/fg_integration.cpp:30-38` documents a known RX 7900 XTX / FSR 4 metronome-judder issue in the first ~175 ms of the flip chain after toggling FG on/off, localized downstream of `Present` in DWM composition state.
   - `context_census.cpp` `Flush()` calls (`12579, 12614, 14701, 14737, 15036, 15122, 15270`) are already gated to the rare `crossDevice` keyed-mutex fallback; hot-path queries use `D3D11_ASYNC_GETDATA_DONOTFLUSH` (`1568, 1577, 11410`) and `D3D11_MAP_FLAG_DO_NOT_WAIT`.
5. **Partial Streamline Coverage:** `NvidiaStreamlineFgBackend` already wires `slReflexSleep` and `slPCLSetMarker` (`eSimulationStart`..`ePresentEnd`), but does not yet wire `eInputSample` from `src/dinput_proxy.h` / `src/input_hook.cpp`, nor surface `slReflexGetState` latency breakdown in `src/perf_overlay.cpp`.
6. **Incomplete Pacing Telemetry in F7 HUD:** `PerfTracker` (`src/perf_overlay.h:183`, `src/perf_overlay.cpp:211-250`) tracks a 360-sample window and computes `1% Low FPS` and a `Smooth`/`Dip`/`Stutter` badge, but lacks `0.1% Low FPS`, frametime `p99` / jitter (`stddev` or MAD), active Flip/MPO status, and render-queue latency metrics.

### 1.4 Documentation Audit & Discrepancy Table (`Stage 1 Verification`)

| Document / Section | Prior Claim | Actual State in Code (`file:line`) | Required Fix |
| :--- | :--- | :--- | :--- |
| `docs/phase-17-low-latency-framework-research.md` header & §1 | Dated `2026-11-14`; cites `PLAN.md §§15, 19, 34, 43, 45`; states Phase 17 is *"required before Phases 14 & 15"* on `v0.7.0`. | `PLAN.md` has 5 sections; Phases 13–16 are shipped and verified in `v0.9.0` (`src/amd_fsr_fg_backend.cpp`, `src/nvidia_sl_fg_backend.cpp`). | Re-anchor to `v0.9.0` (`1d9ec72`), fix `PLAN.md` refs, separate shipped foundations from planned `17.1–17.5`. |
| `docs/phase-17-low-latency-framework-research.md` §3 | References `5376B CB0 Unmap` and `Hooked_Present`. | Scene camera CB is `cb1` with **5360B** (Elite 4.5+) and **5376B** (`<= 4.4`) layouts (`src/elite_camera.h`); swapchain hook is `observedPresent` (`src/dxgi_observer.cpp:237`) and `D3D11CreateDeviceAndSwapChain` (`src/d3d11_proxy.cpp:724`). | Correct CB name/sizes and exact hook symbol names. |
| `docs/phase-17-low-latency-framework-research.md` §5 | References `F8 debug mode` for Reflex Flash Indicator. | `F8` debug hotkeys were removed; developer diagnostics live behind `cfg.devMode` (`DEV=1`) controls inside the `F5` `Debug` tab (`src/ui.cpp`). | Update to `DEV=1` `F5 -> Debug` toggle. |
| `PLAN.md` §4 vs `docs/phase-17-low-latency-framework-research.md` vs `docs/elite_dangerous_optimization_roadmap.md` | Three conflicting interface/INI schemas: `Initialize(ID3D11Device*)` + `[Latency] Mode=1` (`PLAN.md`), `initialize(ID3D11Device*, ID3D12Device*)` (`docs/phase-17-low-latency-framework-research.md`), and `[Presentation] LowLatencyMode=0` (`optimization_roadmap.md`). | Neither `ILatencyBackend` nor `[Latency]`/`[Presentation]` exists in `src/` yet; `[FrameGeneration] ReflexBoost` and `[FrameLimiter] GameFpsLimit` exist in `src/config.h:153-163`. | Unify on one authoritative `ILatencyBackend` contract and `[Latency]` / `[FrameLimiter]` INI schema with safe `Off` (`0`) defaults. |
| `README.md` Roadmap row 17 & Docs list | Lists Phase 17 only as *"NVIDIA Reflex and AMD Anti-Lag / Anti-Lag 2"* and omits Phase 17 design doc from Documentation links. | Expanded scope includes vendor-independent Flip Model, queue cap, VRR/stand-down pacing, stability, and F7 telemetry. | Sync row 17 and add `docs/phase-17-low-latency-framework-research.md` to `README.md`. |
| `STATUS.md` row 17 & Next milestone | Mentions Reflex/Anti-Lag 2 and `[Latency] D3D11FlipModel` without noting shipped `FrameLimiter` + Streamline `sl.reflex`/`sl.pcl` vs planned `17.1–17.5`. | `FrameLimiter` and Streamline `sl.reflex`/`sl.pcl` are verified; standalone NVAPI Reflex, Anti-Lag 2, D3D11 Flip Model, `SetMaximumFrameLatency`, VRR cap, and F7 latency telemetry are not yet implemented. | Clarify verified foundations vs planned Phase 17 work without marking planned items as Verified. |

---

## 2. Deep Analysis of Latency, Frame Pacing & Stability Methods

### 2.1 Master Comparison Matrix

| Method | Category | Priority | Latency Impact | Smoothness (1%/0.1% Lows) | Stability | Complexity | Cobra Engine Risks | Windows 10/11 | Linux / Proton |
| :--- | :--- | :---: | :--- | :--- | :--- | :---: | :--- | :--- | :--- |
| **Native D3D11 Flip Model (`PRES-01`)** | Vendor-Independent | **P0** | High (-1 to -2 frames in Borderless) | Medium (eliminates DWM copy stalls) | High (MPO Independent Flip) | Low–Med | Post-`Present` RTV unbinding; `ALLOW_TEARING` in Exclusive FS | Supported (Win10/11) | Bypassed (`!edpe::isRunningUnderWine()` (`src/config.h:41`), DXVK manages Vulkan swapchain) |
| **`SetMaximumFrameLatency` Cap (`PLAT-03`)** | Vendor-Independent | **P0** | Medium–High (-1 to -2 queued frames) | Neutral / slight dip if CPU-bound | High (keeps Exclusive FS intact) | Low | -3–8% peak FPS in CPU/GPU interleaved scenes if forced to `1` | Supported (all GPUs incl. Intel Arc) | Bypassed (use DXVK `dxgi.maxFrameLatency`) |
| **FrameLimiter Hardening + VRR Auto-Cap + Stand-Down** | Vendor-Independent | **P0** | Medium (prevents V-Sync ceiling queue) | **Very High** (flat frametime, tight 1%/0.1% lows) | **Very High** (loading/occluded stand-down) | Low–Med | Wrong refresh rate query on multi-monitor; double-sleep with Reflex | Supported | Supported (Win32 waitable timer under Wine/Proton) |
| **F7 Pacing & Latency Telemetry** | Vendor-Independent | **P0** | Indirect (proves queue elimination) | Indirect (surfaces microstutters) | High (read-only, rate-limited) | Low | Hot-path overhead if unthrottled | Supported | Supported (software metrics; vendor PCL if exposed) |
| **NVIDIA Reflex Standalone D3D11 (`PRES-02`)** | Vendor SDK (NVAPI) | **P0** | **Very High** (-20–45 ms GPU-bound) | High (removes queue oscillation) | High (fail-open `nvapi64.dll`) | Medium | Proxy marker precision (`SimulationStart` post-`Present`); double-sleep with `sl.reflex` | Supported (GTX 900+ / RTX) | Conditional (`dxvk-nvapi` + `VK_NV_low_latency2`; fail-open) |
| **AMD Anti-Lag 2 Standalone D3D11 (`PRES-02`)** | Vendor SDK (GPUOpen) | **P0** | **Very High** (-20–45 ms GPU-bound) | High | High (MIT header-only, fail-open) | Low–Med | Requires Adrenalin 24.6.1+ & RDNA1+; no per-stage markers | Supported (RDNA1+) | Unsupported in DXVK D3D11 (`amdxx64.dll` absent -> fail-open) |
| **AMD Anti-Lag 2 FG-Coupled DX12** | Vendor SDK (GPUOpen) | **P1** | **Very High** (cuts FSR-FG input lag) | High (paired with `FrameLimiter`) | High | Medium | `AntiLag2-SDK#3` ignores `maxFPS`; must not double-call `SetFrameGenFrameType` with FSR 2.4 | Supported (RDNA1+ with FSR FG) | Experimental (`VK_AMD_anti_lag` in Mesa 25.3+/26.x + `vkd3d-proton` PR #2526; fail-open) |
| **Streamline `sl.reflex` / `sl.pcl` Unification** | Vendor SDK (Streamline) | **P1** | Medium (adds `InputSample` + HUD telemetry) | Neutral | High (single ownership state machine) | Low | Off-thread `InputSample` race with teardown | Supported (RTX 40+ DLSS-G) | Supported where DLSS-G + `vkd3d-proton` work |
| **Waitable SwapChain (`FRAME_LATENCY_WAITABLE_OBJECT`)** | Vendor-Independent | **P1 (Opt-In)** | High (deterministic CPU-GPU backpressure) | Medium–High | Medium (finite timeout required) | Medium | Permanently blocks `SetFullscreenState(TRUE)`; GPU starvation if CPU-bound | Borderless-only opt-in | Bypassed under Wine/Proton |
| **D3D11→D3D12 Bridge & Stutter Audit** | Vendor-Independent | **P1** | Low–Med (fewer fence stalls) | **High** (eliminates resize/FG-toggle spikes) | **High** | Medium | FG-enable ~175 ms DWM transient (`fg_integration.cpp:30-38`) | Supported | Supported (Proton DXVK/vkd3d-proton tuning) |
| **Intel XeLL (`libxell.dll`)** | Vendor SDK (Intel) | **P2 / Research** | High (when D3D12 active) | Medium | Medium (extra runtime DLL) | Medium | **D3D12-only** — zero `ID3D11Device` entry point; unusable in pure No-FG D3D11 | Only when `D3D11D3D12Bridge` active | Experimental / unverified |

---

### 2.2 Detailed Method Specifications (Invariant #5 — All 5 Mandatory Fields)

#### M1. Native D3D11 Flip Model Upgrade (`PRES-01`, Priority: `P0`)
1. **Exact Mechanism:** Perform descriptor mutation in a single owner — `observedCreateSwapChain` (`src/dxgi_observer.cpp:135`) and `observedCreateSwapChainForHwnd` (`src/dxgi_observer.cpp:151`) — with a `thread_local` re-entrancy guard shared with `D3D11CreateDeviceAndSwapChain` (`src/d3d11_proxy.cpp:714`) so that `D3D11CreateDeviceAndSwapChain` (which calls `IDXGIFactory::CreateSwapChain` internally) never double-mutates or recreates `ID3D11Device` on fail-open retry. When opted in (`[Latency] D3D11FlipModel=1`), `!edpe::isRunningUnderWine()` (`src/config.h:41`), `!GetModuleHandleW(L"renderdoc.dll")`, `Windowed == TRUE`, `SampleDesc.Count == 1`, and format is Flip-compatible (`R8G8B8A8_UNORM`, `B8G8R8A8_UNORM`, `R10G10B10A2_UNORM`, `R16G16B16A16_FLOAT`), copy and mutate the descriptor: `SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD`, `BufferCount = max(BufferCount, configuredBuffers)` (`2` default for lowest latency; `3` optional), strip `DXGI_SWAP_CHAIN_FLAG_GDI_COMPATIBLE`, and set `DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING` if `IDXGIFactory5::CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING)` succeeds. Store per-swapchain `flipUpgraded` and `tearingEnabled` booleans in `HookTable` (`src/dxgi_observer.cpp:34`). In `observeSwapChain`, hook `IDXGISwapChain1::Present1` (slot `22`) **only** when `swapChainMethods(swap_chain) > 22` (plain `IDXGISwapChain` has `18` slots). In `observedResizeBuffers` (`src/dxgi_observer.cpp:100`), if `table->tearingEnabled`, preserve `ALLOW_TEARING`, strip `GDI_COMPATIBLE`, and clamp non-zero `BufferCount >= 2`. In `observedPresent` / `observedPresent1`, add `DXGI_PRESENT_ALLOW_TEARING` **only** when `table->tearingEnabled && sync_interval == 0 && !(flags & DXGI_PRESENT_TEST)` and `GetFullscreenState(&isFs, nullptr)` reports `isFs == FALSE`.
2. **Windows 10/11 & Linux/Proton Support:** Native Windows 10/11 (unlocks `Hardware: Independent Flip` / `Hardware Composed: Independent Flip` MPO even on Win10 LTSC or Win11 with Windowed Optimizations disabled). Explicitly bypassed under `isRunningUnderWine()` (DXVK already translates presentation to Vulkan swapchains) and when `renderdoc.dll` is loaded.
3. **Risks & Conflicts:** D3D11 Flip Model unbinds the backbuffer RTV after `Present()` (verify Cobra menus/loading screens rebind RTVs cleanly). Passing `DXGI_PRESENT_ALLOW_TEARING` in Exclusive Fullscreen or omitting `ALLOW_TEARING` on `ResizeBuffers` triggers `DXGI_ERROR_INVALID_CALL`. Launching in Exclusive Fullscreen (`Windowed == FALSE`) leaves the session on legacy BitBlt until relaunched in Borderless. Compatible with FG (when FG is active, `presentedViaFgProxy == true` skips the D3D11 swapchain's `original(Present)`).
4. **Measurable Metrics:** PresentMon `PresentMode` transitions from `Composed: Copy with GPU GDI` / `Composed: Flip` to `Hardware: Independent Flip` or `Hardware Composed: Independent Flip`; PresentMon `MsUntilDisplayed` / `DisplayLatency` drops by 1–2 frame intervals (~8–33 ms).
5. **Safe Rollback / Stand-Down:** If modified swapchain creation fails (`FAILED(hr)`), immediately retry with the unmodified original descriptor, log the fallback, and mark the swapchain non-upgraded. Default `D3D11FlipModel=1` on supported Windows 10 1607+/11 (with automatic bypass on older Windows, Wine/Proton, and RenderDoc, and explicit `D3D11FlipModel=0` opt-out for ReShade/RTSS/Special K edge cases).

#### M2. Frame Latency Queue Control (`PLAT-03`, Priority: `P0`)
1. **Exact Mechanism:** Inside `processDeviceCreated` (`src/d3d11_proxy.cpp`), `QueryInterface(__uuidof(IDXGIDevice1))` on the primary game `ID3D11Device*` (ignoring secondary/ReShade devices once latched). Query `GetMaximumFrameLatency(&cobraLatency_)` (defaulting to `0` / DXGI default `3` if unavailable), then install a process-wide in-place vtable patch on `IDXGIDevice1::SetMaximumFrameLatency` (slot `12`, via `src/vtable_hook.h` atomic slot swap — never mutating a transient QI tear-off object pointer) saving `origSetMaximumFrameLatency`. The hook filters strictly on the latched primary `IDXGIDevice1*` pointer: it logs Cobra's requested value, updates `cobraLatency_`, and substitutes `MaxFrameLatency` when active. Proactively call `origSetMaximumFrameLatency(primaryDxgiDev1, value)` (never re-entering the hooked vtable) at init, on live F5 change, and when Reflex/Anti-Lag 2/FG stand down; release the latched pointer and restore `cobraLatency_` on primary swapchain release/device teardown.
2. **Windows 10/11 & Linux/Proton Support:** Works on all Windows 10/11 GPUs (NVIDIA, AMD, Intel Arc, older drivers without Reflex/Anti-Lag 2). Bypassed under Wine/Proton (`!edpe::isRunningUnderWine()` (`src/config.h:41`)), where users control queue depth via DXVK's `dxgi.maxFrameLatency`.
3. **Risks & Conflicts:** Setting `MaxFrameLatency=1` can lower peak throughput by ~3–8% in CPU/GPU interleaved scenes (starports, settlements). Must NOT stay pinned at `1` when FG (`FSR-FG` or `DLSS-G`) or vendor Reflex/Anti-Lag 2 is active (degrades FG throughput or conflicts with driver pacing). Preserves Exclusive Fullscreen switching (unlike waitable swapchains).
4. **Measurable Metrics:** PresentMon `RenderQueue` depth drops from `2–3` frames to `1` frame; `MsUntilDisplayed` / render-to-present latency drops by 1–2 frame intervals on pure D3D11 without Reflex/Anti-Lag 2.
5. **Safe Rollback / Stand-Down:** Default `MaxFrameLatency=0` (game default). Whenever `MaxFrameLatency` resets to `0`, or whenever Reflex, Anti-Lag 2, or FG activates mid-session, immediately restore `origSetMaximumFrameLatency(dev, cobraLatency_)`.

#### M3. Waitable SwapChain (`DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT`, Priority: `P1 Opt-In`)
1. **Exact Mechanism:** Requires Borderless-only `IDXGIFactory2::CreateSwapChainForHwnd` conversion (converting legacy `CreateSwapChain` calls when `Windowed == TRUE`) with `DXGI_SWAP_EFFECT_FLIP_DISCARD | DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT`, calling `IDXGISwapChain2::SetMaximumFrameLatency(1..2)`, obtaining `HANDLE hWait = IDXGISwapChain2::GetFrameLatencyWaitableObject()`, and calling `WaitForSingleObjectEx(hWait, 1000, FALSE)` at the post-`Present` tail (before Cobra polls input for frame `N+1`, or optionally before first 3D draw) — **never** with `INFINITE` and **never** on `DXGI_PRESENT_TEST`.
2. **Windows 10/11 & Linux/Proton Support:** Windows 10/11 Borderless-only; bypassed under Wine/Proton and `renderdoc.dll`.
3. **Risks & Conflicts:** DXGI permanently forbids `SetFullscreenState(TRUE)` on waitable swapchains (breaking in-game Exclusive Fullscreen switching). In CPU-bound scenes (stations, settlements), `MaxLatency=1` with a waitable handle can starve the GPU and cause FPS drops. Strictly mutually exclusive with Reflex/Anti-Lag 2 sleep and FG proxy presentation (when FG is active, the D3D11 swapchain does not present, so waiting on its handle would time out every frame!).
4. **Measurable Metrics:** PresentMon `MsBetweenPresents` variance / stddev and `RenderQueue` depth vs `PLAT-03` (`IDXGIDevice1::SetMaximumFrameLatency`).
5. **Safe Rollback / Stand-Down:** Excluded from default `PRES-01`; opt-in `[Latency] WaitableSwapChain=0`. Automatically skipped when `presentedViaFgProxy == true`, during loading/occluded states, or when Reflex/Anti-Lag 2 owns sleep. Always call `CloseHandle(hWait)` on swapchain release/recreation; if `WaitForSingleObjectEx` returns `WAIT_TIMEOUT` 3 consecutive frames, disable waiting and log a warning.

#### M4. FrameLimiter Hardening, VRR Auto-Cap & Stand-Down (Priority: `P0`)
1. **Exact Mechanism:** Build on the shipped `FrameLimiter` (`src/frame_limiter.h` / `src/frame_limiter.cpp`, `CreateWaitableTimerExW(..., CREATE_WAITABLE_TIMER_HIGH_RESOLUTION)` + `1.5 ms` spin-wait / `2.5 ms` fallback, non-catchup overrun re-anchor). Add:
   - **VRR-Aware Auto-Cap (`[FrameLimiter] VrrAutoCap=0|1`):** Query active output refresh rate `R` (Hz) via `IDXGISwapChain::GetContainingOutput` -> `DXGI_OUTPUT_DESC` -> `EnumDisplaySettingsW(..., ENUM_CURRENT_SETTINGS)` (with `DwmGetCompositionTimingInfo` fallback), **cached** and re-queried only on init, `observedResizeBuffers`, and `WM_DISPLAYCHANGE` (never per-frame on `Present`). Compute VRR-safe ceiling `targetPresented = floor(R - (R * R) / 3600.0)` (e.g., `116` at 120 Hz, `138` at 144 Hz, `157` at 165 Hz, `224` at 240 Hz). When fixed-multiplier FG (`2x`/`3x`/`4x`) is active, divide to `vrrGameCap = clamp(targetPresented / M, 10.0f, 500.0f)`; when `frameGenDynamicMfg` (`src/config.h:148`) is active, pass `targetPresented` as the Dynamic MFG target rather than dividing by a fixed `M`. **Precedence with manual cap:** if both `VrrAutoCap=1` and `GameFpsLimit > 0` are set, `effectiveGameFps = min(vrrGameCap, GameFpsLimit)` (manual cap acts as an upper ceiling).
   - **Stand-Down Integration:** Expose `FrameLimiter::setStandDown(bool active)` driven by authoritative `context_census.cpp` state (absence of primary 3D scene depth on the current frame or `isPauseOrModalMenuActive`), `result == DXGI_STATUS_OCCLUDED` returned by `original(Present)` / `fgPresentHr` (`src/dxgi_observer.cpp:310`, `src/fg_integration.cpp:1044` — clearing automatically once `Present` returns `S_OK`), and optional FPS-floor watchdog (`< 15 FPS` sustained).
   - **Single Pacing Owner:** When `NvidiaReflexD3D11Backend` or `AmdAntiLag2D3D11Backend` or Streamline `sl.reflex` is active and honors FPS caps, delegate `effectiveTargetFps` to the vendor SDK and bypass `FrameLimiter::waitForNextFrame()`. Under AMD FSR FG (`AntiLag2DX12`), keep `FrameLimiter::waitForNextFrame()` active because `AntiLag2-SDK#3` ignores `maxFPS`.
2. **Windows 10/11 & Linux/Proton Support:** Fully supported on both Windows 10/11 and Linux/Proton (Wine implements `CreateWaitableTimerExW` and `EnumDisplaySettingsW`; if refresh query fails or returns `< 48 Hz`, fall back cleanly to manual `GameFpsLimit`).
3. **Risks & Conflicts:** Double-sleeping (both Reflex/Anti-Lag and `FrameLimiter` waiting on the same frame) halves FPS or causes rhythmic stutters — prevented by the §3.2 Mutual-Exclusion State Machine. Multi-monitor DPI/refresh changes require re-querying `R` on `WM_DISPLAYCHANGE` / `observedResizeBuffers`.
4. **Measurable Metrics:** PresentMon `MsBetweenPresents` 1% / 0.1% lows, frametime `stddev` / `p99`, and VRR ceiling hit rate (`%` of frames pinned at display refresh rate with V-Sync on).
5. **Safe Rollback / Stand-Down:** Default `VrrAutoCap=0`, `GameFpsLimit=0.0`. Automatically stands down during loading screens (so shader/asset loading isn't throttled), occluded windows, or `DXGI_PRESENT_TEST`, and calls `reset()` on `ResizeBuffers` / FG toggle.

#### M5. NVIDIA Reflex — Standalone D3D11 (NVAPI) & FG-Coupled (`sl.reflex`/`sl.pcl`) (Priority: `P0` / `P1`)
1. **Exact Mechanism:**
   - **Path A — Standalone D3D11 (`NvidiaReflexD3D11Backend`, Phase 17.3, `PRES-02`):** Dynamically load `nvapi64.dll` via `NvAPI_QueryInterface` (zero import-table dependency, matching NVML in `src/perf_overlay.cpp`) using pinned NVAPI interface IDs (`NvAPI_Initialize` `0x0150E828`, `NvAPI_Unload` `0xD22BDD7E`, `NvAPI_D3D_SetSleepMode` `0xAC1CA9E0`, `NvAPI_D3D_Sleep` `0x852CD1D2`, `NvAPI_D3D_SetLatencyMarker` `0xD9984C05`, `NvAPI_D3D_GetLatency` `0x1A587F9C`) and `MAKE_NVAPI_VERSION` struct version tags (pairing `NvAPI_Initialize`/`NvAPI_Unload` 1:1 so `nvapi64.dll` internal refcounting coexists safely with NGX/Streamline). Call `NvAPI_D3D_SetSleepMode` (`bLowLatencyMode`, `bLowLatencyBoost`, `minimumIntervalUs`), `NvAPI_D3D_Sleep(d3d11Device)` at the tail of `observedPresent` (after `original(Present)` returns, before Cobra polls input for frame `N+1`), `NvAPI_D3D_SetLatencyMarker` (`SIMULATION_START` immediately after sleep -> atomic `frameId.store(nextId, release)` -> `INPUT_SAMPLE` deduplicated once per frame in `src/dinput_proxy.h` / `src/input_hook.cpp` when `!UiMenuVisible()` -> `RENDERSUBMIT_START` on first primary 3D scene `cb1` latch in `src/context_census.cpp` -> `RENDERSUBMIT_END` + `PRESENT_START` before `Present` -> `PRESENT_END` after `Present`; optional `TRIGGER_FLASH` 16×16 white box for FLM/LDAT under `DEV=1`), and `NvAPI_D3D_GetLatency` for F7 HUD telemetry.
   - **Path B — Streamline-Coupled (`NvidiaStreamlineFgBackend`, Phase 17.4):** Reuse existing `sl.reflex` + `sl.pcl` in `src/nvidia_sl_fg_backend.cpp`. Add `slPCLSetMarker(eInputSample)` routing from `LatencyManager`, and read `slReflexGetState` (`sl::ReflexState::frameReport[64]`, element type `sl::ReflexReport`) into unified `LatencyTelemetry`.
2. **Windows 10/11 & Linux/Proton Support:** Windows 10/11 (GTX 900+ / RTX for Path A; RTX 40+ for Path B DLSS-G). Under Linux/Proton, `dxvk-nvapi` can expose `VK_NV_low_latency2` on NVIDIA GPUs; EDPE probes `NvAPI_D3D_SetSleepMode` dynamically and fails open cleanly if `nvapi64.dll` or Reflex is unavailable.
3. **Risks & Conflicts:**
   - **Proxy Marker Precision:** Without Cobra source access, `SIMULATION_START` is synthesized at post-`Present` tail and `INPUT_SAMPLE` captures DirectInput/Win32 cursor polls (pure RawInput/XInput skips `INPUT_SAMPLE` while keeping `Sleep` + `RenderSubmit` queue elimination).
   - **Off-Thread Input Race:** `dinput_proxy.h` may run off the render thread; **never** hold a `shared_mutex` across external NVAPI/Streamline calls (avoids lock-order inversion with `D3D12ProxyPresenter::presentResizeMutex_`). Instead, use a lock-free atomic teardown gate (`std::atomic<bool> shuttingDown_` + `std::atomic<uint32_t> inFlightInputMarkers_` with brief spin-drain on shutdown) and publish `frameId` via `memory_order_release` strictly after `Sleep` + `SIMULATION_START`.
   - **Double-Sleep Conflict:** When Streamline DLSS-G or AMD FSR FG activates, Path A MUST explicitly call `NvAPI_D3D_SetSleepMode(..., bLowLatencyMode=false)` and stand down completely.
4. **Measurable Metrics:** `NvAPI_D3D_GetLatency` / `slReflexGetState` `osRenderQueueMs` drops from 16–33 ms (60 FPS GPU-bound) to `< 1–3 ms`; PresentMon `ClickToPhoton` / GPUOpen FLM drops by 20–45 ms in GPU-bound stations/settlements.
5. **Safe Rollback / Stand-Down:** Default `[Latency] Mode=0` (`Off`). Skips `Sleep` and markers on `DXGI_PRESENT_TEST`, loading screens, occluded windows, and when FG takes ownership. On any NVAPI error or device loss, disable Reflex, restore `bLowLatencyMode=false`, log exact error, and fail open to `FrameLimiter` / `PLAT-03`.

#### M6. AMD Anti-Lag 2 — Standalone D3D11 & FG-Coupled DX12 (Priority: `P0` / `P1`)
1. **Exact Mechanism:**
   - **Path A — Standalone D3D11 (`AmdAntiLag2D3D11Backend`, Phase 17.3, `PRES-02`):** Vendor MIT header-only `ffx_antilag2_dx11.h` (`GPUOpen-LibrariesAndSDKs/AntiLag2-SDK`, zero extra DLLs — dynamically queries **`amdxx64.dll`** via `AmdDxExtCreate11` for `IAmdExtAntiLagApi`). Call `AMD::AntiLag2DX11::Initialize(&ctx)`, then `AMD::AntiLag2DX11::Update(&ctx, enabled, maxFPS)` at the tail of `observedPresent` before input sampling; `setMarker(...)` is an explicit no-op on DX11.
   - **Path B — FG-Coupled DX12 (`AmdAntiLag2D3D12Backend`, Phase 17.4):** Vendor `ffx_antilag2_dx12.h` (dynamically queries **`amdxc64.dll`** via `AmdExtD3DCreateInterface`), initialize with `D3D11D3D12Bridge::d3d12Device()`, call `AMD::AntiLag2DX12::Update(&ctx, enabled, 0)` at the tail of `FgRuntime::onPresent` immediately after `presenter_.presentFromD3D11Texture` returns and *before* `FrameLimiter::waitForNextFrame()` (passing `0` for `maxFPS` because `AntiLag2-SDK#3` ignores `maxFPS` under FSR FG — `FrameLimiter` retains FPS-cap ownership), call `MarkEndOfFrameRendering(&ctx)` inside `prePresentFgCallback` right before `ffxDispatch` PrepareV2/FG in `AmdFsrFgBackend`, and register the `AMD::AntiLag2DX12::Context*` with FSR's `FrameInterpolationSwapChain` via `ffxConfigure` / DXGI private data per FidelityFX SDK 2.4+ so FSR owns `SetFrameGenFrameType` automatically (never call `SetFrameGenFrameType` manually).
2. **Windows 10/11 & Linux/Proton Support:** Windows 10/11 on AMD RDNA1+ with Adrenalin 24.6.1+ (auto-enables AMD `Alt+Shift+L` OSD and Right-Ctrl A/B bypass). On pre-RDNA / older drivers, `Initialize` returns unsupported and EDPE falls back cleanly (reporting driver Anti-Lag 1 / `PLAT-03` fallback). On Linux/Proton, DXVK D3D11 lacks `amdxx64.dll` (Path A fails open cleanly); Path B DX12 may become usable on Mesa 25.3+/26.x + `vkd3d-proton` (`VK_AMD_anti_lag`), still capability-gated and fail-open.
3. **Risks & Conflicts:** Calling `SetFrameGenFrameType` manually alongside FSR SDK 2.4+ breaks FG pacing. Relying on `AntiLag2DX12::Update(..., maxFPS)` fails to cap FPS (`AntiLag2-SDK#3`). Switching between No-FG and FSR-FG requires calling `AntiLag2DX11::Update(&ctx, false, 0)` before arming DX12 (and vice versa).
4. **Measurable Metrics:** AMD Anti-Lag 2 built-in OSD (`Alt+Shift+L` + Right-Ctrl A/B), GPUOpen FLM click-to-photon latency, and PresentMon `RenderQueue` / `MsUntilDisplayed` in GPU-bound stations and settlements.
5. **Safe Rollback / Stand-Down:** Default `[Latency] Mode=0`. Calls `Update(&ctx, false, 0)` on disable/stand-down and `DeInitialize(&ctx)` on teardown/device loss; never blocks `Present` on `DXGI_PRESENT_TEST` or loading screens.

#### M7. D3D11→D3D12 Interop & Stutter Mitigation + Linux/Proton Guidance (Priority: `P1`)
1. **Exact Mechanism:**
   - Audit and minimize `D3D11D3D12Bridge` CPU allocator ring waits (`beginCommandList` `cpuWaitCount_` in `src/d3d12_bridge.cpp:561-572`, `kAllocatorCount = 4`) and expose `cpuWaitCount_` + `D3D12 Copy` / `Prepare` ms spikes in `DEV=1` diagnostics.
   - Coalesce `FgRuntime` shared-texture resize / format changes to minimize `presenter_.waitAllGpuIdle()` calls (`src/fg_integration.cpp:511-666`) and investigate the documented ~175 ms FG-enable DWM transient (`src/fg_integration.cpp:30-38`).
   - Document verified Linux/Proton runtime tuning (`dxgi.maxFrameLatency = 1` or `2` in `dxvk.conf`, `[Pipeline] MapBounceMode=auto`, `EDPE_NO_LDS=1`, precompiled FXC `MotionPass` shaders).
2. **Windows 10/11 & Linux/Proton Support:** Applies to both Windows 10/11 and Linux/Proton (`DXVK` + `vkd3d-proton`).
3. **Risks & Conflicts:** Removing the single `ctx4->Flush()` in `submitAfterD3D11Signal` (`src/d3d12_bridge.cpp:607`) would delay the D3D11→D3D12 fence signal and risk a 5000 ms timeout deadlock — that flush is mandatory and must remain.
4. **Measurable Metrics:** `D3D11D3D12Bridge::cpuWaitCount()` == `0` in steady state; 0.1% Low FPS and max frametime spike (ms) during starport entry, resize, and FG toggles.
5. **Safe Rollback / Stand-Down:** All bridge waits already enforce a 5000 ms finite timeout and fail open to D3D11 `Present` on timeout or device removal (`GetDeviceRemovedReason()`).

#### M8. Watchdog, Stability Guardrails & F7 Pacing Telemetry (Priority: `P0`)
1. **Exact Mechanism:**
   - Keep `PerfTracker`'s existing `kFrametimeHistorySize = 360` (`src/perf_overlay.h:183`) intact for the rolling graph and 1% Low window, and add a separate `kPercentileHistorySize = 1000` float ring updated at 15 Hz (zero hot-path allocations) computing: **0.1% Low FPS**, **p99 frametime (ms)**, **frametime jitter (MAD / stddev ms)**, active **Present/Flip mode** (`Flip/MPO` vs `BitBlt`), active **Latency/Pacing badge** (`Reflex`, `Reflex+Boost`, `Anti-Lag 2`, `MaxLat=1`, `VRR Cap`), and optional **Latency breakdown** (`Sim` / `Queue` / `GPU` ms) when `ILatencyBackend::queryTelemetry()` reports valid vendor data.
   - Add a unified **Stand-Down Watchdog** (`LatencyWatchdog`): automatically pauses latency sleep and FPS cap during loading screens, occluded windows, `DXGI_PRESENT_TEST`, or sustained severe stalls (`< 15 FPS` for `> 1 s`), and enforces finite timeouts on all OS/DXGI waits.
2. **Windows 10/11 & Linux/Proton Support:** 100% cross-platform (software frametime/jitter metrics work identically on Windows and Linux/Proton; vendor queue breakdown is capability-gated).
3. **Risks & Conflicts:** Sorting 1000 floats every frame would add CPU jitter — strictly rate-limit to the existing 15 Hz (`66.67 ms`) `updateCachedStats()` window (`src/perf_overlay.cpp:201`) using a fixed-size stack/member scratch array (`std::nth_element`, zero heap allocation).
4. **Measurable Metrics:** `PerfTracker::updateCachedStats()` CPU cost `< 0.05 ms` at 15 Hz; F7 HUD accurately reflects 1%/0.1% lows and jitter matching PresentMon within ±5%.
5. **Safe Rollback / Stand-Down:** Telemetry is purely passive and skipped entirely when `F7` HUD, `F5` menu, and profiler are closed (`src/perf_overlay.cpp:166-171`).

#### M9. Intel XeLL (`libxell.dll`, Priority: `P2 / Research`)
1. **Exact Mechanism:** Dynamically load `libxell.dll` (bundled in Intel XeSS SDK 3.0.2 alongside `libxess.dll`) via `xell_d3d12.h` (`xellD3D12CreateContext(ID3D12Device*, ...)`, `xellSleep`, `xellAddMarkerData`, `xellGetFramesReports`). **D3D12-only:** can only activate when `D3D11D3D12Bridge` has an active `ID3D12Device` (e.g., XeSS 3.0.2 or FSR FG).
2. **Windows 10/11 & Linux/Proton Support:** Windows 10/11 when D3D12 bridge is active; unverified on Linux/Proton -> capability-gated fail-open.
3. **Risks & Conflicts:** No `ID3D11Device` API exists, so it cannot serve pure No-FG D3D11 users (who instead get `PLAT-03` + `FrameLimiter`). Must never run concurrently with `sl.reflex` or `AntiLag2DX12`.
4. **Measurable Metrics:** `xellGetFramesReports` pipeline latency and PresentMon `ClickToPhoton` / `RenderQueue` on Intel Arc with XeSS 3.0.2 / FSR FG.
5. **Safe Rollback / Stand-Down:** Hidden/greyed out in F5 UI when `d3d12Device == nullptr` or `libxell.dll` is absent; fails open cleanly.

### 2.3 Rejected / Out-of-Scope Ideas

| Idea | Disposition | Technical Rationale |
| :--- | :--- | :--- |
| Global `D3D11On12` wrapping for No-FG XeLL / D3D12 Reflex | **Rejected** | High CPU/driver translation overhead, breaks DXVK/Proton, and inferior to native D3D11 Flip Model (`PRES-01`) + NVAPI / Anti-Lag 2 DX11 / `PLAT-03`. |
| Unconditional `NtSetTimerResolution(5000)` / `timeBeginPeriod(1)` hammering | **Rejected** | `FrameLimiter` already uses `CREATE_WAITABLE_TIMER_HIGH_RESOLUTION` (Win10 1803+/Win11), which gives ~0.5 ms precision without globally raising system timer interrupt rate or power draw. |
| Forced `FRAME_LATENCY_WAITABLE_OBJECT` in Exclusive Fullscreen | **Rejected** | DXGI prohibits `SetFullscreenState(TRUE)` on waitable swapchains (`DXGI_ERROR_INVALID_CALL`), breaking Elite's Exclusive Fullscreen toggle. |
| Pre-`Present` `ID3D11DeviceContext::Flush()` / `Finish()` | **Rejected** | Drains the GPU command queue prematurely, causing severe GPU starvation and FPS drops in CPU-bound scenes without providing real Reflex pacing. |
| Third-party `LatencyFlex` injection | **Rejected** | Redundant alongside native NVAPI Reflex, AMD Anti-Lag 2, `SetMaximumFrameLatency`, and `FrameLimiter`; adds extra maintenance and compatibility risk. |

---

## 3. Compatibility Matrix & Mutual-Exclusion Rules (Invariant #4)

### 3.1 Interaction Matrix

| Technique | `No-FG` | `FSR-FG` | `DLSS-G (Streamline)` | `V-Sync On` | `VRR (G-Sync / FreeSync)` | `MPO Independent Flip` | `ReShade / RTSS / Special K` |
| :--- | :--- | :--- | :--- | :--- | :--- | :--- | :--- |
| **D3D11 Flip Model (`PRES-01`)** | Active (Borderless) | Bypassed (D3D12 presenter owns Present) | Bypassed (D3D12 presenter owns Present) | Compatible (`syncInterval > 0`, no `ALLOW_TEARING` flag) | Optimal (enables `ALLOW_TEARING` when V-Sync Off) | **Enables** MPO on Win10/11 Borderless | Chain via `[Proxy] ChainDxgiDll`; if Special K manages Flip Model, disable `D3D11FlipModel=0` |
| **`SetMaximumFrameLatency` (`PLAT-03`)** | Active (when Reflex & Anti-Lag 2 Off) | **Stand-down** (restores `cobraLatency_`) | **Stand-down** (restores `cobraLatency_`) | Compatible (reduces V-Sync queue from 3 to 1) | Compatible | Compatible | Safe; warn if RTSS/Special K overrides frame latency |
| **Waitable SwapChain (`P1` opt-in)** | Borderless-only, Reflex/Anti-Lag Off | **Stand-down** (D3D11 SC not presented) | **Stand-down** (D3D11 SC not presented) | Compatible | Compatible | Compatible | Disable if Special K manages waitable swapchain |
| **NVAPI Reflex D3D11** | Active (NVIDIA) | **Stand-down** (`bLowLatencyMode=false`) | **Stand-down** (`sl.reflex` owns pacing) | Compatible (Reflex auto-caps below V-Sync if configured) | Optimal (pair with `VrrAutoCap=1` or manual cap) | Compatible | Safe with ReShade; disable RTSS FPS cap to avoid double pacing |
| **AMD Anti-Lag 2 DX11** | Active (AMD RDNA1+) | **Stand-down** (`AntiLag2DX12` takes over) | **Stand-down** (non-AMD / DLSS-G) | Compatible | Optimal (pair with `VrrAutoCap=1`) | Compatible | Safe with ReShade; disable RTSS FPS cap when active |
| **AMD Anti-Lag 2 DX12** | Inactive | Active (AMD RDNA1+); `maxFPS=0` (`AntiLag2-SDK#3`) | Inactive | Warning (FSR FG recommends V-Sync Off + VRR) | Optimal (pair with `FrameLimiter` / `VrrAutoCap=1`) | Compatible (`D3D12ProxyPresenter`) | Safe with post-upscale ReShade; disable RTSS FPS cap |
| **Streamline `sl.reflex`/`sl.pcl`** | Inactive | Inactive | **Mandatory** (`On` or `On+Boost`) | Compatible (Streamline VSync-gated) | Optimal (`frameLimitUs` via `VrrAutoCap=1` or `GameFpsLimit`) | Compatible (`D3D12ProxyPresenter`) | Safe with ReShade; disable RTSS FPS cap |
| **CPU `FrameLimiter`** | Active only when no vendor SDK owns cap | **Active** (owns cap due to `AntiLag2-SDK#3`) | **Stand-down** (delegated to `sl.reflex` `frameLimitUs`) | Compatible (set cap below refresh to avoid V-Sync stall) | Optimal (`VrrAutoCap=1` divides by FG multiplier `M`) | Compatible | Disable RTSS FPS limiter when EDPE `GameFpsLimit > 0` |

### 3.2 Authoritative Pacing Ownership State Machine (Zero Double-Sleep Invariant)

At most **one** sleep/pacing owner may execute per frame. Ownership is resolved deterministically on every `Present` (and whenever FG, `[Latency] Mode`, or `GameFpsLimit` changes):

1. **Stand-Down Override (Highest Priority):** If `DXGI_PRESENT_TEST`, loading screen, occluded window, or sustained `< 15 FPS` watchdog is active -> **No sleep, no CPU cap** (vendor markers still stay balanced or pause cleanly).
2. **DLSS-G Active (`presentedViaFgProxy && activeBackend == NvidiaDlssG`):**
   - **Owner:** Streamline `sl.reflex` + `sl.pcl`.
   - **Actions:** Standalone NVAPI Reflex & `PLAT-03` stood down; `effectiveGameFpsLimit` pushed to `sl::ReflexOptions::frameLimitUs`; CPU `FrameLimiter::waitForNextFrame()` skipped.
3. **FSR-FG Active (`presentedViaFgProxy && activeBackend == AmdFsrFg`):**
   - **Sleep Owner:** `AmdAntiLag2D3D12Backend` (if AMD RDNA1+ & enabled, with `maxFPS = 0` per `AntiLag2-SDK#3`).
   - **Cap Owner:** CPU `FrameLimiter::waitForNextFrame()` (always owns `effectiveGameFpsLimit` under FSR-FG so `AntiLag2-SDK#3` cannot bypass the cap).
   - **Actions:** Standalone DX11 Anti-Lag 2, NVAPI Reflex, and `PLAT-03` stood down.
4. **No-FG Active (`!presentedViaFgProxy`):**
   - **4a. Vendor Low-Latency Enabled & Available (`NvidiaReflexD3D11Backend` or `AmdAntiLag2D3D11Backend`):**
     - **Owner:** Active vendor D3D11 backend (owns both sleep and `effectiveGameFpsLimit`).
     - **Actions:** `PLAT-03` restored to `cobraLatency_`; CPU `FrameLimiter::waitForNextFrame()` skipped; Waitable SwapChain wait skipped.
   - **4b. Vendor Low-Latency Off or Unavailable:**
     - **Queue Owner:** `PLAT-03` (`SetMaximumFrameLatency`, if configured `1..3`) or Waitable SwapChain (if `P1` opt-in enabled in Borderless).
     - **Cap Owner:** CPU `FrameLimiter::waitForNextFrame()` (if `effectiveGameFpsLimit > 0`).

---

## 4. Unified Architecture & Contracts

### 4.1 Vendor-Neutral `ILatencyBackend` (`src/latency_backend.h` — Implemented in `17.3`)

Replaces all prior conflicting drafts across `PLAN.md` and `docs/`. Keeps NVAPI, Streamline, Anti-Lag 2, and XeLL headers strictly isolated from Cobra hooks (`AGENTS.md`).

```cpp
// Implemented: src/latency_backend.h
namespace edpe {

enum class LatencyMode : uint32_t {
    Off = 0,
    On = 1,       // Low Latency (NVAPI Reflex On / sl.reflex / AMD Anti-Lag 2)
    OnBoost = 2   // Low Latency + Boost (NVIDIA clock boost; maps to On on AMD)
};

enum class LatencyBackendKind : uint32_t {
    None = 0,
    NvidiaReflexD3D11 = 1,     // Phase 17.3 (nvapi64.dll)
    NvidiaStreamlineReflex = 2,// Phase 17.4 (delegated to NvidiaStreamlineFgBackend)
    AmdAntiLag2D3D11 = 3,      // Phase 17.3 (ffx_antilag2_dx11.h)
    AmdAntiLag2D3D12 = 4,      // Phase 17.4 (ffx_antilag2_dx12.h)
    IntelXeLLD3D12 = 5         // Phase 17.5 / P2 Research (libxell.dll, D3D12-only)
};

enum class LatencyMarker : uint32_t {
    SimulationStart,
    SimulationEnd,
    InputSample,
    RenderSubmitStart,
    RenderSubmitEnd,
    PresentStart,
    PresentEnd,
    TriggerFlash
};

struct LatencyTelemetry {
    LatencyBackendKind activeBackend = LatencyBackendKind::None;
    LatencyMode activeMode = LatencyMode::Off;
    bool available = false;
    bool active = false;
    bool ownsFrameCap = false;
    bool flashIndicatorSupported = false;
    bool hasDriverTimingBreakdown = false;
    float totalPipelineLatencyMs = 0.0f;
    float simulationMs = 0.0f;
    float renderSubmitMs = 0.0f;
    float driverQueueMs = 0.0f;
    float gpuRenderMs = 0.0f;
    wchar_t statusText[128] = L"Off";
};

class ILatencyBackend {
public:
    virtual ~ILatencyBackend() = default;
    virtual LatencyBackendKind kind() const = 0;
    virtual bool isAvailable() const = 0;
    virtual const wchar_t* unavailableReason() const = 0;
    virtual bool initialize(ID3D11Device* d3d11Dev, ID3D12Device* d3d12Dev = nullptr) = 0;
    virtual void shutdown() = 0;
    virtual void configure(LatencyMode mode, float maxFpsCap, bool fgActive) = 0;
    virtual void sleep(uint64_t nextFrameId) = 0;
    virtual void setMarker(LatencyMarker marker, uint64_t frameId) = 0;
    virtual LatencyTelemetry queryTelemetry() const = 0;
    virtual void abandonForProcessExit() {}
};

} // namespace edpe
```

### 4.2 Configuration Schema (`edpe.ini` — `src/config.h`, Fail-Open Defaults)

Existing keys `[FrameGeneration] ReflexBoost` and `[FrameLimiter] GameFpsLimit` (`src/config.h`) remain 100% backward-compatible. Keys implemented in `feat/phase-17` (`17.1`–`17.5`):

```ini
[Latency]
; 0 = Off (default, fail-open), 1 = On (Reflex / Anti-Lag 2), 2 = On + Boost (NVIDIA; On on AMD)
Mode=0
; Native D3D11 Flip Model upgrade in Borderless when FG is Off (1 = On by default on Windows 10 1607+/11, 0 = Off; auto-bypassed on older Windows, Wine/Proton, and RenderDoc)
D3D11FlipModel=1
; Buffer count for D3D11 Flip Model (2 = lowest latency, 3 = smoother under GPU spikes)
FlipBufferCount=2
; Fallback IDXGIDevice1::SetMaximumFrameLatency when Reflex/Anti-Lag 2/FG are Off (0 = game default, 1..3; Windows-only)
MaxFrameLatency=0
; Implemented (Phase 17.4c / P1): Opt-in Borderless-only Waitable SwapChain (0 = Off, 1 = On; blocks Exclusive Fullscreen)
WaitableSwapChain=0
; Reflex Analyzer / FLM 16x16 white flash box on mouse click (DEV=1 only, 0 = Off, 1 = On)
FlashIndicator=0

[FrameLimiter]
; Existing: Asynchronous CPU-side post-Present Game FPS limiter (0 = Off, 10..500)
GameFpsLimit=0.0
; Implemented (17.2): VRR-aware automatic FPS cap below active monitor refresh rate (0 = Off, 1 = On; divides by FG multiplier)
VrrAutoCap=0
; Implemented (17.2): Automatically stand down limiter/latency sleep on loading screens (1 = On, 0 = Off)
StandDownOnLoading=1
```

*Migration note:* When `[Latency] Mode` is `0` and `[FrameGeneration] ReflexBoost=1`, DLSS-G continues to honor `ReflexBoost=1` so existing user configs do not regress. Setting `[Latency] Mode=2` synchronizes `ReflexBoost=1` automatically.

### 4.3 F5 Menu & F7 HUD Surface (`17.2`–`17.5` Implemented)

- **F5 Menu (`Upscaling & FPS` tab, `src/ui.cpp`):**
  - `Low Latency` combo (`Off`, `On`, `On + Boost`) with auto-detected vendor label (`NVIDIA Reflex`, `AMD Anti-Lag 2`, or greyed out with `unavailableReason()` on unsupported GPU/driver/Wine).
  - `D3D11 Flip Model (Borderless)` toggle + opt-in `Waitable SwapChain (Borderless)` toggle + `Max Frame Latency` selector (`Game Default`, `1`, `2`, `3`), capability-gated (`[Windows-Only]`, disabled notice under Wine/Proton or RenderDoc).
  - `VRR Auto-Cap` checkbox next to existing `Game FPS Limiter` slider, showing live computed cap (e.g., `138 FPS @ 144 Hz` or `69 Game -> 138 FG`).
  - `DEV=1` `Debug` tab: `Reflex Flash Indicator` toggle, live `Pacing Owner` readout, `D3D11D3D12Bridge::cpuWaitCount()`, and `PresentMode` / `cobraLatency_` diagnostics.
- **F7 Performance HUD (`src/perf_overlay.cpp`):**
  - Add `0.1% Low`, `p99` / `Jitter (ms)` alongside existing `FPS` and `1% Low`.
  - Add compact status chip (`Reflex`, `Reflex+Boost`, `Anti-Lag 2`, `Anti-Lag 2 (DX12)`, `XeLL (DX12)`, `Flip/MPO`, `MaxLat=1`, `VRR Cap`) and optional `Queue / Sim / GPU (ms)` line when vendor latency telemetry (NVAPI Reflex, Streamline `slReflexGetState`, or Intel XeLL) is available.

---

### 4.4 File & `Config` Manifest (`17.1`–`17.5` Implemented)

| Subphase | Status | Files (`src/` & `tests/`) | Modified Existing Files | `edpe::Config` Fields (`src/config.h`) |
| :---: | :---: | :--- | :--- | :--- |
| **17.1** | `Implemented` | `src/d3d11_flip_model.h`, `src/max_frame_latency.h/.cpp`; `tests/d3d11_flip_model_test.cpp`, `tests/max_frame_latency_test.cpp` | `src/dxgi_observer.cpp`, `src/d3d11_proxy.cpp`, `src/config.h`, `CMakeLists.txt` | `latencyD3d11FlipModel` (`bool`, `defaultD3d11FlipModelEnabled()`), `latencyFlipBufferCount` (`unsigned`, `2`), `latencyMaxFrameLatency` (`unsigned`, `0`) |
| **17.2** | `Implemented` | `src/latency_manager.h/.cpp`, `src/pacing_metrics.h`; `tests/pacing_arbitration_test.cpp`, `tests/perf_overlay_metrics_test.cpp` | `src/frame_limiter.h/.cpp`, `src/perf_overlay.h/.cpp`, `src/dxgi_observer.cpp`, `src/config.h`, `tests/frame_limiter_test.cpp`, `CMakeLists.txt` | `frameLimiterVrrAutoCap` (`bool`, `false`), `frameLimiterStandDownOnLoading` (`bool`, `true`) |
| **17.3** | `Implemented` | `src/latency_backend.h`, `src/nvapi_reflex_backend.h/.cpp`, `src/amd_antilag2_backend.h/.cpp`; vendored MIT `ffx_antilag2_dx11.h` (in `external/`); `tests/latency_backend_test.cpp` | `src/dxgi_observer.cpp`, `src/dinput_proxy.h`, `src/input_hook.cpp`, `src/context_census.cpp`, `src/ui.cpp`, `src/config.h`, `CMakeLists.txt` | `latencyMode` (`int`, `0`), `latencyFlashIndicator` (`bool`, `false`) |
| **17.4** | `Implemented` | `external/ffx_antilag2_dx12.h`, `src/amd_antilag2_dx12_backend.h/.cpp`, `src/sl_reflex_telemetry.h`; `tests/amd_antilag2_dx12_test.cpp`, `tests/sl_pcl_telemetry_test.cpp`, `tests/waitable_swapchain_test.cpp` | `src/amd_fsr_fg_backend.h/.cpp`, `src/nvidia_sl_fg_backend.h/.cpp`, `src/fg_integration.h/.cpp`, `src/latency_manager.h/.cpp`, `src/d3d11_flip_model.h`, `src/dxgi_observer.cpp`, `src/perf_overlay.cpp`, `src/ui.cpp`, `src/config.h`, `CMakeLists.txt` | `latencyWaitableSwapChain` (`bool`, `false`) |
| **17.5** | `Implemented` | `src/intel_xell_backend.h/.cpp`; `tests/intel_xell_test.cpp` | `src/fg_integration.h/.cpp`, `src/perf_overlay.cpp`, `src/ui.cpp`, `CMakeLists.txt` | *(uses existing `latencyMode` + D3D12 capability gate)* |

---

## 5. Phased Implementation Plan (`17.1` → `17.5`) & Verification Methodology

### 5.1 Independently Testable Subphases

| Subphase | Priority | Scope & Target Modules | Required Tests (`CTest`) | Acceptance Criteria |
| :---: | :---: | :--- | :--- | :--- |
| **17.1** | **P0** | **Swapchain & Queue Foundation:** `PRES-01` D3D11 Flip Model (`src/dxgi_observer.cpp`, `src/d3d11_proxy.cpp`, hook `Present1`), `PLAT-03` `IDXGIDevice1::SetMaximumFrameLatency` hook + restore, `[Latency]` config parsing (`src/config.h`). | `d3d11_flip_model_test` (descriptor sanitize, `ResizeBuffers` tearing preservation, Exclusive FS guard, fail-open retry); `max_frame_latency_test` (`cobraLatency_` capture, re-entrancy guard, FG/Reflex restore). | PresentMon confirms `Hardware: Independent Flip` / `Hardware Composed: Independent Flip` in Win10/11 Borderless (FG Off); zero `DXGI_ERROR_INVALID_CALL` on Alt-Tab, resize, or fullscreen toggle; `MaxFrameLatency=1` reduces `RenderQueue` depth to 1 and restores on disable/FG. |
| **17.2** | **P0** | **Pacing Hardening, VRR Auto-Cap & F7 Telemetry:** `FrameLimiter` loading/occluded stand-down + VRR refresh-rate formula (`src/frame_limiter.h` / `src/frame_limiter.cpp`), Pacing Ownership State Machine (*proposed* `latency_manager.h` / `latency_manager.cpp`), `PerfTracker` 1000-sample `0.1% Low` / `p99` / jitter (`src/perf_overlay.h` / `src/perf_overlay.cpp`). | Extend `frame_limiter_test` (VRR formula for 60/120/144/165/240 Hz + FG `2x`/`3x`/`4x`, loading stand-down); `pacing_arbitration_test` (mutual exclusion across all 4 state-machine branches); `perf_overlay_metrics_test` (0.1% low, p99, jitter accuracy). | Zero double-sleep across all FG/No-FG transitions; loading screens not throttled; VRR auto-cap stays below display refresh with V-Sync On; F7 0.1% Low & jitter match PresentMon within ±5% at `< 0.05 ms` 15 Hz CPU cost. |
| **17.3** | **P0** | **Standalone Vendor Low-Latency SDKs (`PRES-02`):** `ILatencyBackend`, `NvidiaReflexD3D11Backend` (dynamic `nvapi64.dll` + `InputSample` hook in `src/dinput_proxy.h`/`src/input_hook.cpp` + `RenderSubmitStart` in `src/context_census.cpp`), `AmdAntiLag2D3D11Backend` (`ffx_antilag2_dx11.h`), F5 UI controls. | `latency_backend_test` (mock NVAPI/Anti-Lag 2, marker ordering `Sleep -> SimulationStart -> frameId publish -> InputSample`, off-thread teardown safety, fail-open on missing DLL, `DXGI_PRESENT_TEST` skip). | GPU-bound `osRenderQueueMs` drops from ~16–33 ms to `< 3 ms`; AMD `Alt+Shift+L` OSD activates cleanly on RDNA1+; clean stand-down when FG turns on mid-session; clean fail-open on unsupported GPU / Wine. |
| **17.4** | **P1** | **FG-Coupled D3D12 Latency & Interop Stutter Hardening:** `AmdAntiLag2D3D12Backend` (`ffx_antilag2_dx12.h` in `AmdFsrFgBackend`, `maxFPS=0` + DXGI private data), Streamline `InputSample` + `slReflexGetState` telemetry unification (`src/nvidia_sl_fg_backend.cpp`), D3D11→D3D12 bridge resize/transient audit, optional Borderless-only `WaitableSwapChain` (`17.1b`). | `amd_antilag2_dx12_test` (private-data binding, `maxFPS=0` invariant, `FrameLimiter` co-operation); `sl_pcl_telemetry_test`; `waitable_swapchain_test` (1000 ms timeout watchdog, `CloseHandle`, Exclusive FS rejection). | FSR-FG click-to-photon drops measurably with `GameFpsLimit` still honored; DLSS-G F7 HUD displays live `slReflexGetState` latency breakdown; `D3D11D3D12Bridge::cpuWaitCount()` == 0 in steady state. |
| **17.5** | **P2 / Research** | **Intel XeLL (`libxell.dll`, D3D12-Only):** `IntelXeLLBackend` gated strictly on active `ID3D12Device` (`D3D11D3D12Bridge`), hardware validation on Intel Arc alongside XeSS 3.0.2 / FSR FG. | `intel_xell_test` (capability gate rejecting pure D3D11 `d3d12Dev == nullptr`, fail-open when `libxell.dll` absent). | Activates only when D3D12 bridge is live on supported Intel Arc hardware; hidden/disabled in pure D3D11 mode. |

### 5.2 Benchmarking & Verification Protocol

Validate every subphase across **3 standardized Elite Dangerous: Odyssey scenes** and **3 presentation modes** (`No-FG`, `FSR-FG`, `DLSS-G`):
1. **Scene A — Orbital Starport Docking Bay / Concourse:** GPU-bound lighting + reflections; tests render-queue elimination (`PRES-01`, `PRES-02`, `PLAT-03`) and 1%/0.1% lows.
2. **Scene B — Planetary Asteroid Belt / Ring:** High-FPS flight + HOTAS roll/pitch responsiveness; tests VRR auto-cap, `FrameLimiter` jitter, and FG pacing stability.
3. **Scene C — Powered Odyssey Planetary Settlement (On-Foot Combat):** Mixed CPU/GPU bottleneck; tests anti-starvation behavior of `MaxFrameLatency=1` / `WaitableSwapChain` and stutter spikes.

**Tools & Metrics:**
- **PresentMon (Windows):** `PresentMode` (`Hardware: Independent Flip` / `Hardware Composed: Independent Flip`), `MsBetweenPresents` (avg, 1% low, 0.1% low, p99, stddev), `MsUntilDisplayed`, `RenderQueue`, `ClickToPhoton`.
- **Optical / Driver Tools:** GPUOpen Frame Latency Meter (`FLM`) with `DEV=1` Reflex Flash Indicator; AMD Anti-Lag 2 built-in OSD (`Alt+Shift+L` + Right-Ctrl A/B); `NvAPI_D3D_GetLatency` / `slReflexGetState` in F7 HUD.
- **Captures & Lifecycle Stress:** Microsoft PIX (FG On/Off timeline sync audit), RenderDoc (verify `D3D11FlipModel` & FG fail-open cleanly under `renderdoc.dll`), 20× Alt-Tab + Borderless/Fullscreen toggle + live `F5` FG/LowLatency/GameFpsLimit toggle + loading-screen transitions without black screens, deadlocks, or `DXGI_ERROR_INVALID_CALL`.
