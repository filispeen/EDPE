# Elite Dangerous: Odyssey optimization catalog for EDPE

- Audit date: 2026-12-24
- EDPE baseline: `v0.10.1` (`feat/optimizations` / `master` commit `c66a6db`) `[VERIFIED: git log]`
- Target game: Elite Dangerous: Odyssey 2D Direct3D 11 renderer on Cobra Engine, 4.5.x branch (verified builds `337337`, `337574`, `337764`) `[VERIFIED: src/station_opt_hooks.h]`
- Target platforms: Windows 10/11 (native D3D11 and the D3D11/D3D12 bridge for FSR 4, XeSS 3, and Frame Generation) and Linux/Proton (DXVK, `vkd3d-shader`, `vkd3d-proton`) `[VERIFIED: STATUS.md, docs/linux-proton-and-renderdoc-research.md]`
- Related docs: [PLAN.md](https://www.google.com/search?q=..%2FPLAN.md), [STATUS.md](https://www.google.com/search?q=..%2FSTATUS.md), [elite\_dangerous\_optimization\_roadmap.md](https://www.google.com/search?q=elite_dangerous_optimization_roadmap.md), [v0.8.2-optimizations.md](https://www.google.com/search?q=v0.8.2-optimizations.md), [renderdoc-pipeline-analysis.md](https://www.google.com/search?q=renderdoc-pipeline-analysis.md), [runtime\_rva\_resolver\_design.md](https://www.google.com/search?q=runtime_rva_resolver_design.md), [eng01\_runtime\_render\_scale\_design.md](https://www.google.com/search?q=eng01_runtime_render_scale_design.md), [phase-17-low-latency-framework-research.md](https://www.google.com/search?q=phase-17-low-latency-framework-research.md), [phase-18-nvidia-dlss-rr-research.md](https://www.google.com/search?q=phase-18-nvidia-dlss-rr-research.md), [phase-19-mod-compatibility-research.md](https://www.google.com/search?q=phase-19-mod-compatibility-research.md)

## 1. Scope, layers, and status tags

All items in this catalog are client-side rendering, CPU/GPU pipeline, memory, culling, and presentation optimizations for EDPE (`dxgi.dll` proxy). Gameplay logic, physics, networking, and anything that violates the game's ToS are out of scope.

### 1.1 Implementation layers

| Layer | EDPE mechanism | Patch resilience | Required safeguards |
| :--- | :--- | :--- | :--- |
| `D3D11/DXGI` | COM vtable hooks on `ID3D11Device`, `ID3D11DeviceContext`, and `IDXGI*` from `dxgi.dll` (no `d3d11.dll` proxy, preserving EDHM/3Dmigoto compatibility) `[VERIFIED: src/d3d11_proxy.cpp, src/dxgi_proxy.cpp]` | Highest | Fail open on API or format mismatch; bypass deferred contexts; validate with D3D11 Debug Layer |
| `DXBC` | Structural shader bytecode analysis and replacement via [src/dxbc\_fanout.h](https://www.google.com/search?q=..%2Fsrc%2Fdxbc_fanout.h), disk cache in [src/shader\_cache.cpp](https://www.google.com/search?q=..%2Fsrc%2Fshader_cache.cpp), and hash remapping via [tools/remap\_dxbc\_hashes.py](https://www.google.com/search?q=..%2Ftools%2Fremap_dxbc_hashes.py) `[VERIFIED]` | Medium (breaks if `.arc` shaders recompile) | Verify input/CB signatures; fall back to vanilla shader on mismatch; pass `python3 tests/check_linux_shaders.py` (`-O1`, `EDPE_NO_LDS=1`) |
| `Cobra` | Native inline hooks in `EliteDangerous64.exe` (as in [src/cobra\_camera\_inject.h](https://www.google.com/search?q=..%2Fsrc%2Fcobra_camera_inject.h) and [src/station\_opt\_hooks.cpp](https://www.google.com/search?q=..%2Fsrc%2Fstation_opt_hooks.cpp)) `[VERIFIED]` | High for hotfixes via `edpe::rva_resolver` `[VERIFIED: docs/runtime_rva_resolver_design.md]` | Gate-first checks, prologue and witness verification (`uniqueness == 1`), `SehFaultGuard` / `FaultBudget`, Ghidra check via [tools/findedpeoffsets.java](https://www.google.com/search?q=..%2Ftools%2Ffindedpeoffsets.java) |

### 1.2 Evidence and status tags

Evidence tags:
- `[VERIFIED: <path/log>]`: confirmed directly in EDPE source code, unit tests, RenderDoc captures (`menu.rdc`, `gameplay.rdc`, `edo(issue11).rdc`, `EDO1.rdc`, `EDO2.rdc`, `shipMotions-frame48383.rdc`), or live profiling logs.
- `[INFERRED: <rationale>]`: derived from D3D11, DXGI, DXVK, or `vkd3d-proton` API behavior, or from verified Cobra Engine pipeline structure.
- `[HYPOTHESIS: needs profiling]`: requires a live capture (PIX, RenderDoc, ETW/WPA, PresentMon, `DXVK_HUD`, or Ghidra) before implementation.

Status tags:
- `IMPLEMENTED`: shipped and verified on `master` / `feat/optimizations`.
- `IN_PROGRESS`: approved spec on the active roadmap (Phase 18 or Phase 19).
- `CANDIDATE`: verified open item with a clear implementation path and fail-open contract.
- `RESEARCH_GATE`: open item that needs profiling, A/B testing, or reverse engineering before a `GO / NO-GO` decision.
- `NO-GO` / `REJECTED`: ruled out due to low ROI, regression risk, or pipeline constraints.

## 2. Open optimization backlog

Only open items appear here. Shipped subsystems and resolved gates (`ENG-01`, `GPU-01`, `GPU-02`, `GPU-03`, `GPU-05`, `GPU-06`, `CPU-01`, `MEM-01`, `MEM-02`, `PLAT-04`, `FG-01`, `VIS-02`, `PRES-01`, `PRES-02`, `PRES-03`, `PLAT-03`, `VIS-01`, `station_opt`, Waves 1-4, `CORE-OPT-01..11`) are archived in Section 3 and Section 5.

### 2.1 Open priority matrix

| ID | Title | Domain | Layer | Priority | Win / Proton | Status |
| :--- | :--- | :--- | :--- | :--- | :--- | :--- |
| `ENG-02` | Light-grid cluster builder cache (20-slot per-context LRU state-swap) | Engine / CPU | `Cobra` | Tier 1 | Win + Proton | `RESEARCH_GATE` |
| `MEM-03` | Cross-platform `IDXGIAdapter::GetDesc` `DedicatedVideoMemory` budget cap | VRAM / Memory | `D3D11/DXGI` | Tier 1 | Win + Proton | `CANDIDATE` |
| `MEM-04` | Idle VRAM release for auxiliary `UiLayer`, map-AA, and diagnostic surfaces | VRAM / Memory | `D3D11` | Tier 1 | Win + Proton | `CANDIDATE` |
| `ENG-03` | Hardware-tiered `StreamLoad` / `fRes` pool boost and refresh-aware completion pump | Engine / Streaming | `Cobra` | Tier 1 | Win + Proton | `RESEARCH_GATE` |
| `CPU-02` | Single-load `Draw*` fast path and structural refusal stand-down | CPU / Hook Overhead | `D3D11` | Tier 2 | Win + Proton | `CANDIDATE` |
| `CPU-03` | Split atomic epochs in `ContextShadowState` and DSV-generation memoization | CPU / Hook Overhead | `D3D11` | Tier 2 | Win + Proton | `CANDIDATE` |
| `GPU-07` | `[branch]` early-out audit for absent-layer SRVs in `MotionPass` and `TaaPass` | GPU Shading | `DXBC` | Tier 2 | Win + Proton | `RESEARCH_GATE` |
| `GPU-08` | In-place `R32G8X24_TYPELESS` depth seed and repeat-seed depth-pass skip for `UiLayer` | GPU / UI Pipeline | `D3D11` | Tier 2 | Win + Proton | `RESEARCH_GATE` |
| `GPU-09` | Unified frame-level `TIMESTAMP_DISJOINT` domain and 1-in-16 overlay sub-sampling | GPU / Telemetry | `D3D11` | Tier 2 | Win + Proton | `CANDIDATE` |
| `PRES-04` | Early Per-Monitor DPI awareness (`SetProcessDpiAwarenessContext`) for Windows scaling >100% | Presentation / Scaling | `D3D11/DXGI` | Tier 2 | Win | `CANDIDATE` |
| `CULL-01` | Extend `edpe::station_opt` to Station Concourse, `GuiFocus` System Map bypass, and interiors | Scene Culling | `Cobra` | Tier 2 | Win + Proton | `RESEARCH_GATE` |
| `MEM-05` | Transient surface pool aliasing, dirty-checked CB `UploadCache`, localized menu scissor, and space-dust toggles | VRAM / GPU Bandwidth | `D3D11` | Tier 3 | Win + Proton | `CANDIDATE` |
| `CULL-02` | Instancing and LOD audit for asteroid rings and planetary scatter | Scene Culling / GPU | `D3D11` / `Cobra` | Tier 3 | Win + Proton | `RESEARCH_GATE` |
| `VIS-03` | Orbit-line shader fix (AMD RDNA2/3 and analytic AA) | GPU Shading / Quality | `DXBC` | Tier 3 | Win + Proton | `RESEARCH_GATE` |

> Closed `CORE-OPT` and `ENG-01` items: `CORE-OPT-01..08` (`f54acdc..f0ae956`) and `ENG-01` (live runtime render-scale switching + DRS) are archived as `IMPLEMENTED` in Section 3.1; `CORE-OPT-09` (closed with `MEM-02`), `CORE-OPT-10`, and `CORE-OPT-11` are closed as `NO-GO` / low-ROI in Section 5.

### 2.2 Tier 1 candidates and high-impact gates

#### `ENG-02`: Light-grid cluster builder cache (20-slot per-context LRU state-swap)

- Layer: `Cobra` | Platform: Windows + Linux/Proton.
- Evidence: `[INFERRED: Cobra fragment-culling light-grid cluster builder uses a 1-slot camera-matrix memo that thrashes under 8-frame Halton TAA/upscaler jitter]` / `[HYPOTHESIS: needs profiling]` (requires ETW/WPA trace on build `337764` in Scene A/B).
- Architecture: Resolve the light-grid cluster builder via [src/rva\_resolver.h](https://www.google.com/search?q=..%2Fsrc%2Frva_resolver.h) (`.pdata` + signature scan, avoiding brittle build-pinned RVAs). Maintain a per-context (`thread_local` / lock-free) 20-slot LRU cache using zero-copy state-swap (swapping output cluster buffer pointers with zero `memcpy` and zero hot-path heap allocations), keyed by camera matrix + light parameters. Run 1-in-1024 calls through the original builder for byte-exact self-verification; on any mismatch, immediately trip fail-open and log diagnostics.
- Fail-open and `GO / NO-GO`: Opt-in/default toggle `[Engine] LightGridCache=1`, `uniqueness == 1` via `rva_resolver`, `FaultBudget` SEH trip, stale-slot recycle on system/scene transitions and full buffer release on `shutdown()`. `GO` if ETW/WPA confirms `>= 0.20 ms` CPU savings per frame in Scene A/B with `> 85%` cache hit rate and 0 self-verify mismatches.

#### `MEM-03`: Cross-platform `IDXGIAdapter::GetDesc` `DedicatedVideoMemory` budget cap

- Layer: `D3D11/DXGI` | Platform: Windows + Linux/Proton.
- Evidence: `[VERIFIED: src/dxgi_observer.cpp, src/dxgi_vendor_fix.h]` (`PLAT-01` only intercepts `IDXGIAdapter3::QueryVideoMemoryInfo` under Wine/Proton and is a strict no-op on native Windows) / `[INFERRED: Cobra sizes its texture streaming pool as 0.85 * DXGI_ADAPTER_DESC::DedicatedVideoMemory, ignoring OS dynamic budgets on Windows 11, which pushes 8-12 GB GPUs into Shared System Memory when DLSS/FSR4/FG and UiLayer add 400-900 MB]`.
- Architecture: Chain on the exact same `IDXGIAdapter*::GetDesc` / `GetDesc1` / `GetDesc2` vtable slots (8, 10, 11) as [src/dxgi\_vendor\_fix.h](https://www.google.com/search?q=..%2Fsrc%2Fdxgi_vendor_fix.h) with strict ordering (AMD VendorId restoration first, then VRAM cap). Filter strictly by `_ReturnAddress()` inside `EliteDangerous64.exe` (`imageBase..imageEnd` captured once at startup) so NGX, FSR, XeSS, and DXVK always see full physical VRAM. Compute `reserve = baseModReserve + fgActiveReserve` with a hard `4096 MB` floor, automatic bypass on `>= 16 GB` GPUs unless forced, and `[Memory] GameVramCap=1` / `VramReserveMB=Auto`.
- Fail-open and `GO / NO-GO`: Zero locks, zero owned COM resources, unhook on `shutdown()`, pass-through unchanged `DXGI_ADAPTER_DESC*` on any module-bounds or API failure. `GO` after unit tests (8/12/16/24 GB reserve math + return-address filter) and 30-min Scene A/E A/B verification on 12 GB GPU confirming reduced Shared System Memory spillover and improved 1% low FPS.

#### `MEM-04`: Idle VRAM release for auxiliary `UiLayer`, map-AA, and diagnostic surfaces

- Layer: `D3D11` | Platform: Windows + Linux/Proton.
- Evidence: `[VERIFIED: src/ui_layer.cpp, src/stutter_probe.h, src/shadow_atlas_probe.h]` (`UiLayer` keeps `weaponsHdrTex_`, `weaponsLdrTex_`, `multLayer`, and `hdrLayer` resident until `shutdown()` or `ResizeBuffers`, even during hours of non-combat exploration/station play; diagnostic staging buffers similarly stay resident).
- Architecture: Add a unified `IdleResourceSlot` counter incremented once per frame in `beginFrame()`, calling `.Reset()` on unused `UiLayer` auxiliary targets after `300` idle frames, map-only targets after `450` frames, and diagnostic staging copies after `120` frames, with lazy re-allocation on the first subsequent draw (`~18-45 MB` reclaimed at 1440p, `~40-100 MB` at 4K `[INFERRED: format/resolution footprint]`).
- Fail-open and `GO / NO-GO`: Runs strictly on the immediate D3D11 context thread; if lazy `CreateTexture2D` fails, fall back cleanly to direct drawing under `g_uiLayerFaultBudget`; full cleanup on `ResizeBuffers` and `shutdown()`. `GO` once WARP D3D11 unit test confirms zero COM refcount leaks across `alloc -> 300 idle -> release -> re-alloc`.

#### `ENG-03`: Hardware-tiered `StreamLoad` / `fRes` pool boost and refresh-aware completion pump

- Layer: `Cobra` | Platform: Windows + Linux/Proton.
- Evidence: `[HYPOTHESIS: needs profiling]` (Cobra's stock streaming caps `StreamLoad=30`, `fRes=16`, and fixed `1000 us` render-thread completion pump are tuned for legacy HDDs and can throttle asset streaming or cause traversal hitches on NVMe SSDs).
- Architecture: Resolve streaming cap and pump sites via [src/rva\_resolver.h](https://www.google.com/search?q=..%2Fsrc%2Frva_resolver.h) with `FaultBudget` protection. Detect storage class (NVMe / SATA SSD / Flash; mandatory stand-down on HDD) and system RAM tier to scale `StreamLoad` (`30 -> up to 256`) and `fRes` (`16 -> up to 63`). Tie the render-thread completion pump backoff dynamically to `0.85 * targetFrameTimeMs` from [src/frame\_limiter.cpp](https://www.google.com/search?q=..%2Fsrc%2Fframe_limiter.cpp) / [src/pacing\_metrics.h](https://www.google.com/search?q=..%2Fsrc%2Fpacing_metrics.h) (e.g., `~7.0 ms` at 120 Hz rather than a coarse `33 ms` / 30 fps threshold) so high-refresh flat-screen displays stay hitch-free.
- Fail-open and `GO / NO-GO`: `[Engine] StreamBoost=Auto`, automatic stand-down on HDD, low RAM, or resolver mismatch; restore stock values on `shutdown()`. `GO` if Scene A/E A/B profiling on NVMe at 120-144 Hz shows faster station/Concourse asset load times with equal or better p99 frame time.

### 2.3 Tier 2 CPU, GPU, presentation, and culling candidates

#### `CPU-02`: Single-load `Draw*` fast path and structural refusal stand-down

- Layer: `D3D11` | Platform: Windows + Linux/Proton.
- Evidence: `[VERIFIED: src/context_census.cpp, src/seh_fault_budget.h]` (`observedDrawIndexed` currently runs loading-hologram, viewmodel, `station_opt`, and `s_skinned_motion` checks without a single-load fast-path bypass when features are off, and `FaultBudget` only trips on SEH exceptions, not on continuously incompatible post-chains).
- Architecture: Maintain a single relaxed-atomic feature bitmask (`s_active_draw_features`) in `observedDraw*` so `mask == 0` executes `return forward(...)` in one branch. Add a timed structural stand-down (`5000 ms` continuous refusal trigger, `1500 ms` probe interval) that pauses per-draw/CB inspection when an incompatible third-party hook chain or unexpected render target format prevents upscaling.
- Fail-open and `GO / NO-GO`: Automatically re-engages on the next valid probe; zero state mutation during stand-down. `GO` after hookbench / `PROFILE_SUB` verification confirming near-zero hook overhead with upscaler off or post-chain refused.

#### `CPU-03`: Split atomic epochs in `ContextShadowState` and DSV-generation memoization

- Layer: `D3D11` | Platform: Windows + Linux/Proton.
- Evidence: `[VERIFIED: src/context_state_shadow.h, src/profiler.h]` (`ContextShadowState` tracks bindings but lacks granular invalidation epochs for zero-COM-query validation in `observedDraw*`, `UiLayer`, and `SkinnedMotionTracker`).
- Architecture: Add granular monotonic epochs (`omDepthEpoch`, `omOutputEpoch`, `auxStageEpoch`, `cb1Epoch`) to [src/context\_state\_shadow.h](https://www.google.com/search?q=..%2Fsrc%2Fcontext_state_shadow.h), memoize DSV resolution against `omDepthEpoch`, and replace full sorts in periodic telemetry percentile dumps with `std::nth_element`.
- Fail-open and `GO / NO-GO`: Reset all epochs on `ClearState`, `ResizeBuffers`, and deferred-context boundaries. `GO` if `PROFILE_SUB` confirms lower `draw` / `om` CPU medians in Scene A/B with zero stale-state regressions.

#### `GPU-07`: `[branch]` early-out audit for absent-layer SRVs in `MotionPass` and `TaaPass`

- Layer: `DXBC` | Platform: Windows + Linux/Proton (`--vkd3d`).
- Evidence: `[VERIFIED: src/motion_shader.h]` (`info.w` already carries `hasCockpitTiles`, `hasEmissive`, `hasHoloMask` flags) / `[HYPOTHESIS: needs profiling]` (confirm whether every optional SRV fetch on `t5`/`t6`/`t7` and UI depth is guarded by explicit `[branch]` rather than unconditional `Load`/`SampleLevel` on null/dummy views).
- Architecture: Audit `src/motion_shader.h` and `src/taa_shader.h`, wrap absent-layer SRV loads in `[branch]` on uniform flag bits, and verify `python3 tests/check_linux_shaders.py` (`-O1`, `EDPE_NO_LDS=1`).
- Fail-open and `GO / NO-GO`: Pure shader control-flow refinement with unchanged output semantics. `GO` if GPU timestamp A/B in Scene A/C confirms net pass-time reduction on RTX 3060 and Proton RADV.

#### `GPU-08`: In-place `R32G8X24_TYPELESS` depth seed and repeat-seed depth-pass skip for `UiLayer`

- Layer: `D3D11` | Platform: Windows + Linux/Proton.
- Evidence: `[VERIFIED: src/ui_layer.cpp]` / `[HYPOTHESIS: needs profiling]` (requires RenderDoc bind-flag check on Cobra's depth texture across all `UiLayer` phases in build `337764`).
- Architecture: When the game's depth texture is `R32G8X24_TYPELESS` with `D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE` (1 sample, 1 mip, 1 slice), bind a cached `R32_FLOAT_X8X24_TYPELESS` SRV directly instead of issuing `CopyResource`; on repeat seeds within the same frame at unchanged jitter, skip the depth pass and copy stencil bits only.
- Fail-open and `GO / NO-GO`: Fall back automatically to the existing copy path if the resource format/bind flags do not match; release cached SRV on `ResizeBuffers` and resource change. `GO` after RenderDoc verification and A/B GPU pass timing.

#### `GPU-09`: Unified frame-level `TIMESTAMP_DISJOINT` domain and 1-in-16 overlay sub-sampling

- Layer: `D3D11` | Platform: Windows + Linux/Proton.
- Evidence: `[VERIFIED: src/context_census.cpp]` (currently instantiates three separate `D3D11_QUERY_TIMESTAMP_DISJOINT` query rings at lines 1769, 1952, and 2434, even though each already polls with `D3D11_ASYNC_GETDATA_DONOTFLUSH`).
- Architecture: Consolidate into a single per-frame disjoint-clock domain shared across all GPU pass timers, and add optional `1-in-16` frame sub-sampling (`frameSeq & 15 == 0`) for always-on F7 overlay metrics while keeping full-rate sampling for `DEV=1` benchmark windows.
- Fail-open and `GO / NO-GO`: Release all query COM objects on device change and `shutdown()`. `GO` once verified with D3D11 Debug Layer (0 warnings) and unchanged profiler accuracy.

#### `PRES-04`: Early Per-Monitor DPI awareness (`SetProcessDpiAwarenessContext`) for Windows scaling >100%

- Layer: `D3D11/DXGI` | Platform: Windows.
- Evidence: `[VERIFIED: src/dxgi_observer.cpp, src/d3d11_flip_model.h]` (EDPE does not currently set process DPI awareness; on Windows 10/11 systems with 125%-200% Display Scaling, Cobra may render to a DPI-scaled logical backbuffer unless manual compatibility flags are configured).
- Architecture: Resolve `SetProcessDpiAwarenessContext` dynamically from `user32.dll` (`GetProcAddress`) and invoke it with `DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE` (`-3`) early before game window creation, gated by `[Display] ForcePerMonitorDpi=1`.
- Fail-open and `GO / NO-GO`: Strict no-op if `user32.dll` export is missing (pre-Win10 1703), under Wine/Proton, or if already DPI-aware. `GO` after testing at 125%/150% Windows Display Scaling in windowed, borderless, and fullscreen modes.

#### `CULL-01`: Extend `edpe::station_opt` to Station Concourse, `GuiFocus` System Map bypass, and interiors

- Layer: `Cobra` | Platform: Windows + Linux/Proton (identical PE32+ image under Wine `[VERIFIED: docs/runtime_rva_resolver_design.md §6]`).
- Evidence: `[VERIFIED: src/station_opt.cpp, src/station_opt_core.h, src/station_opt_hooks.h]` (8 Cobra hooks plus `KeepWhy::kReach`, `kRearm`, `ReleaseReason::kPadMissing`, `kOriginShift`, and `bumpRigEpoch()` run stably in sealed hangars on builds `337337/337574/337764`; on-foot D16 sun-shadow skip and read-only `ConcourseDiagState` / `ConcoursePrefixCensus` already run in sun-off Concourse) / `[HYPOTHESIS: needs profiling]` (zone/portal markers for Concourse room culling).
- Prerequisite and research gate: Prerequisite [Runtime .pdata RVA Resolver](https://www.google.com/search?q=runtime_rva_resolver_design.md) is **IMPLEMENTED** (`5f54e38`, `7d4958c`, `5cd7a4e`). Phase 1: add `GuiFocus` (System/Galaxy Map) bypass in [src/station\_opt.cpp](https://www.google.com/search?q=..%2Fsrc%2Fstation_opt.cpp) and verify `skip_rooms_behind_doors` portal/room markers in `AdmissionStore` (`record + 0x208` `viewMask`, `node + 0x00` names, `rig + 0x3A8`) without needing panoramic cubemap baking on Phase 1 (if cubemap baking is ever added later, release the cubemap back-pair between bakes). Never cull NPCs, players, interactive objects, projectiles, or combat-relevant geometry.
- Fail-open and `GO / NO-GO`: Gate-first checks, `uniqueness == 1` via `rva_resolver`, `isValidUserPtr`, `SehFaultGuard`, opt-in `edpe.ini` toggle. `GO` if deterministic seal/portal markers are verified with zero window popping or missing NPCs and `>= 10%` FPS gain in target interiors (Scene A Concourse, Scene B settlement interior).

### 2.4 Tier 3 incremental candidates and research gates

#### `MEM-05`: Transient surface pool aliasing, dirty-checked CB `UploadCache`, localized menu scissor, and space-dust toggles

- Layer: `D3D11` | Platform: Windows + Linux/Proton | Evidence: `[INFERRED: non-overlapping scratch targets across upscaler/UI passes and repeated small CB Map/Unmap calls]` / `[HYPOTHESIS: needs profiling]`.
- Scope: Incremental low-risk polish after Tier 1/2: (a) refcounted transient surface pool aliasing same-size/format scratch textures, (b) generic `memcmp` dirty-checked `UploadCache` for small static/semi-static CBs, (c) clamped scissor/tile-bounds dispatch in `ui_layer_composite_cs.hlsl` when only a localized menu panel is dirty, (d) guardrails for extreme/non-uniform Supersampling ratios (`< 0.5` / `> 2.0`), and (e) optional `supercruise_dust` / `normal_space_dust` toggles (only if Scene E overdraw profiling shows measurable GPU or temporal-stability benefit).
- Fail-open and `GO / NO-GO`: Each sub-item independently toggleable; zero regression in D3D11 Debug Layer and WARP tests.

#### `CULL-02`: Instancing and LOD pipeline audit for asteroid rings and planetary scatter

- Layer: `D3D11` / `Cobra` | Platform: Windows + Linux/Proton | Evidence: `[HYPOTHESIS: needs profiling]`.
- Research gate: Capture RenderDoc and PIX in Scene C (asteroid ring) and Scene D (dense planetary scatter) to measure G-Buffer and `Pass 06` GPU/CPU cost and check whether small decorative rocks can be safely culled from distant `Pass 06` shadow draws without touching visible geometry, collisions, `DSV #2`, or `MotionPass`.
- Fail-open and `GO / NO-GO`: Opt-in; bypass on signature mismatch. `GO` if scatter or rings cost `>= 1.0 ms` GPU or `>= 25%` of `Pass 06` draws and a deterministic filter exists without popping large asteroids or props.

#### `VIS-03`: Orbit-line shader fix (AMD RDNA2/3 and analytic AA)

- Layer: `DXBC` | Platform: Windows + Linux/Proton (`--vkd3d`).
- Evidence: `[INFERRED: docs/elite_dangerous_optimization_roadmap.md §4.1 VIS-03]` / `[HYPOTHESIS: needs profiling]` (waiting on `gameplay_supercruise.rdc`).
- Research gate: Capture `gameplay_supercruise.rdc`, check draw topology (`LINELIST`/`LINESTRIP` vs expanded quads), and build an opt-in `[Quality] FixOrbitLines=1` DXBC replacement (`fwidth` smoothstep AA for quads, or AMD-specific fix for 1 px hardware lines) without disturbing `UiLayer` or `MotionPass`.
- Fail-open and `GO / NO-GO`: Fall back to vanilla shader on hash/signature mismatch. `GO` once topology and hashes are verified in `gameplay_supercruise.rdc` and tested on AMD RDNA2/3 (Windows and RADV).

## 3. Shipped and active baseline

### 3.1 Shipped subsystems and active phases

| Subsystem | Status | Verified result and scope | Files |
| :--- | :--- | :--- | :--- |
| `ENG-01` Live runtime render-scale switching & DRS | `IMPLEMENTED` | `LiveRenderScale` promoted to always-on default (fail-open to `Custom.*.fxcfg` / in-game Supersampling if `matches != 1`, layout validation fails, or SEH faults reach 3). Verified 11/11 `matches == 1` across `256,286` `.pdata` entries on build `337764` (`RenderFrame` `0x28D0100`, `RebuildRenderTargets` `0x28D70A0`); live-verified (`PID 12980`, RTX 3060, 1440p) across 30+ consecutive switches (`1.000 -> 0.333`, down to `853x479`) at `24.3-28.9 ms`, 0 faults. Dynamic Resolution Scaling (DRS) in `drs_controller.h` with `[DRS]` config, discrete ladder, settle-spike immunity, FrameLimiter wait subtraction, pre-FG FPS targeting, CPU-bound hold, and `F5` controls `[VERIFIED: docs/eng01_runtime_render_scale_design.md]` | [src/drs\_controller.h](https://www.google.com/search?q=..%2Fsrc%2Fdrs_controller.h), [docs/eng01\_runtime\_render\_scale\_design.md](https://www.google.com/search?q=eng01_runtime_render_scale_design.md) |
| `CORE-OPT-01..08` Core pipeline optimization packages 1 & 2 | `IMPLEMENTED` | Live-verified in game with zero regressions (`f54acdc..f0ae956`): `CORE-OPT-05` (`f54acdc`) `g_MotionClass` check before `g_CurrDepth.Load` in `cs_rflow_apply` (`!wine` gate untouched); `CORE-OPT-06` (`1fd5958`) O(1) `WeaponCaptureOrdinalTable`, O(N) `WeaponDrawMatcher`, `PSGetShader` dedup, batched `resolve` via `StructuredBuffer<WeaponDrawMeta>` + per-instance `DRAW_INDEX` VB; `CORE-OPT-04` (`9a7de1c`) narrowed `g_scene_ctx_mutex` in `observedOMSetRenderTargets*` and HUD draw hooks (`forward(...)` and shadow state outside lock); `CORE-OPT-07` (`4e22a06`) single-pass scalar bitmask (`m0..m7`, `firstbitlow`) in `cs_cockpit_tiles` under `EDPE_NO_LDS=1` (`dcl_indexableTemp == 0`); `CORE-OPT-01` (`27866fe`) removed duplicate `(0,0)` depth load, added 10x10 `groupshared` under `!EDPE_NO_LDS`, ABA-safe validation cache in `MotionPass::dilateMotionForFg`; `CORE-OPT-02` (`041a7ba`) zero-copy sharpening on HDR and FG-on paths + `lastEvalAppliedSharpening()` for FSR 4; `CORE-OPT-08` (`00fbecb`) `LinearBlitPass` `ditherCb_` dirty-check + ABA-safe `ID3D11DeviceContext4` cache; `CORE-OPT-03` (`f0ae956`) hoisted `sampleUiBlackFloor()` into `groupshared float3 gsUiBlackFloor` in `kUiLayerCompositeCsHlsl` under `!EDPE_NO_LDS` `[VERIFIED: live game test, ctest 74/74]` | [src/residual\_flow\_shader.h](https://www.google.com/search?q=..%2Fsrc%2Fresidual_flow_shader.h), [src/weapon\_motion.h](https://www.google.com/search?q=..%2Fsrc%2Fweapon_motion.h), [src/weapon\_motion.cpp](https://www.google.com/search?q=..%2Fsrc%2Fweapon_motion.cpp), [src/weapon\_motion\_shader.h](https://www.google.com/search?q=..%2Fsrc%2Fweapon_motion_shader.h), [src/context\_census.cpp](https://www.google.com/search?q=..%2Fsrc%2Fcontext_census.cpp), [src/motion\_shader.h](https://www.google.com/search?q=..%2Fsrc%2Fmotion_shader.h), [src/motion\_pass.h](https://www.google.com/search?q=..%2Fsrc%2Fmotion_pass.h), [src/motion\_pass.cpp](https://www.google.com/search?q=..%2Fsrc%2Fmotion_pass.cpp), [src/sharpen\_pass.h](https://www.google.com/search?q=..%2Fsrc%2Fsharpen_pass.h), [src/sharpen\_pass.cpp](https://www.google.com/search?q=..%2Fsrc%2Fsharpen_pass.cpp), [src/upscaler\_backend.h](https://www.google.com/search?q=..%2Fsrc%2Fupscaler_backend.h), [src/upscaler\_backend.cpp](https://www.google.com/search?q=..%2Fsrc%2Fupscaler_backend.cpp), [src/linear\_blit\_pass.h](https://www.google.com/search?q=..%2Fsrc%2Flinear_blit_pass.h), [src/linear\_blit\_pass.cpp](https://www.google.com/search?q=..%2Fsrc%2Flinear_blit_pass.cpp), [src/amd\_fsr4\_engine.cpp](https://www.google.com/search?q=..%2Fsrc%2Famd_fsr4_engine.cpp), [src/intel\_xess\_engine.cpp](https://www.google.com/search?q=..%2Fsrc%2Fintel_xess_engine.cpp), [src/ui\_layer.cpp](https://www.google.com/search?q=..%2Fsrc%2Fui_layer.cpp) |
| `GPU-01` Concourse & Deferred Lighting shaders | `IMPLEMENTED` | 4 opt-in SM 5.0 shader replacements (`FastVolumetricSpots` `-0.44 ms` / `-41.9%`, `FastClusteredIbl` `-0.34 ms` / `-20.6%`, `FastSsao` `-0.15 ms` / `-26.3%`, `DeferredLightCulling` `-0.11 ms` / `-6.6%`) saving `-1.01 ms` combined on `DefLight+SSAO` with zero artifacts; includes `DEV=1` `GPU-01` timestamp profiler (`kMaxSpans=1024`, `kTopShaderCount=12`) and `[Overlay] DumpShaders` `[VERIFIED: PID 10996 edpe.log]` | [src/shader\_opt.h](https://www.google.com/search?q=..%2Fsrc%2Fshader_opt.h), [src/shader\_opt.cpp](https://www.google.com/search?q=..%2Fsrc%2Fshader_opt.cpp), [src/shader\_dump\_targets.h](https://www.google.com/search?q=..%2Fsrc%2Fshader_dump_targets.h), [src/d3d11\_proxy.cpp](https://www.google.com/search?q=..%2Fsrc%2Fd3d11_proxy.cpp), [src/context\_census.cpp](https://www.google.com/search?q=..%2Fsrc%2Fcontext_census.cpp), [tests/shader\_opt\_test.cpp](https://www.google.com/search?q=..%2Ftests%2Fshader_opt_test.cpp), [tests/shader\_dump\_targets\_test.cpp](https://www.google.com/search?q=..%2Ftests%2Fshader_dump_targets_test.cpp) |
| `GPU-02` Redundant `PSSetSamplers` filtering | `IMPLEMENTED` | `[Optimizations] StateFilter=1` deduplicates post-remap `PSSetSamplers` binds (RTSS-compatible; auto-disabled only on chained `dxgi.dll` proxies). Filters `92.7%-94.7%` redundant binds (~1,170-1,380 calls/frame in concourse); `PS`/`RS`/`BS` measured `0.0%` (`NO-GO`) `[VERIFIED: edpe.log]` | [src/context\_state\_shadow.h](https://www.google.com/search?q=..%2Fsrc%2Fcontext_state_shadow.h), [src/context\_census.cpp](https://www.google.com/search?q=..%2Fsrc%2Fcontext_census.cpp), [src/d3d11\_proxy.cpp](https://www.google.com/search?q=..%2Fsrc%2Fd3d11_proxy.cpp), [src/config.h](https://www.google.com/search?q=..%2Fsrc%2Fconfig.h) |
| `GPU-05` Far sun shadow cascade (`C2`) amortization | `IMPLEMENTED` | Opt-in `[Optimizations] AmortizeSunShadowC2=0` (live ImGui toggle). Saves full atlas via legal `CopyResource` after `kSunShadow` unbind, restores only the `H x H` `C2` tile via a depth-only fullscreen pass after `ClearDepthStencilView`, and gates `1/1 \| 1/2 \| 1/4` with a 6-frame settle cooldown on `commitMainCamera` (`rotDeg >= 0.008` or `moveDist >= 0.015` forces `1/1` immediately with zero copy overhead). Live-verified (`PID 3308`, `PID 4504`, `PID 15640`): `-0.21` to `-0.30 ms` net `DirShd` GPU savings and ~75% `C2` draw reduction when stationary, zero flicker or copy overhead in flight, `fb=0` `[VERIFIED]` | [src/shadow\_cascade\_amortize.h](https://www.google.com/search?q=..%2Fsrc%2Fshadow_cascade_amortize.h), [src/context\_census.cpp](https://www.google.com/search?q=..%2Fsrc%2Fcontext_census.cpp), [src/config.h](https://www.google.com/search?q=..%2Fsrc%2Fconfig.h), [src/ui.cpp](https://www.google.com/search?q=..%2Fsrc%2Fui.cpp) |
| `GPU-06` Asteroid ring volumetrics & cockpit glass | `IMPLEMENTED` | Phase 2 live-verified on RTX 3060: `FastRingVolumetrics` (`GO`) saves `-1.54 ms` (`-72%`) at 1440p Native DLAA and `-0.80 ms` (`-73%`) at 720p DLSS Performance with zero artifacts; `FastCockpitGlass` kept opt-in (`-0.01` to `-0.02 ms` at 1440p); `FastRingSprites` (`0x59A23EE4E4F29063`) tested `0.00 ms` (`NO-GO`) and was removed `[VERIFIED]` | [src/shader\_opt.h](https://www.google.com/search?q=..%2Fsrc%2Fshader_opt.h), [src/shader\_opt.cpp](https://www.google.com/search?q=..%2Fsrc%2Fshader_opt.cpp), [src/dxbc\_fanout.h](https://www.google.com/search?q=..%2Fsrc%2Fdxbc_fanout.h), [tools/remap\_dxbc\_hashes.py](https://www.google.com/search?q=..%2Ftools%2Fremap_dxbc_hashes.py) |
| `CPU-01` Hook hot-path (`Unmap5376` & `WeaponMotionTracker`) | `IMPLEMENTED` | Jitter-aware `memoSameProj` and late-pass `lateHit` memoization in `Unmap5376`, `PS`/`BS`/`bsSampleMask` tracking in `ContextShadowState` with ABA-safe `bsCacheEpoch_`, and lock-free `hasTrackedShips_` fast path. Live-verified in concourse (`PID 6012` vs `PID 10996`): `u5376` dropped `0.336-0.342 ms` to `0.104-0.111 ms` (`-0.232 ms`, `-68.4%`), total `CPU map` dropped `0.403-0.410 ms` to `0.182-0.198 ms` (`-0.218 ms`, `-53.6%`), `wmCap` `-4%` per call, 0 faults/rollbacks `[VERIFIED: PID 6012 edpe.log]` | [src/context\_census.cpp](https://www.google.com/search?q=..%2Fsrc%2Fcontext_census.cpp), [src/context\_state\_shadow.h](https://www.google.com/search?q=..%2Fsrc%2Fcontext_state_shadow.h), [src/weapon\_motion.h](https://www.google.com/search?q=..%2Fsrc%2Fweapon_motion.h), [src/weapon\_motion.cpp](https://www.google.com/search?q=..%2Fsrc%2Fweapon_motion.cpp), [tests/context\_state\_shadow\_test.cpp](https://www.google.com/search?q=..%2Ftests%2Fcontext_state_shadow_test.cpp) |
| `VIS-02` Pass 06 sun shadow atlas precision upgrade | `IMPLEMENTED` | Default-on `[Quality] ShadowAtlasPrecision=2` (`0` Off / `1` `R24G8` with `DepthBias * 256` companion RS / `2` `R32` default when `DepthBias == 0`). Promotes `3072x1024`, `3072x3072`, `6144x2048`, `6144x6144` `R16_TYPELESS` atlases with ABA-safe `SetPrivateDataInterface` sentinels, `GPU-02` RS invalidation, and `station_opt` compatibility (`classifyDsv` updated). Live-verified on Windows 11 (`PID 9528`, 21,552 frames) and Proton DXVK (`PID 1044` RX 9070 XT 126,320 frames; `PID 596`/`628` BC-250 ~198k frames): `fmt 53` to `39`, DSV `fmt 40`, `DirShd=0.00-0.06 ms`, 0 errors, `station_opt` `faults=0` `[VERIFIED]` | [src/shadow\_atlas\_upgrade.h](https://www.google.com/search?q=..%2Fsrc%2Fshadow_atlas_upgrade.h), [src/shadow\_atlas\_probe.h](https://www.google.com/search?q=..%2Fsrc%2Fshadow_atlas_probe.h), [src/d3d11\_proxy.cpp](https://www.google.com/search?q=..%2Fsrc%2Fd3d11_proxy.cpp), [src/context\_census.cpp](https://www.google.com/search?q=..%2Fsrc%2Fcontext_census.cpp), [src/station\_opt\_draw\_mask.h](https://www.google.com/search?q=..%2Fsrc%2Fstation_opt_draw_mask.h), [tests/shadow\_atlas\_upgrade\_test.cpp](https://www.google.com/search?q=..%2Ftests%2Fshadow_atlas_upgrade_test.cpp) |
| `PLAT-04` Linux/Proton bundle (`PLAT-01`, `PLAT-02`, spoof diagnostics) | `IMPLEMENTED` | DXVK AMD-as-NVIDIA spoof diagnostics (`F5` overlay + log hint for `DXVK_CONFIG="dxgi.customVendorId=-1;dxgi.hideAmdGpu=False"`), `IDXGIAdapter3::QueryVideoMemoryInfo` hook (`[Linux] VramHeadroomMB`), `dxgi_vendor_fix.h` AMD VendorId restoration (`0x10DE -> 0x1002`), and D3D12-to-D3D11 shared texture fallback (`ALLOW_SIMULTANEOUS_ACCESS \| ALLOW_RENDER_TARGET`); unit-tested, live Proton validation pending `[VERIFIED]` | [src/gpu\_vendor.h](https://www.google.com/search?q=..%2Fsrc%2Fgpu_vendor.h), [src/dxgi\_vendor\_fix.h](https://www.google.com/search?q=..%2Fsrc%2Fdxgi_vendor_fix.h), [src/dxgi\_observer.cpp](https://www.google.com/search?q=..%2Fsrc%2Fdxgi_observer.cpp), [src/d3d12\_bridge.cpp](https://www.google.com/search?q=..%2Fsrc%2Fd3d12_bridge.cpp), [src/config.h](https://www.google.com/search?q=..%2Fsrc%2Fconfig.h), [src/ui.cpp](https://www.google.com/search?q=..%2Fsrc%2Fui.cpp), [tests/gpu\_vendor\_test.cpp](https://www.google.com/search?q=..%2Ftests%2Fgpu_vendor_test.cpp), [tests/d3d11\_d3d12\_bridge\_test.cpp](https://www.google.com/search?q=..%2Ftests%2Fd3d11_d3d12_bridge_test.cpp) |
| `FG-01` D3D11/D3D12 bridge sync & presenter | `IMPLEMENTED` | Coalesces redundant `D3D11D3D12Bridge::waitAllGpuIdle()` calls across resize bursts and reuses the `D3D12ProxyPresenter` `WS_CHILD` HWND across FG toggles to avoid the ~175 ms DWM transient; unit-tested, live FG hardware validation pending `[VERIFIED]` | [src/d3d12\_bridge.cpp](https://www.google.com/search?q=..%2Fsrc%2Fd3d12_bridge.cpp), [src/d3d12\_bridge.h](https://www.google.com/search?q=..%2Fsrc%2Fd3d12_bridge.h), [src/fg\_integration.cpp](https://www.google.com/search?q=..%2Fsrc%2Ffg_integration.cpp), [src/fg\_integration.h](https://www.google.com/search?q=..%2Fsrc%2Ffg_integration.h), [tests/fg\_integration\_test.cpp](https://www.google.com/search?q=..%2Ftests%2Ffg_integration_test.cpp) |
| Optimized Stations (`edpe::station_opt`) | `IMPLEMENTED` | Lock-free exterior geometry culling via 8 Cobra hooks (`AdmissionStore`, `rigVeto`, `ProducerB[0..1]`, `PadReader[0..3]` for builds `337337/337574/337764`), `KeepWhy::kReach` / `kRearm` / `kPadMissing` / `bumpRigEpoch`, D16 sun shadow skip (`OptimizedStationSunShadows`) in sealed hangars and sun-off Concourse, deferred sun lighting gate, and `ConcourseDiagState` diagnostics `[VERIFIED]` | [src/station\_opt.cpp](https://www.google.com/search?q=..%2Fsrc%2Fstation_opt.cpp), [src/station\_opt\_hooks.h](https://www.google.com/search?q=..%2Fsrc%2Fstation_opt_hooks.h), [src/station\_opt\_draw\_mask.h](https://www.google.com/search?q=..%2Fsrc%2Fstation_opt_draw_mask.h), [src/station\_opt\_core.h](https://www.google.com/search?q=..%2Fsrc%2Fstation_opt_core.h) |
| EDPE Waves 1-4 + P0/P1/P2-A/P2-B (CPU/GPU/VRAM/Skinning/Bridge) | `IMPLEMENTED` | Cut EDPE internal overhead to ~0.34 ms CPU and ~0.30 ms GPU (excluding upscaler evaluation) at 1440p; ABA-safe `VsCb1Cache`, `ContextShadowState`, per-site `FaultBudget`, DXBC skinning cloner + `SkinnedMotionTracker` (`SharedPalettePoolCache`/`PaletteRingCache`), DittoSR 0.7.0, DLSS Preset E + NGX override parser, disk `ShaderCache`, precompiled FXC DXBC `MotionPass`, zero-copy/scissor `UiBlurPass`, `D3D11_USAGE_DYNAMIC` buffers, shared `ID3D12Device`, and direct `MotionPass` UAV writes `[VERIFIED]` | [docs/v0.8.2-optimizations.md](https://www.google.com/search?q=v0.8.2-optimizations.md), [src/vs\_cb1\_cache.h](https://www.google.com/search?q=..%2Fsrc%2Fvs_cb1_cache.h), [src/seh\_fault\_budget.h](https://www.google.com/search?q=..%2Fsrc%2Fseh_fault_budget.h), [src/dxbc\_skin\_clone.cpp](https://www.google.com/search?q=..%2Fsrc%2Fdxbc_skin_clone.cpp), [src/skinned\_motion\_tracker.cpp](https://www.google.com/search?q=..%2Fsrc%2Fskinned_motion_tracker.cpp), [src/dittosr\_pass.cpp](https://www.google.com/search?q=..%2Fsrc%2Fdittosr_pass.cpp), [src/ngx\_context.cpp](https://www.google.com/search?q=..%2Fsrc%2Fngx_context.cpp), [src/shader\_cache.cpp](https://www.google.com/search?q=..%2Fsrc%2Fshader_cache.cpp), [tools/compile\_motion\_shaders.py](https://www.google.com/search?q=..%2Ftools%2Fcompile_motion_shaders.py), [src/ui\_blur\_pass.cpp](https://www.google.com/search?q=..%2Fsrc%2Fui_blur_pass.cpp) |
| Wine/Proton hardening & sampler/CB pools | `IMPLEMENTED` | `CbMapBounce` (8-slot RAM bounce for WC BAR `Map(WRITE_DISCARD)`), lock-free `SamplerBiasManager` (1024 slots), `EDPE_NO_LDS=1`, `-O1` compilation under Wine, and `gpu_vendor.h` AMD spoof guard `[VERIFIED]` | [src/cb\_map\_bounce.h](https://www.google.com/search?q=..%2Fsrc%2Fcb_map_bounce.h), [src/sampler\_bias\_manager.cpp](https://www.google.com/search?q=..%2Fsrc%2Fsampler_bias_manager.cpp), [src/gpu\_vendor.h](https://www.google.com/search?q=..%2Fsrc%2Fgpu_vendor.h), [tests/check\_linux\_shaders.py](https://www.google.com/search?q=..%2Ftests%2Fcheck_linux_shaders.py) |
| Preserve Native UI, `BloomDither`, `FlareStab` | `IMPLEMENTED` | 3-layer native `UiLayer` + additive HDR weapons-fire layer, station flare stabilization (`flare_stab.h`), and TPDF IGN dithering (`tonemap_dither.h`, `VIS-01` base; full `HighPrecisionTonemapTarget` tracked in roadmap) `[VERIFIED]` | [src/ui\_layer.cpp](https://www.google.com/search?q=..%2Fsrc%2Fui_layer.cpp), [src/flare\_stab.h](https://www.google.com/search?q=..%2Fsrc%2Fflare_stab.h), [src/tonemap\_dither.h](https://www.google.com/search?q=..%2Fsrc%2Ftonemap_dither.h) |
| Phase 17 Low-Latency (`PRES-01`, `PRES-02`, `PLAT-03`) | `IMPLEMENTED` | `17.1-17.5` on `master`: `D3D11FlipModel` (`PRES-01`), `SetMaximumFrameLatency` (`PLAT-03`), `WaitableSwapChain`, `LatencyManager` (VRR Auto-Cap, `pacing_metrics.h`, `MonitorFromWindow` fallback), standalone NVAPI Reflex D3D11, AMD Anti-Lag 2 DX11/DX12, Intel XeLL, and Streamline Reflex telemetry; live hardware validation pending `[VERIFIED]` | [src/frame\_limiter.cpp](https://www.google.com/search?q=..%2Fsrc%2Fframe_limiter.cpp), [src/d3d11\_flip\_model.h](https://www.google.com/search?q=..%2Fsrc%2Fd3d11_flip_model.h), [src/max\_frame\_latency.cpp](https://www.google.com/search?q=..%2Fsrc%2Fmax_frame_latency.cpp), [src/latency\_manager.cpp](https://www.google.com/search?q=..%2Fsrc%2Flatency_manager.cpp), [src/nvapi\_reflex\_backend.cpp](https://www.google.com/search?q=..%2Fsrc%2Fnvapi_reflex_backend.cpp), [src/amd\_antilag2\_backend.cpp](https://www.google.com/search?q=..%2Fsrc%2Famd_antilag2_backend.cpp), [src/intel\_xell\_backend.cpp](https://www.google.com/search?q=..%2Fsrc%2Fintel_xell_backend.cpp) |
| Phase 18 G-Buffer & DLSS-NR | `IN_PROGRESS` | `18.1` DXBC audit of `RTV0..3`, `18.2a` G-Buffer reactive/specular masking, `18.2b` Specular AA, `18.3` DLSS-NR; DLSS-RR rejected `[VERIFIED]` | [docs/phase-18-nvidia-dlss-rr-research.md](https://www.google.com/search?q=phase-18-nvidia-dlss-rr-research.md) |
| Phase 19 Mod Compat (`VIS-04`) | `IN_PROGRESS` | `[Proxy] ChainDxgiDll` + lazy post-`DllMain` chaining + `isSelfDxgiLoadRequest` shipped; `ChainD3D11Dll`, `EdhmCompatMode`, and `VIS-04` structural matcher specified `[VERIFIED]` | [src/dxgi\_proxy.cpp](https://www.google.com/search?q=..%2Fsrc%2Fdxgi_proxy.cpp), [src/system\_dll.h](https://www.google.com/search?q=..%2Fsrc%2Fsystem_dll.h), [docs/phase-19-mod-compatibility-research.md](https://www.google.com/search?q=phase-19-mod-compatibility-research.md) |
| Runtime `.pdata` RVA Resolver | `IMPLEMENTED` | 4-tier resolution (`Tier 0..3`) with direct PE32+ `.pdata` reading, multi-hop `UNW_FLAG_CHAININFO` spans, strict `uniqueness == 1`, atomic `edpe_rva_cache.ini` (`SchemaVersion=1`), `[Diagnostics] RuntimeRvaScan=1`, and all-or-nothing `StationOpt` (`r1/r2/r3 <= 0x2000`). Verified 9/9 `matches == 1` across `256,286` `.pdata` entries on `EliteDangerous64.exe` build `337764` (`5f54e38`, `7d4958c`, `5cd7a4e`) `[VERIFIED: extract_hook_signatures.py, rva_resolver_test]` | [src/rva\_resolver.h](https://www.google.com/search?q=..%2Fsrc%2Frva_resolver.h), [src/rva\_resolver.cpp](https://www.google.com/search?q=..%2Fsrc%2Frva_resolver.cpp), [src/cobra\_camera\_inject.h](https://www.google.com/search?q=..%2Fsrc%2Fcobra_camera_inject.h), [src/station\_opt\_hooks.h](https://www.google.com/search?q=..%2Fsrc%2Fstation_opt_hooks.h), [src/station\_opt\_hooks.cpp](https://www.google.com/search?q=..%2Fsrc%2Fstation_opt_hooks.cpp), [tools/extract\_hook\_signatures.py](https://www.google.com/search?q=..%2Ftools%2Fextract_hook_signatures.py), [tests/rva\_resolver\_test.cpp](https://www.google.com/search?q=..%2Ftests%2Frva_resolver_test.cpp) |

### 3.2 Legacy ID mapping

Maps every ID from the `2026-11-15` draft and [elite\_dangerous\_optimization\_roadmap.md](https://www.google.com/search?q=elite_dangerous_optimization_roadmap.md) to its current status.

| Legacy item / ID | Source | Current mapping | Status |
| :--- | :--- | :--- | :--- |
| Shader hash replacement and simplification | `2026-11-15` doc | `GPU-01`, `GPU-06`, `VIS-03` | `IMPLEMENTED` / `RESEARCH_GATE` |
| D3D11 state caching and redundant call filtering | `2026-11-15` doc | `GPU-02` (`PSSetSamplers` only) + Section 5 (`Clear*` rejected) | `IMPLEMENTED` / `REJECTED` |
| Resource and streaming optimization (`Create*` / `UpdateSubresource` / `Map`) | `2026-11-15` doc | Section 5 (`MEM-01` / `GPU-04` and `MEM-02`); `MEM-03..05` & `ENG-03` open in Section 2 | `NO-GO` / `CANDIDATE` |
| Geometry and draw call reduction | `2026-11-15` doc | `station_opt`, `GPU-05`, `CULL-01`, `CULL-02` + Section 5 | `IMPLEMENTED` / `RESEARCH_GATE` |
| `PRES-01`, `PRES-02`, `PLAT-03` | Roadmap | Section 3.1 (Phase 17.1-17.5) | `IMPLEMENTED` |
| `PRES-03` | Roadmap | Section 5 (`NO-GO` / low-ROI) | `NO-GO` |
| `VIS-03` | Roadmap | Section 2.4 (Tier 3) | `RESEARCH_GATE` |
| `VIS-01` | Roadmap | Section 3.1 (`BloomDither` shipped; `HighPrecisionTonemapTarget` in roadmap) | `IMPLEMENTED` |
| `VIS-02` | Roadmap | Section 3.1 (`ShadowAtlasPrecision=2` default) | `IMPLEMENTED` |
| `VIS-04` | Roadmap | Section 3.1 (Phase 19.2-19.3) | `IN_PROGRESS` |
| `GPU-01`, `GPU-02` | Roadmap | Section 3.1 | `IMPLEMENTED` |
| `GPU-03`, `GPU-04` | Roadmap | Section 5 (`NO-GO`, verified 2026-12-19 / 2026-12-20) | `NO-GO` |
| `PLAT-01`, `PLAT-02` | Roadmap | Section 3.1 (`PLAT-04`) | `IMPLEMENTED` |

## 4. Profiling playbook and recorded benchmarks

No `[HYPOTHESIS]` candidate enters production code without live profiling under this protocol.

### 4.1 Standardized benchmark scenes

| Scene | Location and conditions | Primary load profile | Target candidates |
| :--- | :--- | :--- | :--- |
| Scene A: Station Hangar / Concourse | Coriolis/Orbis station: sealed hangar plus Concourse by the panoramic window | Directional CSM (`Pass 06`), `Pass 25-29`, light-grid clustering, GPU-bound presentation queue, UI/HUD, skinned NPCs, VRAM pressure | `ENG-02`, `ENG-03`, `MEM-03`, `MEM-04`, `CPU-02`, `CPU-03`, `GPU-07`, `GPU-08`, `GPU-09`, `CULL-01` |
| Scene B: Powered On-Foot Settlement | Powered Odyssey surface settlement at night or dusk with active spotlights and NPCs | Worst-case CPU draw calls (2,500-5,000+), light-grid clustering, Spot Shadows, SSAO (`Pass 14-16`), Deferred Lighting (`Pass 23-24`), Bloom (`Pass 36-45`) | `ENG-02`, `CPU-02`, `CPU-03`, `CULL-01` |
| Scene C: Asteroid Ring (RES) | Dense planetary ring with dust/fog and direct sunlight | Instanced geometry/LOD, `Pass 27` transparent overdraw, `MotionPass`, `ResidualFlow`, `FgDilate` | `GPU-07`, `CULL-02` |
| Scene D: Planetary Surface (Atmosphere) | Low flight and landing on a thin-atmosphere planet with dense scatter | Atmospheric raymarching, planetary scatter, far shadow cascade (`Pass 06` Cascade 2), viewmodel MV, SRV depth-tested HUD | `GPU-08`, `CULL-02` |
| Scene E: Supercruise and Orbital Glide | Supercruise jump, dark nebula, orbit lines, orbital glide, and settlement landing (15-30 min) | Asset streaming, `Create*`/staging/readback stalls, 8-12 GB VRAM pressure, DPI scaling, orbit lines, space dust, `eval_reset` | `MEM-03`, `MEM-04`, `MEM-05`, `ENG-03`, `PRES-04`, `VIS-03` |

### 4.2 Tools and mandatory checks

1. FPS and frame pacing: PresentMon or CapFrameX (Windows) / MangoHud (Proton), `60 s` for Scenes A-D or `15-30 min` for Scene E after 30 s warmup. Record `Avg FPS`, `1% Low`, `0.1% Low`, `p99 MsBetweenPresents`, `PresentMode`, and `MsUntilDisplayed`.
2. Per-pass GPU timings: built-in `DEV=1` `GPU-01` `ID3D11Query` pass profiler (`[Overlay] EnableProfiler=1`, `[Overlay] DEV=1`), Microsoft PIX (Windows), or AMD RGP / Nsight (Linux). Never use RenderDoc replay timings to rank GPU ms.
3. Frame and shader inspection: RenderDoc with FG disabled (`FSR 3.1.2` or `TAAv2`, `[RenderDoc] EnableAnnotations=1`); on Proton use `WINEDLLOVERRIDES="dxgi=n,b" ENABLE_VULKAN_RENDERDOC_CAPTURE=1 DXVK_DEBUG=markers DXVK_ASYNC=0 %command%`. For DXBC/ASM dumps, set `[Overlay] DumpShaders` (`all`, `ps`, `cs`, `vs`, `targets`, or hex hashes) with `DEV=1`.
4. CPU profiling: `EDPE PROFILE_SUB` (120-frame medians/p95 across `map`, `om`, `draw`, `wmCap`, `defVp`, `upscaleHook`), 15 s ETW/WPA traces (`CPU` + `DirectX`), and `hookbench`.
5. Pre-PR automated checks:
   - `ctest --test-dir build-ninja --output-on-failure`
   - `python3 tests/check_linux_shaders.py` (plus `--vkd3d` in Linux CI) for any HLSL or DXBC change.

### 4.3 Before/after benchmark record template

```markdown
### Benchmark Record: <ID> (<Name>)
- Date / EDPE Commit / Elite Build: YYYY-MM-DD / `<sha>` / `4.5.x (<build>)`
- Setup: GPU + driver, CPU, OS / Proton + DXVK version, resolution, Upscaler + Mode, FG On/Off
- Scene: Scene <A/B/C/D/E> (`60 s` / `30 min`)
- Before (Baseline): Avg FPS | 1% Low | 0.1% Low | Target Pass GPU ms | CPU Hook ms | VRAM MB
- After (Candidate): Avg FPS | 1% Low | 0.1% Low | Target Pass GPU ms | CPU Hook ms | VRAM MB
- Delta: `+X.X%` Avg | `+X.X%` 1% Low | `-X.XX ms` Pass | `-X.XX ms` CPU | `+/-X MB` VRAM
- Validation: D3D11 Debug Layer (0 errors) | RenderDoc visual diff (clean) | `check_linux_shaders.py` (pass)
- Verdict: `GO` / `NO-GO` (reason)
```

### 4.4 Recorded live gate benchmarks

#### `GPU-01` and `GPU-02` concourse gates (`PID 10996`, 2026-12-19)

Windows 11 Build 26300, i7-10700K, RTX 3060 12 GB (driver `617.14`), `2560x1440` Native DLAA (Preset K, LDR), Flip Model (`buffers=2, tearing=1`), `StateFilter=1` (`93.1%-94.3%` `PSSamp` filtered), stationary Station Concourse (`300f` windows).

| Target pass / shader | Baseline (All OFF) | All 4 ON | Delta | Verdict |
| :--- | :--- | :--- | :--- | :--- |
| `frame` (GPU total) | `18.86-18.95 ms` | `17.95-18.08 ms` | `~-0.9 ms` | `GO` |
| `DefLight` (full pass) | `9.09-9.19 ms` | `8.25-8.31 ms` | `-0.86 ms` | `GO` |
| `SSAO` (full pass) | `0.73-0.74 ms` | `0.58-0.59 ms` | `-0.15 ms` | `GO` |
| `DefLight/CS` ClusteredIbl (`0x5998146D464F5C0E`) | `1.63-1.64 ms` | `1.30-1.31 ms` | `-0.34 ms` (`-20.6%`) | `GO` (`FastClusteredIbl`) |
| `DefLight/PS` VolumetricSpot (`0xA06033D8A3015744`) | `1.04-1.06 ms` | `0.61-0.62 ms` | `-0.44 ms` (`-41.9%`) | `GO` (`FastVolumetricSpots`) |
| `SSAO/CS` Deinterleaved (`0x9347F8FC2DCE0248`) | `0.56-0.58 ms` | `0.42-0.43 ms` | `-0.15 ms` (`-26.3%`) | `GO` (`FastSsao`) |
| `DefLight/PS` TubeLight (`0x2DB678B6B558B604`) | `1.66-1.68 ms` | `1.55-1.57 ms` | `-0.11 ms` (`-6.6%`) | `GO` (`DeferredLightCulling`) |
| `DefLight/PS` ShadowedSpot (`0x1A53D2791C12CE92`) | `0.95 ms` | `0.96 ms` | `0.00 ms` (prior `discard` `+0.04 ms`) | `NO-GO` (removed) |
| `DefLight/PS` ShadowedRect (`0xD3891373E13BAD40`) | `0.90 ms` | `0.90 ms` | `0.00 ms` (prior `discard` `+0.07 ms`) | `NO-GO` (removed) |

Measured pass gates below `0.50 ms` (`NO-GO`): `FastBloom` `Pass 36-45` (`0.08-0.10 ms`), `FastShadowFilter` `Pass 07-08` (`0.11-0.14 ms`), `EnvProbe / Radar` `Pass 25-29` (`0.04-0.14 ms`, `PID 16732`, zero 1 Hz spikes), `SpotShadowAtlasScale` (`0.02-0.03 ms` steady, `0.08 ms` entry peak).

`GPU-02` redundant bind rates (`300f` concourse windows): `PSSetShader` `0.0%` (`0 / 412,959-562,630`), `RSSetState` `0.0%` (`0 / 25,130-36,185`), `OMSetBlendState` `0.0%` (`0 / 63,711-81,838`), `PSSetSamplers` post-remap `93.5%-94.7%` (`315,072-413,245 / 336,898-438,781`, `GO`).

#### `MEM-01` / `GPU-04` Scene E stutter audit (`PID 17844`, 2026-12-20)

Build `e3d0546`, RTX 3060 12 GB, `2560x1440` Native DLAA, `VIS-02 R32`, `GPU-05` active (`fb=0`), 34,331 frames / 114 windows (`ovf=0/0`, `sup=247`).
- EDPE internal (`edpe=1`): `0` spikes across all 34,331 frames.
- Cobra `>= 1.0 ms` spikes (`1,015` total across 62/114 windows): `MapRead` `730` (`71.9%`, max `18.80 ms`, dominated by `24 B` staging and `1.68-1.74 MB` `originReanchor` terrain readbacks), `CreateTex2D` `262` (`25.8%`, max `42.21 ms` at load, `1.0-4.9 ms` in flight), `CreateBuffer` `15` (`1.5%`), `CreateCS` `8` (`0.8%`, load only), `CreateVS`/`CreatePS`/`UpdateSubresource`/`CopyStaging` `0` spikes.
- `GPU-04` `USAGE_DEFAULT` CBs: only 2 descriptors (`16 B` `0.99/f` and `96 B` `1.96/f`), peak `3.00/f` (`~0.0025 ms/f`, 16.7x below the `>= 50/f` gate). Phase 2 ruled `NO-GO`; Phase 1 `DEV=1` probe (`src/stutter_probe.h`) kept permanently for diagnostics.

#### `GPU-05` Cascade 2 amortization (`PID 3308` / `PID 4504` / `PID 15640`, 2026-12-20)

RTX 3060, `2560x1440` Native DLAA, `VIS-02 R32`, `3072x1024` sun shadow atlas (`C0`, `C1`, `C2` `1024x1024` tiles, `Other = 0.0`). Baseline `C2` accounted for `196.7-213.0` draws/f (`38.6%` median) and `0.31-0.47 ms` (`53.6%` median of `DirShd`). With `AmortizeSunShadowC2=1`, stationary `1/4` windows cut `DirShd` by `-0.21` to `-0.30 ms` (`C2` draws down ~75%), while active flight and maneuvers ran at `1/1` with `0` restores, `0` saves, `0` flicker, and `fb=0`.

## 5. Ruled-out and low-ROI approaches (kill-list)

| Approach | Reason for `NO-GO` / low ROI | Evidence |
| :--- | :--- | :--- |
| Global `D3D11On12` wrapper for Cobra | Heavy CPU/driver translation overhead, breaks DXVK/Proton, loses to `D3D11D3D12Bridge` plus native D3D11 Flip Model (`PRES-01`). | `[VERIFIED: docs/elite_dangerous_optimization_roadmap.md §5]` |
| Heuristic `DrawIndexed` culling by `indexCount` or bounds | Walls and occluders often have low triangle counts; causes light leaking and geometry popping. Safe culling requires Cobra admission hooks (`station_opt`). | `[VERIFIED: docs/elite_dangerous_optimization_roadmap.md §5]` |
| Filtering `ClearRenderTargetView` / `ClearDepthStencilView` | Tracking every write through aliased views, UAVs, `Copy*`, `Resolve`, `GenerateMips`, and Flip-Model `Present` is brittle; one missed dirty state corrupts the frame for tiny ROI. | `[VERIFIED: docs/elite_dangerous_optimization_roadmap.md §5]` |
| Blocking or faking `D3D11_MAP_READ` on Cobra buffers | Breaks CPU readbacks (terrain `originReanchor`, occlusion queries, screenshots, internal state). | `[VERIFIED: PID 17844 edpe.log, roadmap §5]` |
| `GPU-03` (`Pass 25-29` Env Probe / Radar) amortization | Measured `0.04-0.08 ms` in concourse and `0.04-0.14 ms` steady in flight and planetary ports (`PID 16732`), zero 1 Hz spikes, far below the `>= 0.50 ms` gate. | `[VERIFIED: PID 16732 edpe.log]` |
| `MEM-01` Phase 2 / `GPU-04` (`USAGE_DEFAULT` to `USAGE_DYNAMIC`) | Only 2 CB buckets totaling `3.00/f` (`~0.0025 ms/f`, 0 spikes), 16.7x below the `>= 50/f` gate. | `[VERIFIED: PID 17844 edpe.log]` |
| `FastBloom`, `FastShadowFilter`, `SpotShadowAtlasScale`, `OthCS 0x6FE04AF836BB1DBA`, `FastRingSprites 0x59A23EE4E4F29063` | All fell below the `>= 0.50 ms` gate (`0.00-0.14 ms`), or (`OthCS`) had no safe approximation. | `[VERIFIED: PID 10996 edpe.log]` |
| Per-pixel `discard` on `ShadowedSpot` (`0x1A53D2791C12CE92`) and `ShadowedRect` (`0xD3891373E13BAD40`) | Regressed `+0.04 ms` and `+0.07 ms` in live A/B by breaking early-Z and warp coherence on screen-bounded volumes. | `[VERIFIED: PID 14924 & PID 10996 edpe.log]` |
| Redundant bind filtering for `PSSetShader`, `RSSetState`, `OMSetBlendState` (`GPU-02`) | Measured `0.0%` redundant binds across 300-frame concourse windows because Cobra already filters them internally. | `[VERIFIED: edpe.log]` |
| NVIDIA DLSS-RR / AMD FSR Ray Regeneration / NRD / OIDN | Ray-tracing denoisers do not fit Cobra's pure-raster D3D11 pipeline and require pre-lighting demodulated signals. | `[VERIFIED: docs/phase-18-nvidia-dlss-rr-research.md]` |
| Skipping `OutDepth` (`EDPE_CanonicalDepth`) in `MotionPass` for FSR 4 / XeSS / FG | Breaks the `CopyResource` fast path and triggers a separate 12 B/px depth-extract compute pass. Safe only for `BasicTaa` with FG Off. | `[VERIFIED: docs/v0.8.2-optimizations.md §2 #3]` |
| Patching vendor DLLs (`sl.interposer.dll`) or reverse-chaining `dinput8.dll` | Conflicts with `src/input_hook.cpp`, breaks early DXGI factory hook (`PRES-01`), breaks `WINEDLLOVERRIDES="dxgi=n,b"`, and carries legal/stability risk. | `[VERIFIED: docs/phase-19-mod-compatibility-research.md]` |
| Removing `D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS` (`src/d3d12_bridge.cpp:532-535`) | Required by Windows D3D11 `OpenSharedResource1` for non-depth shared textures exported from D3D12. | `[VERIFIED: src/d3d12_bridge.cpp]` |
| Changing `AmdFsrFgBackend` `tryAsync = false` (`src/amd_fsr_fg_backend.cpp:304`) | Keeps FSR FG synchronous on the Direct queue to prevent WDDM preemption spikes against D3D11 and keep `slotPresentFence_` accurate. | `[VERIFIED: src/amd_fsr_fg_backend.cpp]` |
| Removing `memset` in `StationMotionTracker::onMapDiscard` (`src/station_motion.cpp:146`) | Clears stale trailing instance slots before upload; dirty-range tracking is possible in theory, but low ROI against the risk of phantom Kabsch instances. | `[VERIFIED: src/station_motion.cpp]` |
| 1x1 CS prepass for `UiLayer` PS / Wine and `UiCompositePass` cleanup (`CORE-OPT-03`) | `sampleUiBlackFloor()` hits L1 cache (2 loads typical), so a 1x1 CS dispatch/barrier costs more than it saves. `UiCompositePass` (`src/ui_composite_shader.h`) is dead code with zero callers in `src/`. | `[VERIFIED: src/ui_layer.cpp, src/ui_composite_pass.cpp]` |
| Caching `FgUiPackPass` UAV creation (`src/fg_ui_pack_pass.cpp:204-211`) or `GetFullscreenState` (`src/dxgi_observer.cpp:717`) | `fg_integration.cpp:1492-1499` already passes a cached `sharedUiUav_[slot]` (0 calls/frame in production). Caching `GetFullscreenState` risks stale `ALLOW_TEARING` failures that permanently latch `presentTearingBlocked = true` (`dxgi_observer.cpp:873-881`). | `[VERIFIED: src/fg_integration.cpp, src/dxgi_observer.cpp]` |
| Cutting `Fsr4Slot` / `XessSlot` from 4 to 2 slots (`CORE-OPT-09`) | `waitOnD3D11` is a GPU-side wait; with 2-3 frames queued on the GPU, a 2-slot ring causes CPU stalls in `beginCommandList` (`WaitForSingleObject`). | `[VERIFIED: src/d3d12_bridge.cpp:651-664, 725-728]` |
| Shared D3D12 queue, deferred `waitOnD3D11`, and conditional post-Present signal (`CORE-OPT-10`) | No live GPUView/WPA proof of an actual stall; high deadlock and incompatibility risk with Streamline queue-wrapping and DXVK; post-Present skip only triggers in menus/passthrough. | `[VERIFIED: src/d3d12_presenter.cpp, src/fg_integration.cpp, src/amd_fsr4_engine.cpp, src/intel_xess_engine.cpp]` |
| `SampleHistoryCatmullRom` clamp relaxation and `EDPE_NO_GATHER` guards in `taa_shader.h` (`CORE-OPT-11`) | Starfield preservation takes priority; `p00..p11` already hit L1 ~100% alongside `s2`, branching on `mClass == kClassSky` introduces warp divergence and 1 px ringing risk on thin geometry and orbit lines; `EDPE_NO_GATHER` yields 0 gain on Windows and has no confirmed DXVK bug in TAA. | `[VERIFIED: src/taa_shader.h, src/taa_pass.cpp]` |
| `PRES-03` Optional 10-bit SDR (`R10G10B10A2_UNORM`) swapchain | Windows-only; `BloomDither` (TPDF IGN) already eliminates visible 8-bit banding, while 2-bit alpha adds `DEST_ALPHA` artifact risk for `UiLayer`, ImGui, Pass 54, and FG transitions. | `[VERIFIED: src/tonemap_dither.h, docs/renderdoc-pipeline-analysis.md]` |
| `MEM-02` 8 GB VRAM census, dynamic 64 MiB SO pool, and 3-slot `CORE-OPT-09` ring | Wave 2 already removed `350-600+ MB` idle VRAM and live settlement usage is `4.5-5.1 GB`; 3-slot `CORE-OPT-09` yields only `~32.8-53.1 MiB` and `0.00 ms` FPS gain, and the 64 MiB SO pool does not justify a separate profiling cycle. | `[VERIFIED: docs/v0.8.2-optimizations.md §3.3, live settlement profiling]` |
| Optimizing `EliteDangerous64.exe` AI, physics, networking, or P2P instancing | Out of rendering scope, unreachable from D3D11, and carries crash, desync, and ToS/anti-cheat risk. | `[VERIFIED: PLAN.md §1]` |
