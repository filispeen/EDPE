# Elite Dangerous: Odyssey optimization catalog for EDPE

- Audit date: 2026-12-21
- EDPE baseline: `v0.10.1` (`master` commit `147eb31`) `[VERIFIED: git log]`
- Target game: Elite Dangerous: Odyssey 2D Direct3D 11 renderer on Cobra Engine, 4.5.x branch (verified builds `337337`, `337574`, `337764`) `[VERIFIED: src/station_opt_hooks.h]`
- Target platforms: Windows 10/11 (native D3D11 and the D3D11/D3D12 bridge for FSR 4, XeSS 3, and Frame Generation) and Linux/Proton (DXVK, `vkd3d-shader`, `vkd3d-proton`) `[VERIFIED: STATUS.md, docs/linux-proton-and-renderdoc-research.md]`
- Related docs: [PLAN.md](https://www.google.com/search?q=..%2FPLAN.md), [STATUS.md](https://www.google.com/search?q=..%2FSTATUS.md), [elite\_dangerous\_optimization\_roadmap.md](https://www.google.com/search?q=elite_dangerous_optimization_roadmap.md), [v0.8.2-optimizations.md](https://www.google.com/search?q=v0.8.2-optimizations.md), [renderdoc-pipeline-analysis.md](https://www.google.com/search?q=renderdoc-pipeline-analysis.md), [runtime\_rva\_resolver\_design.md](https://www.google.com/search?q=runtime_rva_resolver_design.md), [phase-17-low-latency-framework-research.md](https://www.google.com/search?q=phase-17-low-latency-framework-research.md), [phase-18-nvidia-dlss-rr-research.md](https://www.google.com/search?q=phase-18-nvidia-dlss-rr-research.md), [phase-19-mod-compatibility-research.md](https://www.google.com/search?q=phase-19-mod-compatibility-research.md)

## 1. Scope, layers, and status tags

All items in this catalog are client-side rendering, CPU/GPU pipeline, memory, culling, and presentation optimizations for EDPE (`dxgi.dll` proxy). Gameplay logic, physics, networking, and anything that violates the game's ToS are out of scope.

### 1.1 Implementation layers

| Layer | EDPE mechanism | Patch resilience | Required safeguards |
| :--- | :--- | :--- | :--- |
| `D3D11/DXGI` | COM vtable hooks on `ID3D11Device`, `ID3D11DeviceContext`, and `IDXGI*` from `dxgi.dll` (no `d3d11.dll` proxy, preserving EDHM/3Dmigoto compatibility) `[VERIFIED: src/d3d11_proxy.cpp, src/dxgi_proxy.cpp]` | Highest | Fail open on API or format mismatch; bypass deferred contexts; validate with D3D11 Debug Layer |
| `DXBC` | Structural shader bytecode analysis and replacement via [src/dxbc\_fanout.h](https://www.google.com/search?q=..%2Fsrc%2Fdxbc_fanout.h), disk cache in [src/shader\_cache.cpp](https://www.google.com/search?q=..%2Fsrc%2Fshader_cache.cpp), and hash remapping via [tools/remap\_dxbc\_hashes.py](https://www.google.com/search?q=..%2Ftools%2Fremap_dxbc_hashes.py) `[VERIFIED]` | Medium (breaks if `.arc` shaders recompile) | Verify input/CB signatures; fall back to vanilla shader on mismatch; pass `python3 tests/check_linux_shaders.py` (`-O1`, `EDPE_NO_LDS=1`) |
| `Cobra` | Native inline hooks in `EliteDangerous64.exe` (as in [src/cobra\_camera\_inject.h](https://www.google.com/search?q=..%2Fsrc%2Fcobra_camera_inject.h) and [src/station\_opt\_hooks.cpp](https://www.google.com/search?q=..%2Fsrc%2Fstation_opt_hooks.cpp)) `[VERIFIED]` | Low without resolver; high for hotfixes once `edpe::rva_resolver` lands `[VERIFIED: docs/runtime_rva_resolver_design.md]` | Gate-first checks, prologue and witness verification (`uniqueness == 1`), `SehFaultGuard`, Ghidra check via [tools/findedpeoffsets.java](https://www.google.com/search?q=..%2Ftools%2Ffindedpeoffsets.java) |

### 1.2 Evidence and status tags

Evidence tags:
- `[VERIFIED: <path/log>]`: confirmed directly in EDPE source code, unit tests, RenderDoc captures (`menu.rdc`, `gameplay.rdc`, `edo(issue11).rdc`, `EDO1.rdc`, `EDO2.rdc`, `shipMotions-frame48383.rdc`), or live profiling logs.
- `[INFERRED: <rationale>]`: derived from D3D11, DXGI, DXVK, or `vkd3d-proton` API behavior, or from verified Cobra Engine pipeline structure.
- `[HYPOTHESIS: needs profiling]`: requires a live capture (PIX, RenderDoc, ETW/WPA, PresentMon, `DXVK_HUD`, or Ghidra) before implementation.

Status tags:
- `IMPLEMENTED`: shipped and verified on `master`.
- `IN_PROGRESS`: approved spec on the active roadmap (Phase 18, Phase 19, or `Runtime .pdata RVA Resolver`).
- `CANDIDATE`: verified open item with a clear implementation path and fail-open contract.
- `RESEARCH_GATE`: open item that needs profiling, A/B testing, or reverse engineering before a `GO / NO-GO` decision.
- `NO-GO` / `REJECTED`: ruled out due to low ROI, regression risk, or pipeline constraints.

## 2. Open optimization backlog

Only open items appear here. Shipped subsystems and resolved gates (`GPU-01`, `GPU-02`, `GPU-03`, `GPU-05`, `GPU-06`, `CPU-01`, `MEM-01`, `PLAT-04`, `FG-01`, `VIS-02`, `PRES-01`, `PRES-02`, `PLAT-03`, `VIS-01`, `station_opt`, Waves 1-4, `CORE-OPT-01..08`) are archived in Section 3 and Section 5.

### 2.1 Open priority matrix

| ID | Title | Domain | Layer | Priority | Win / Proton | Status |
| :--- | :--- | :--- | :--- | :--- | :--- | :--- |
| `CULL-01` | Extend `edpe::station_opt` to Station Concourse, settlement interiors, and planetary bases | Scene Culling | `Cobra` | Tier 3 | Win + Proton | `RESEARCH_GATE` |
| `CULL-02` | Instancing and LOD audit for asteroid rings and planetary scatter | Scene Culling / GPU | `D3D11` / `Cobra` | Tier 3 | Win + Proton | `RESEARCH_GATE` |
| `ENG-01` | Runtime render-scale switching without restart (below `0.5f`) and DRS foundation | Engine / Upscaling | `Cobra` + `D3D11` | Tier 3 | Win + Proton | `RESEARCH_GATE` |
| `MEM-02` | 8 GB VRAM census (Upscaler + FG + `UiLayer`), intermediate buffer aliasing, and deferred `CORE-OPT-09` (3-slot ring on FG Off, ~32.8-53.1 MiB) | Memory / VRAM | `D3D11/12` | Tier 3 | Win + Proton | `RESEARCH_GATE` |
| `VIS-03` | Orbit-line shader fix (AMD RDNA2/3 and analytic AA) | GPU Shading / Quality | `DXBC` | Tier 3 | Win + Proton | `RESEARCH_GATE` |
| `PRES-03` | Optional 10-bit SDR (`R10G10B10A2_UNORM`) swapchain on top of `PRES-01` | Presentation | `DXGI` + `D3D11` | Tier 3 | Win-Only | `RESEARCH_GATE` |

> Closed `CORE-OPT` items: `CORE-OPT-01..08` are archived as `IMPLEMENTED` in Section 3.1 (`f54acdc..f0ae956`); `CORE-OPT-09` is deferred into `MEM-02` below; `CORE-OPT-10` and `CORE-OPT-11` are closed as `NO-GO` in Section 5.

### 2.2 Cobra engine and platform research gates (`Tier 3`)

Each item below requires a dedicated Ghidra, RenderDoc, or PIX pass before writing production code.

#### `CULL-01`: Extend `edpe::station_opt` to Station Concourse, settlement interiors, and planetary bases

- Layer: `Cobra` | Platform: Windows + Linux/Proton (identical PE32+ image under Wine `[VERIFIED: docs/runtime_rva_resolver_design.md §6]`).
- Evidence: `[VERIFIED: src/station_opt.cpp, src/station_opt_hooks.h]` (8 Cobra hooks run stably in sealed hangars on builds `337337/337574/337764`; on-foot D16 sun-shadow skip and read-only `ConcourseDiagState` / `ConcoursePrefixCensus` already run in sun-off Concourse) / `[HYPOTHESIS: needs profiling]` (zone/portal markers for geometry admission culling).
- Prerequisite and research gate: Ship [Runtime .pdata RVA Resolver](https://www.google.com/search?q=runtime_rva_resolver_design.md) first so extra Cobra hooks do not multiply patch maintenance. Check in Ghidra whether `AdmissionStore` (`record + 0x208` `viewMask`, `node + 0x00` names, `rig + 0x3A8`) exposes deterministic interior/portal markers. Unlike sealed hangars, the Concourse looks into the docking bay through panoramic windows, so blind box culling would blank out the window view. Never cull NPCs, players, interactive objects, projectiles, or combat-relevant geometry.
- Fail-open and `GO / NO-GO`: Gate-first checks, `uniqueness == 1` via `rva_resolver`, `isValidUserPtr`, `SehFaultGuard`, opt-in `edpe.ini` toggle. `GO` if deterministic seal/portal markers are verified with zero window popping or missing NPCs and `>= 10%` FPS gain in target interiors (Scene A Concourse, Scene B settlement interior).

#### `CULL-02`: Instancing and LOD pipeline audit for asteroid rings and planetary scatter

- Layer: `D3D11` / `Cobra` | Platform: Windows + Linux/Proton | Evidence: `[HYPOTHESIS: needs profiling]`.
- Research gate: Capture RenderDoc and PIX in Scene C (asteroid ring) and Scene D (dense planetary scatter) to measure G-Buffer and `Pass 06` GPU/CPU cost and check whether small decorative rocks can be safely culled from distant `Pass 06` shadow draws without touching visible geometry, collisions, `DSV #2`, or `MotionPass`.
- Fail-open and `GO / NO-GO`: Opt-in; bypass on signature mismatch. `GO` if scatter or rings cost `>= 1.0 ms` GPU or `>= 25%` of `Pass 06` draws and a deterministic filter exists without popping large asteroids or props.

#### `ENG-01`: Live runtime render-scale switching without restart and DRS foundation

- Layer: `Cobra` + `D3D11` | Platform: Windows + Linux/Proton.
- Evidence: `[VERIFIED: PLAN.md §3 Phase 10, src/config.h, src/config.c, src/dxgi_proxy.cpp]` (`<SSAAMultiplier>` currently syncs via `Custom.*.fxcfg`) / `[HYPOTHESIS: needs profiling]` (location of Cobra's `0.5f` lower clamp and runtime G-Buffer rebuild safety).
- Research gate: After `edpe::rva_resolver` lands, analyze `EliteDangerous64.exe`'s render-scale apply routine in Ghidra to check whether relaxing the `0.5f` floor (down to `0.333f` for Ultra Performance) is safe and whether Cobra, `ContextCensus`, `MotionPass`, `UiLayer`, and `D3D11D3D12Bridge` handle dynamic `renderW x renderH` changes without VRAM leaks or black screens.
- Fail-open and `GO / NO-GO`: Fall back to `Custom.*.fxcfg` if `matches != 1` or target recreation fails. `GO` if 10 consecutive scale switches (`1.0x`, `0.67x`, `0.50x`, `0.33x`, `1.0x`) across DLSS, FSR, XeSS, TAAv2, and FG pass with 0 crashes, 0 VRAM leaks, and `< 250 ms` switch time.

#### `MEM-02`: 8 GB GPU VRAM census and intermediate buffer aliasing

- Layer: `D3D11/12` | Platform: Windows + Linux/Proton.
- Evidence: `[VERIFIED: docs/v0.8.2-optimizations.md §3.3]` (Wave 2 cut 350-600+ MB idle VRAM via lazy `sharedUi_` and `WeaponMotionTracker` allocation) / `[HYPOTHESIS: needs profiling]` (remaining peak under Ultra + FSR 4 / XeSS 3 + FG + `UiLayer` + 64 MiB SO pool).
- Research gate: Run a per-object VRAM census at 1440p and 4K via PIX Memory Profiler and `DXVK_HUD=memory` in Scene E (30 min on an 8 GB GPU). Evaluate: (1) dynamically sizing the `WeaponMotionTracker` SO pool instead of holding 64 MiB in empty scenes; (2) trimming ring depth where `cpuWaitCount() == 0` (deferred `CORE-OPT-09`: 3-slot `Fsr4Slot` / `XessSlot` ring when FG is Off, ~32.8-53.1 MiB VRAM saved, 0.00 ms FPS gain, keeping 4 slots when FG zero-copy borrow is active and verifying `cpuWaitCount() == 0`); (3) checking Cobra's response to `IDXGIAdapter3::QueryVideoMemoryInfo` (`PLAT-01`).
- Fail-open and `GO / NO-GO`: Opt-in or automatic on `<= 8 GB` GPUs, expanding on overflow. `GO` if `>= 100 MB` of VRAM can be saved at 1440p with zero rise in `cpuWaitCount()` or GPU frametime.

#### `VIS-03`: Orbit-line shader fix (AMD RDNA2/3 and analytic AA)

- Layer: `DXBC` | Platform: Windows + Linux/Proton (`--vkd3d`).
- Evidence: `[INFERRED: docs/elite_dangerous_optimization_roadmap.md §4.1 VIS-03]` / `[HYPOTHESIS: needs profiling]` (waiting on `gameplay_supercruise.rdc`).
- Research gate: Capture `gameplay_supercruise.rdc`, check draw topology (`LINELIST`/`LINESTRIP` vs expanded quads), and build an opt-in `[Quality] FixOrbitLines=1` DXBC replacement (`fwidth` smoothstep AA for quads, or AMD-specific fix for 1 px hardware lines) without disturbing `UiLayer` or `MotionPass`.
- Fail-open and `GO / NO-GO`: Fall back to vanilla shader on hash/signature mismatch. `GO` once topology and hashes are verified in `gameplay_supercruise.rdc` and tested on AMD RDNA2/3 (Windows and RADV).

#### `PRES-03`: Optional 10-bit SDR (`R10G10B10A2_UNORM`) swapchain on top of `PRES-01`

- Layer: `DXGI` + `D3D11` | Platform: Windows-only (`!isRunningUnderWine()`).
- Evidence: `[VERIFIED: docs/renderdoc-pipeline-analysis.md, src/d3d11_flip_model.h]` (`PRES-01` Flip Model is on `master`; Cobra uses `R8G8B8A8_UNORM` for `Tex#6879` and swapchain `Tex#44`) / `[HYPOTHESIS: needs profiling]` (`Tex#6879` descriptor uniqueness and 2-bit destination alpha usage in `UiLayer`, ImGui, and Pass 54).
- Research gate: Gate opt-in `[Presentation] TenBitOutput=0|1` on `IDXGIOutput6::GetDesc1().BitsPerColor >= 10` before swapchain creation, audit `DEST_ALPHA` blend states in RenderDoc, and ensure `LinearBlitPass` converts cleanly if FG is toggled on.
- Fail-open and `GO / NO-GO`: Default `0`; fall back to `R8G8B8A8_UNORM` on 8-bit displays or `CreateSwapChain` failure. `GO` once RenderDoc confirms zero 2-bit alpha artifacts and clean FG transitions in Scene E.

## 3. Shipped and active baseline

### 3.1 Shipped subsystems and active phases

| Subsystem | Status | Verified result and scope | Files |
| :--- | :--- | :--- | :--- |
| `CORE-OPT-01..08` Core pipeline optimization packages 1 & 2 | `IMPLEMENTED` | Live-verified in game with zero regressions (`f54acdc..f0ae956`): `CORE-OPT-05` (`f54acdc`) `g_MotionClass` check before `g_CurrDepth.Load` in `cs_rflow_apply` (`!wine` gate untouched); `CORE-OPT-06` (`1fd5958`) O(1) `WeaponCaptureOrdinalTable`, O(N) `WeaponDrawMatcher`, `PSGetShader` dedup, batched `resolve` via `StructuredBuffer<WeaponDrawMeta>` + per-instance `DRAW_INDEX` VB; `CORE-OPT-04` (`9a7de1c`) narrowed `g_scene_ctx_mutex` in `observedOMSetRenderTargets*` and HUD draw hooks (`forward(...)` and shadow state outside lock); `CORE-OPT-07` (`4e22a06`) single-pass scalar bitmask (`m0..m7`, `firstbitlow`) in `cs_cockpit_tiles` under `EDPE_NO_LDS=1` (`dcl_indexableTemp == 0`); `CORE-OPT-01` (`27866fe`) removed duplicate `(0,0)` depth load, added 10×10 `groupshared` under `!EDPE_NO_LDS`, ABA-safe validation cache in `MotionPass::dilateMotionForFg`; `CORE-OPT-02` (`041a7ba`) zero-copy sharpening on HDR and FG-on paths + `lastEvalAppliedSharpening()` for FSR 4; `CORE-OPT-08` (`00fbecb`) `LinearBlitPass` `ditherCb_` dirty-check + ABA-safe `ID3D11DeviceContext4` cache; `CORE-OPT-03` (`f0ae956`) hoisted `sampleUiBlackFloor()` into `groupshared float3 gsUiBlackFloor` in `kUiLayerCompositeCsHlsl` under `!EDPE_NO_LDS` `[VERIFIED: live game test, ctest 74/74]` | [src/residual_flow_shader.h](../src/residual_flow_shader.h), [src/weapon_motion.h](../src/weapon_motion.h), [src/weapon_motion.cpp](../src/weapon_motion.cpp), [src/weapon_motion_shader.h](../src/weapon_motion_shader.h), [src/context_census.cpp](../src/context_census.cpp), [src/motion_shader.h](../src/motion_shader.h), [src/motion_pass.h](../src/motion_pass.h), [src/motion_pass.cpp](../src/motion_pass.cpp), [src/sharpen_pass.h](../src/sharpen_pass.h), [src/sharpen_pass.cpp](../src/sharpen_pass.cpp), [src/upscaler_backend.h](../src/upscaler_backend.h), [src/upscaler_backend.cpp](../src/upscaler_backend.cpp), [src/linear_blit_pass.h](../src/linear_blit_pass.h), [src/linear_blit_pass.cpp](../src/linear_blit_pass.cpp), [src/amd_fsr4_engine.cpp](../src/amd_fsr4_engine.cpp), [src/intel_xess_engine.cpp](../src/intel_xess_engine.cpp), [src/ui_layer.cpp](../src/ui_layer.cpp) |
| `GPU-01` Concourse & Deferred Lighting shaders | `IMPLEMENTED` | 4 opt-in SM 5.0 shader replacements (`FastVolumetricSpots` `-0.44 ms` / `-41.9%`, `FastClusteredIbl` `-0.34 ms` / `-20.6%`, `FastSsao` `-0.15 ms` / `-26.3%`, `DeferredLightCulling` `-0.11 ms` / `-6.6%`) saving `-1.01 ms` combined on `DefLight+SSAO` with zero artifacts; includes `DEV=1` `GPU-01` timestamp profiler (`kMaxSpans=1024`, `kTopShaderCount=12`) and `[Overlay] DumpShaders` `[VERIFIED: PID 10996 edpe.log]` | [src/shader\_opt.h](https://www.google.com/search?q=..%2Fsrc%2Fshader_opt.h), [src/shader\_opt.cpp](https://www.google.com/search?q=..%2Fsrc%2Fshader_opt.cpp), [src/shader\_dump\_targets.h](https://www.google.com/search?q=..%2Fsrc%2Fshader_dump_targets.h), [src/d3d11\_proxy.cpp](https://www.google.com/search?q=..%2Fsrc%2Fd3d11_proxy.cpp), [src/context\_census.cpp](https://www.google.com/search?q=..%2Fsrc%2Fcontext_census.cpp), [tests/shader\_opt\_test.cpp](https://www.google.com/search?q=..%2Ftests%2Fshader_opt_test.cpp), [tests/shader\_dump\_targets\_test.cpp](https://www.google.com/search?q=..%2Ftests%2Fshader_dump_targets_test.cpp) |
| `GPU-02` Redundant `PSSetSamplers` filtering | `IMPLEMENTED` | `[Optimizations] StateFilter=1` deduplicates post-remap `PSSetSamplers` binds (RTSS-compatible; auto-disabled only on chained `dxgi.dll` proxies). Filters `92.7%-94.7%` redundant binds (~1,170-1,380 calls/frame in concourse); `PS`/`RS`/`BS` measured `0.0%` (`NO-GO`) `[VERIFIED: edpe.log]` | [src/context\_state\_shadow.h](https://www.google.com/search?q=..%2Fsrc%2Fcontext_state_shadow.h), [src/context\_census.cpp](https://www.google.com/search?q=..%2Fsrc%2Fcontext_census.cpp), [src/d3d11\_proxy.cpp](https://www.google.com/search?q=..%2Fsrc%2Fd3d11_proxy.cpp), [src/config.h](https://www.google.com/search?q=..%2Fsrc%2Fconfig.h) |
| `GPU-05` Far sun shadow cascade (`C2`) amortization | `IMPLEMENTED` | Opt-in `[Optimizations] AmortizeSunShadowC2=0` (live ImGui toggle). Saves full atlas via legal `CopyResource` after `kSunShadow` unbind, restores only the `H x H` `C2` tile via a depth-only fullscreen pass after `ClearDepthStencilView`, and gates `1/1 | 1/2 | 1/4` with a 6-frame settle cooldown on `commitMainCamera` (`rotDeg >= 0.008` or `moveDist >= 0.015` forces `1/1` immediately with zero copy overhead). Live-verified (`PID 3308`, `PID 4504`, `PID 15640`): `-0.21` to `-0.30 ms` net `DirShd` GPU savings and ~75% `C2` draw reduction when stationary, zero flicker or copy overhead in flight, `fb=0` `[VERIFIED]` | [src/shadow\_cascade\_amortize.h](https://www.google.com/search?q=..%2Fsrc%2Fshadow_cascade_amortize.h), [src/context\_census.cpp](https://www.google.com/search?q=..%2Fsrc%2Fcontext_census.cpp), [src/config.h](https://www.google.com/search?q=..%2Fsrc%2Fconfig.h), [src/ui.cpp](https://www.google.com/search?q=..%2Fsrc%2Fui.cpp) |
| `GPU-06` Asteroid ring volumetrics & cockpit glass | `IMPLEMENTED` | Phase 2 live-verified on RTX 3060: `FastRingVolumetrics` (`GO`) saves `-1.54 ms` (`-72%`) at 1440p Native DLAA and `-0.80 ms` (`-73%`) at 720p DLSS Performance with zero artifacts; `FastCockpitGlass` kept opt-in (`-0.01` to `-0.02 ms` at 1440p); `FastRingSprites` (`0x59A23EE4E4F29063`) tested `0.00 ms` (`NO-GO`) and was removed `[VERIFIED]` | [src/shader\_opt.h](https://www.google.com/search?q=..%2Fsrc%2Fshader_opt.h), [src/shader\_opt.cpp](https://www.google.com/search?q=..%2Fsrc%2Fshader_opt.cpp), [src/dxbc\_fanout.h](https://www.google.com/search?q=..%2Fsrc%2Fdxbc_fanout.h), [tools/remap\_dxbc\_hashes.py](https://www.google.com/search?q=..%2Ftools%2Fremap_dxbc_hashes.py) |
| `CPU-01` Hook hot-path (`Unmap5376` & `WeaponMotionTracker`) | `IMPLEMENTED` | Jitter-aware `memoSameProj` and late-pass `lateHit` memoization in `Unmap5376`, `PS`/`BS`/`bsSampleMask` tracking in `ContextShadowState` with ABA-safe `bsCacheEpoch_`, and lock-free `hasTrackedShips_` fast path. Live-verified in concourse (`PID 6012` vs `PID 10996`): `u5376` dropped `0.336-0.342 ms` to `0.104-0.111 ms` (`-0.232 ms`, `-68.4%`), total `CPU map` dropped `0.403-0.410 ms` to `0.182-0.198 ms` (`-0.218 ms`, `-53.6%`), `wmCap` `-4%` per call, 0 faults/rollbacks `[VERIFIED: PID 6012 edpe.log]` | [src/context\_census.cpp](https://www.google.com/search?q=..%2Fsrc%2Fcontext_census.cpp), [src/context\_state\_shadow.h](https://www.google.com/search?q=..%2Fsrc%2Fcontext_state_shadow.h), [src/weapon\_motion.h](https://www.google.com/search?q=..%2Fsrc%2Fweapon_motion.h), [src/weapon\_motion.cpp](https://www.google.com/search?q=..%2Fsrc%2Fweapon_motion.cpp), [tests/context\_state\_shadow\_test.cpp](https://www.google.com/search?q=..%2Ftests%2Fcontext_state_shadow_test.cpp) |
| `VIS-02` Pass 06 sun shadow atlas precision upgrade | `IMPLEMENTED` | Default-on `[Quality] ShadowAtlasPrecision=2` (`0` Off / `1` `R24G8` with `DepthBias * 256` companion RS / `2` `R32` default when `DepthBias == 0`). Promotes `3072x1024`, `3072x3072`, `6144x2048`, `6144x6144` `R16_TYPELESS` atlases with ABA-safe `SetPrivateDataInterface` sentinels, `GPU-02` RS invalidation, and `station_opt` compatibility (`classifyDsv` updated). Live-verified on Windows 11 (`PID 9528`, 21,552 frames) and Proton DXVK (`PID 1044` RX 9070 XT 126,320 frames; `PID 596`/`628` BC-250 ~198k frames): `fmt 53` to `39`, DSV `fmt 40`, `DirShd=0.00-0.06 ms`, 0 errors, `station_opt` `faults=0` `[VERIFIED]` | [src/shadow\_atlas\_upgrade.h](https://www.google.com/search?q=..%2Fsrc%2Fshadow_atlas_upgrade.h), [src/shadow\_atlas\_probe.h](https://www.google.com/search?q=..%2Fsrc%2Fshadow_atlas_probe.h), [src/d3d11\_proxy.cpp](https://www.google.com/search?q=..%2Fsrc%2Fd3d11_proxy.cpp), [src/context\_census.cpp](https://www.google.com/search?q=..%2Fsrc%2Fcontext_census.cpp), [src/station\_opt\_draw\_mask.h](https://www.google.com/search?q=..%2Fsrc%2Fstation_opt_draw_mask.h), [tests/shadow\_atlas\_upgrade\_test.cpp](https://www.google.com/search?q=..%2Ftests%2Fshadow_atlas_upgrade_test.cpp) |
| `PLAT-04` Linux/Proton bundle (`PLAT-01`, `PLAT-02`, spoof diagnostics) | `IMPLEMENTED` | DXVK AMD-as-NVIDIA spoof diagnostics (`F5` overlay + log hint for `DXVK_CONFIG="dxgi.customVendorId=-1;dxgi.hideAmdGpu=False"`), `IDXGIAdapter3::QueryVideoMemoryInfo` hook (`[Linux] VramHeadroomMB`), and D3D12-to-D3D11 shared texture fallback (`ALLOW_SIMULTANEOUS_ACCESS | ALLOW_RENDER_TARGET`); unit-tested, live Proton validation pending `[VERIFIED]` | [src/gpu\_vendor.h](https://www.google.com/search?q=..%2Fsrc%2Fgpu_vendor.h), [src/dxgi\_observer.cpp](https://www.google.com/search?q=..%2Fsrc%2Fdxgi_observer.cpp), [src/d3d12\_bridge.cpp](https://www.google.com/search?q=..%2Fsrc%2Fd3d12_bridge.cpp), [src/config.h](https://www.google.com/search?q=..%2Fsrc%2Fconfig.h), [src/ui.cpp](https://www.google.com/search?q=..%2Fsrc%2Fui.cpp), [tests/gpu\_vendor\_test.cpp](https://www.google.com/search?q=..%2Ftests%2Fgpu_vendor_test.cpp), [tests/d3d11\_d3d12\_bridge\_test.cpp](https://www.google.com/search?q=..%2Ftests%2Fd3d11_d3d12_bridge_test.cpp) |
| `FG-01` D3D11/D3D12 bridge sync & presenter | `IMPLEMENTED` | Coalesces redundant `D3D11D3D12Bridge::waitAllGpuIdle()` calls across resize bursts and reuses the `D3D12ProxyPresenter` `WS_CHILD` HWND across FG toggles to avoid the ~175 ms DWM transient; unit-tested, live FG hardware validation pending `[VERIFIED]` | [src/d3d12\_bridge.cpp](https://www.google.com/search?q=..%2Fsrc%2Fd3d12_bridge.cpp), [src/d3d12\_bridge.h](https://www.google.com/search?q=..%2Fsrc%2Fd3d12_bridge.h), [src/fg\_integration.cpp](https://www.google.com/search?q=..%2Fsrc%2Ffg_integration.cpp), [src/fg\_integration.h](https://www.google.com/search?q=..%2Fsrc%2Ffg_integration.h), [tests/fg\_integration\_test.cpp](https://www.google.com/search?q=..%2Ftests%2Ffg_integration_test.cpp) |
| Optimized Stations (`edpe::station_opt`) | `IMPLEMENTED` | Lock-free exterior geometry culling via 8 Cobra hooks (`AdmissionStore`, `rigVeto`, `ProducerB[0..1]`, `PadReader[0..3]` for builds `337337/337574/337764`), D16 sun shadow skip (`OptimizedStationSunShadows`) in sealed hangars and sun-off Concourse, deferred sun lighting gate, and `ConcourseDiagState` diagnostics `[VERIFIED]` | [src/station\_opt.cpp](https://www.google.com/search?q=..%2Fsrc%2Fstation_opt.cpp), [src/station\_opt\_hooks.h](https://www.google.com/search?q=..%2Fsrc%2Fstation_opt_hooks.h), [src/station\_opt\_draw\_mask.h](https://www.google.com/search?q=..%2Fsrc%2Fstation_opt_draw_mask.h), [src/station\_opt\_core.h](https://www.google.com/search?q=..%2Fsrc%2Fstation_opt_core.h) |
| EDPE Waves 1-4 (CPU/GPU/VRAM/Bridge) | `IMPLEMENTED` | Cut EDPE internal overhead to ~0.34 ms CPU and ~0.30 ms GPU (excluding upscaler evaluation) at 1440p; `ContextShadowState` (`VS`+`DS`), disk `ShaderCache`, precompiled FXC DXBC `MotionPass`, zero-copy/scissor `UiBlurPass`, `D3D11_USAGE_DYNAMIC` buffers, TAA/DittoSR packing, shared `ID3D12Device`, and direct `MotionPass` UAV writes `[VERIFIED]` | [docs/v0.8.2-optimizations.md](https://www.google.com/search?q=v0.8.2-optimizations.md), [src/shader\_cache.cpp](https://www.google.com/search?q=..%2Fsrc%2Fshader_cache.cpp), [tools/compile\_motion\_shaders.py](https://www.google.com/search?q=..%2Ftools%2Fcompile_motion_shaders.py), [src/ui\_blur\_pass.cpp](https://www.google.com/search?q=..%2Fsrc%2Fui_blur_pass.cpp) |
| Wine/Proton hardening & sampler/CB pools | `IMPLEMENTED` | `CbMapBounce` (8-slot RAM bounce for WC BAR `Map(WRITE_DISCARD)`), lock-free `SamplerBiasManager` (1024 slots), `EDPE_NO_LDS=1`, `-O1` compilation under Wine, and `gpu_vendor.h` AMD spoof guard `[VERIFIED]` | [src/cb\_map\_bounce.h](https://www.google.com/search?q=..%2Fsrc%2Fcb_map_bounce.h), [src/sampler\_bias\_manager.cpp](https://www.google.com/search?q=..%2Fsrc%2Fsampler_bias_manager.cpp), [src/gpu\_vendor.h](https://www.google.com/search?q=..%2Fsrc%2Fgpu_vendor.h), [tests/check\_linux\_shaders.py](https://www.google.com/search?q=..%2Ftests%2Fcheck_linux_shaders.py) |
| Preserve Native UI, `BloomDither`, `FlareStab` | `IMPLEMENTED` | 3-layer native `UiLayer`, station flare stabilization (`flare_stab.h`), and TPDF IGN dithering (`tonemap_dither.h`, `VIS-01` base; full `HighPrecisionTonemapTarget` tracked in roadmap) `[VERIFIED]` | [src/ui\_layer.cpp](https://www.google.com/search?q=..%2Fsrc%2Fui_layer.cpp), [src/flare\_stab.h](https://www.google.com/search?q=..%2Fsrc%2Fflare_stab.h), [src/tonemap\_dither.h](https://www.google.com/search?q=..%2Fsrc%2Ftonemap_dither.h) |
| Phase 17 Low-Latency (`PRES-01`, `PRES-02`, `PLAT-03`) | `IMPLEMENTED` | `17.1-17.5` on `master`: `D3D11FlipModel` (`PRES-01`), `SetMaximumFrameLatency` (`PLAT-03`), `WaitableSwapChain`, `LatencyManager` (VRR Auto-Cap, `pacing_metrics.h`), standalone NVAPI Reflex D3D11, AMD Anti-Lag 2 DX11/DX12, Intel XeLL, and Streamline Reflex telemetry; live hardware validation pending `[VERIFIED]` | [src/frame\_limiter.cpp](https://www.google.com/search?q=..%2Fsrc%2Fframe_limiter.cpp), [src/d3d11\_flip\_model.h](https://www.google.com/search?q=..%2Fsrc%2Fd3d11_flip_model.h), [src/max\_frame\_latency.cpp](https://www.google.com/search?q=..%2Fsrc%2Fmax_frame_latency.cpp), [src/latency\_manager.cpp](https://www.google.com/search?q=..%2Fsrc%2Flatency_manager.cpp), [src/nvapi\_reflex\_backend.cpp](https://www.google.com/search?q=..%2Fsrc%2Fnvapi_reflex_backend.cpp), [src/amd\_antilag2\_backend.cpp](https://www.google.com/search?q=..%2Fsrc%2Famd_antilag2_backend.cpp), [src/intel\_xell\_backend.cpp](https://www.google.com/search?q=..%2Fsrc%2Fintel_xell_backend.cpp) |
| Phase 18 G-Buffer & DLSS-NR | `IN_PROGRESS` | `18.1` DXBC audit of `RTV0..3`, `18.2a` G-Buffer reactive/specular masking, `18.2b` Specular AA, `18.3` DLSS-NR; DLSS-RR rejected `[VERIFIED]` | [docs/phase-18-nvidia-dlss-rr-research.md](https://www.google.com/search?q=phase-18-nvidia-dlss-rr-research.md) |
| Phase 19 Mod Compat (`VIS-04`) | `IN_PROGRESS` | `[Proxy] ChainDxgiDll` shipped; `ChainD3D11Dll`, `EdhmCompatMode`, and `VIS-04` structural matcher specified `[VERIFIED]` | [src/dxgi\_proxy.cpp](https://www.google.com/search?q=..%2Fsrc%2Fdxgi_proxy.cpp), [docs/phase-19-mod-compatibility-research.md](https://www.google.com/search?q=phase-19-mod-compatibility-research.md) |
| Runtime `.pdata` RVA Resolver | `IN_PROGRESS` | 4-tier resolution of all 9 Cobra hooks (`Tier 0..3`) for hotfix resilience `[VERIFIED]` | [docs/runtime\_rva\_resolver\_design.md](https://www.google.com/search?q=runtime_rva_resolver_design.md) |

### 3.2 Legacy ID mapping

Maps every ID from the `2026-11-15` draft and [elite\_dangerous\_optimization\_roadmap.md](https://www.google.com/search?q=elite_dangerous_optimization_roadmap.md) to its current status.

| Legacy item / ID | Source | Current mapping | Status |
| :--- | :--- | :--- | :--- |
| Shader hash replacement and simplification | `2026-11-15` doc | `GPU-01`, `GPU-06`, `VIS-03` | `IMPLEMENTED` / `RESEARCH_GATE` |
| D3D11 state caching and redundant call filtering | `2026-11-15` doc | `GPU-02` (`PSSetSamplers` only) + Section 5 (`Clear*` rejected) | `IMPLEMENTED` / `REJECTED` |
| Resource and streaming optimization (`Create*` / `UpdateSubresource` / `Map`) | `2026-11-15` doc | `MEM-01` (`GPU-04`, `NO-GO`) + `MEM-02` | `NO-GO` / `RESEARCH_GATE` |
| Geometry and draw call reduction | `2026-11-15` doc | `station_opt`, `GPU-05`, `CULL-01`, `CULL-02` + Section 5 | `IMPLEMENTED` / `RESEARCH_GATE` |
| `PRES-01`, `PRES-02`, `PLAT-03` | Roadmap | Section 3.1 (Phase 17.1-17.5) | `IMPLEMENTED` |
| `PRES-03`, `VIS-03` | Roadmap | Section 2.2 (Tier 3) | `RESEARCH_GATE` |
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
| Scene A: Station Hangar / Concourse | Coriolis/Orbis station: sealed hangar plus Concourse by the panoramic window | Directional CSM (`Pass 06`), `Pass 25-29`, GPU-bound presentation queue, UI/HUD, skinned NPCs | `CORE-OPT-04`, `CORE-OPT-06`, `CULL-01`, `ENG-01`, `VIS-02`, Phase 17 |
| Scene B: Powered On-Foot Settlement | Powered Odyssey surface settlement at night or dusk with active spotlights and NPCs | Worst-case CPU draw calls (2,500-5,000+), Spot Shadows, SSAO (`Pass 14-16`), Deferred Lighting (`Pass 23-24`), Bloom (`Pass 36-45`) | `CORE-OPT-04`, `CORE-OPT-06`, `GPU-01`, `GPU-02`, `CPU-01`, `GPU-05`, `CULL-01` |
| Scene C: Asteroid Ring (RES) | Dense planetary ring with dust/fog and direct sunlight | Instanced geometry/LOD, `Pass 27` transparent overdraw, `MotionPass`, `ResidualFlow`, `FgDilate` | `CORE-OPT-01`, `CORE-OPT-05`, `CORE-OPT-07`, `GPU-06`, `CULL-02` |
| Scene D: Planetary Surface (Atmosphere) | Low flight and landing on a thin-atmosphere planet with dense scatter | Atmospheric raymarching, planetary scatter, far shadow cascade (`Pass 06` Cascade 2), viewmodel MV | `CORE-OPT-05`, `CORE-OPT-06`, `GPU-05`, `GPU-06`, `CULL-02` |
| Scene E: Supercruise and Orbital Glide | Supercruise jump, dark nebula, orbit lines, orbital glide, and settlement landing (15-30 min) | Asset streaming, `Create*`/staging/readback stalls, 8 GB VRAM pressure, orbit lines, 8-bit banding, `eval_reset` | `CORE-OPT-09`, `CORE-OPT-10`, `CORE-OPT-11`, `MEM-02`, `VIS-03`, `PRES-03` |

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
| Optimizing `EliteDangerous64.exe` AI, physics, networking, or P2P instancing | Out of rendering scope, unreachable from D3D11, and carries crash, desync, and ToS/anti-cheat risk. | `[VERIFIED: PLAN.md §1]` |