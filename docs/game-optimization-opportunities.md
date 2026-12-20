# Elite Dangerous: Odyssey optimization catalog for EDPE

- Audit date: 2026-12-19
- EDPE baseline: `v0.10.0` (`master` + `feat/optimizations`) `[VERIFIED: STATUS.md, feat/optimizations]`
- Target game: Elite Dangerous: Odyssey 2D Direct3D 11 renderer on Cobra Engine, 4.5.x branch (verified builds `337337`, `337574`, `337764`) `[VERIFIED: src/station_opt_hooks.h]`
- Target platforms: Windows 10/11 (native D3D11 and the D3D11/D3D12 bridge for FSR 4, XeSS 3, and Frame Generation) and Linux/Proton (DXVK, `vkd3d-shader`, `vkd3d-proton`) `[VERIFIED: STATUS.md, docs/linux-proton-and-renderdoc-research.md]`
- Related docs: [PLAN.md](../PLAN.md), [STATUS.md](../STATUS.md), [elite_dangerous_optimization_roadmap.md](elite_dangerous_optimization_roadmap.md), [v0.8.2-optimizations.md](v0.8.2-optimizations.md), [renderdoc-pipeline-analysis.md](renderdoc-pipeline-analysis.md), [runtime_rva_resolver_design.md](runtime_rva_resolver_design.md), [phase-17-low-latency-framework-research.md](phase-17-low-latency-framework-research.md), [phase-18-nvidia-dlss-rr-research.md](phase-18-nvidia-dlss-rr-research.md), [phase-19-mod-compatibility-research.md](phase-19-mod-compatibility-research.md)

## 1. Overview and evidence legend

This catalog tracks client-side rendering, CPU/GPU pipeline, memory, culling, and frame-presentation optimizations for Elite Dangerous: Odyssey in EDPE (`dxgi.dll` proxy). It replaces the initial `2026-11-15` brainstorm, maps every existing ID from [elite_dangerous_optimization_roadmap.md](elite_dangerous_optimization_roadmap.md), and records the results of a codebase and Cobra Engine pipeline audit.

### 1.1 Project boundaries and implementation layers

All proposals are restricted to client-side rendering and presentation. Nothing here touches gameplay logic, physics, network traffic, or anything that grants an unfair advantage or violates the game's ToS. Each item is assigned to an implementation layer:

| Layer | EDPE mechanism | Patch resilience | Required safeguards |
| :--- | :--- | :--- | :--- |
| `D3D11/DXGI` | COM vtable hooks on `ID3D11Device`, `ID3D11DeviceContext`, and `IDXGI*` from `dxgi.dll` (no `d3d11.dll` proxy, keeping compatibility with EDHM/3Dmigoto) `[VERIFIED: src/d3d11_proxy.cpp, src/dxgi_proxy.cpp]` | Highest | Fail open on API or format mismatch; bypass deferred contexts; validate with D3D11 Debug Layer |
| `DXBC` | Structural shader bytecode analysis and replacement via `src/dxbc_fanout.h`, disk cache in `src/shader_cache.cpp`, and hash remapping via `tools/remap_dxbc_hashes.py` `[VERIFIED: src/dxbc_fanout.h, tools/remap_dxbc_hashes.py]` | Medium (breaks if `.arc` shaders recompile) | Verify input/CB signatures; fall back to vanilla shader on mismatch; pass `python3 tests/check_linux_shaders.py` (`-O1`, `EDPE_NO_LDS=1`) |
| `Cobra` | Native inline hooks in `EliteDangerous64.exe` (as in `src/cobra_camera_inject.h` and `src/station_opt_hooks.cpp`) `[VERIFIED: src/cobra_camera_inject.h, src/station_opt_hooks.cpp]` | Low without resolver; high for hotfixes once `edpe::rva_resolver` lands `[VERIFIED: docs/runtime_rva_resolver_design.md]` | Gate-first checks, prologue and witness verification (`uniqueness == 1`), `SehFaultGuard`, Ghidra check via [tools/findedpeoffsets.java](../tools/findedpeoffsets.java) |

### 1.2 Evidence legend (Zero Hallucination Gate)

- `[VERIFIED: <artifact/path>]`: confirmed directly by EDPE source code, unit tests, a RenderDoc capture (`menu.rdc`, `gameplay.rdc`, `edo(issue11).rdc`, `EDO1.rdc`, `EDO2.rdc`, `shipMotions-frame48383.rdc`), or a profiling log in the repository.
- `[INFERRED: <rationale>]`: derived from D3D11, DXGI, DXVK, or `vkd3d-proton` API behavior, or from verified Cobra Engine pipeline structure.
- `[HYPOTHESIS: needs profiling]`: an unverified hypothesis that requires a live capture (PIX, RenderDoc, ETW/WPA, PresentMon, `DXVK_HUD`, or Ghidra) before design or implementation.

### 1.3 Status legend

- `IMPLEMENTED`: shipped and verified on `master`.
- `IN_PROGRESS`: design doc or phase spec is approved and sits on the active roadmap (`Phase 18-19` or `Runtime .pdata RVA Resolver`; `Phase 17` is implemented on `master` with live hardware validation pending).
- `EXTENSIBLE`: a base implementation is already on `master`, with a verified path to expand it.
- `CANDIDATE`: prioritized open item with a defined mechanism, fail-open contract, and verification protocol (`Tier 1` or `Tier 2`).
- `RESEARCH_GATE`: promising item that needs profiling or reverse engineering before a `GO / NO-GO` decision (`Tier 3`).
- `REJECTED`: ruled out due to poor ROI, regression risk, pipeline breakage, or out-of-scope behavior.

## 2. Master priority matrix

This table lists open items (`CANDIDATE` and `RESEARCH_GATE`). Already-implemented and active-phase items (`GPU-01`, `GPU-02`, `CPU-01`, `PLAT-04`, `FG-01`, `VIS-02`, `PRES-01`, `PRES-02`, `PLAT-03`, `VIS-01`, `VIS-04`, `station_opt`, Waves 1-4) are tracked in Section 3.

| ID | Title | Domain | Bottleneck | Layer | Expected impact | Complexity | Risk | Win / Proton | Evidence | Status |
| :--- | :--- | :--- | :--- | :--- | :--- | :--- | :--- | :--- | :--- | :--- |
| `GPU-03` | Temporal amortization of `Pass 28-29` (Env Probe / cubemap) and `Pass 25-26` (Radar) | Culling / GPU | `0.04–0.08 ms` in concourse; `0.04–0.14 ms` steady in flight & daytime planetary port (`PID 16732`, zero 1 Hz spikes) | `D3D11` | Negligible (`< 0.15 ms`, gate `>= 0.50 ms` / `>= 2.0 ms` spike not met) `[VERIFIED]` | Medium | Medium | Win + Proton | `[VERIFIED: PID 16732 edpe.log]` | `NO-GO` (verified 2026-12-19) |
| `GPU-05` | Dynamic amortization of the far shadow cascade (`Pass 06` Cascade 2) | GPU Shadows / CPU | `C2 = 196.7–213.0` draws/f (`38.6%` med.), `0.31–0.47 ms` (`53.6%` med. of `DirShd`) in `3072x1024` atlas (`PID 3308`, 43/43 windows) | `D3D11` | `-0.21` to `-0.30 ms` GPU & ~75% C2 draw reduction when stationary; `0 ms` copy overhead in flight `[VERIFIED]` | Med-High | Medium | Win + Proton | `[VERIFIED: PID 3308 / PID 4504 / PID 15640 edpe.log]` | `IMPLEMENTED` (`GO`, live-verified 2026-12-20; opt-in) |
| `MEM-01` | Audit and mitigation of `Create*` / `Map(READ)` / `UpdateSubresource*` hitches (`GPU-04` + streaming) | Memory / Stutters | Cobra blocking `Map(READ)` (`71.9%`, up to `18.80 ms` on `24 B` staging + `1.7–1.8 MB` `originReanchor` terrain readbacks) & sync `CreateTex2D` (`25.8%`); `GPU-04` `UpdateSubresource` only `3.00/f` (`~0.0025 ms/f`, `0` spikes) | `D3D11` | Negligible for safe D3D11-proxy mitigations (`GPU-04` 16.7× below gate; faking `Map(READ)` forbidden by roadmap §5) `[VERIFIED]` | Med-High | Medium | Win + Proton | `[VERIFIED: PID 17844 edpe.log, src/stutter_probe.h]` (34,331 frames / 114 windows, `edpe=1` spikes `0`) | `NO-GO` (Phase 2 verified 2026-12-20; Phase 1 `DEV=1` probe retained) |
| `GPU-06` | Targeted DXBC patching for asteroid ring volumetrics, transparent overdraw (`Pass 27`), and cockpit glass | GPU Shading | Ring dust raymarching, pixel overdraw (glass, particles), and atmosphere raymarching | `DXBC` | `-1.54 ms` (`-72%`) at 1440p Native DLAA / `-0.80 ms` (`-73%`) at 720p in asteroid rings `[VERIFIED]` | High | Med-High | Win + Proton | `[VERIFIED]` (Ring Volumetrics GO; Sprites NO-GO; Cockpit Glass marginal) | `IMPLEMENTED` (Phase 2 Ring Volumetrics + Glass) |
| `CULL-01` | Extending `edpe::station_opt` to Station Concourse, Odyssey settlement interiors, and planetary bases | Scene Culling | Exterior geometry and lights rendered behind interior walls | `Cobra` | Very high in Concourse and settlement interiors `[HYPOTHESIS]` | High | High | Win + Proton | `[VERIFIED]` (`station_opt`) / `[HYPOTHESIS]` (portals/zones) | `RESEARCH_GATE` (Tier 3) |
| `CULL-02` | Instancing and LOD pipeline audit for asteroid rings and planetary scatter | Scene Culling / GPU | High draw/shadow cost for small scatter and ring LOD popping | `D3D11` / `Cobra` | Medium in RES rings and on planetary surfaces `[HYPOTHESIS]` | High | High | Win + Proton | `[HYPOTHESIS]` | `RESEARCH_GATE` (Tier 3) |
| `ENG-01` | Live runtime render-scale switching without restart (bypassing `0.5f` clamp) and DRS on `rva_resolver` | Engine / Upscaling | `<SSAAMultiplier>` requires restart; no dynamic resolution scaling | `Cobra` + `D3D11` | Very high (UX and holding target FPS in settlements) `[INFERRED]` | High | High | Win + Proton | `[INFERRED]` (`dxgi_proxy.cpp`, `runtime_rva_resolver_design.md`) | `RESEARCH_GATE` (Tier 3) |
| `MEM-02` | Full 8 GB VRAM budget audit (Upscaler + FG + `UiLayer`) and intermediate buffer pooling/aliasing | Memory / VRAM | PCIe/WDDM/DXVK thrashing on 8 GB GPUs under Ultra + SR + FG | `D3D11/12` | Med-High on 8 GB GPUs (prevents FPS collapse) `[INFERRED]` | Medium | Low-Med | Win + Proton | `[INFERRED]` (`v0.8.2-optimizations.md`) / `[HYPOTHESIS]` (full census) | `RESEARCH_GATE` (Tier 3) |
| `VIS-03` | Orbit-line shader fix (AMD RDNA2/3 + analytic AA) | GPU Shading / Quality | Broken or clipped orbit lines on AMD RDNA2/3, 1 px aliasing | `DXBC` | Medium (visual correctness in supercruise) `[INFERRED]` | Medium | Low-Med | Win + Proton | `[HYPOTHESIS]` (needs `gameplay_supercruise.rdc`) | `RESEARCH_GATE` (Tier 3) |
| `PRES-03` | Optional 10-bit SDR (`R10G10B10A2_UNORM`) swapchain on top of `PRES-01` | Presentation | 8-bit quantization on 10-bit SDR displays even with dithering | `DXGI` + `D3D11` | Low-Med (cleaner space and nebula gradients) `[INFERRED]` | Medium | Medium | Win-Only | `[INFERRED]` / `[HYPOTHESIS]` (`Tex#6879` + 2-bit alpha) | `RESEARCH_GATE` (Tier 3) |

## 3. Implemented and active baseline

### 3.1 Legacy ID mapping

This table preserves backward compatibility with the `2026-11-15` version of `docs/game-optimization-opportunities.md` and every cross-reference in [PLAN.md](../PLAN.md), [STATUS.md](../STATUS.md), [elite_dangerous_optimization_roadmap.md](elite_dangerous_optimization_roadmap.md), and the Phase 17-19 research docs.

| Legacy item / ID | Source | Current ID / section | Status | Repository verification |
| :--- | :--- | :--- | :--- | :--- |
| Shader hash replacement and simplification | `game-optimization-opportunities.md` (2026-11-15) | `GPU-01`, `GPU-06`, `VIS-03` | `CANDIDATE` / `RESEARCH_GATE` | Core infrastructure is in place: [src/dxbc_fanout.h](../src/dxbc_fanout.h), [tools/remap_dxbc_hashes.py](../tools/remap_dxbc_hashes.py), [src/flare_stab.h](../src/flare_stab.h) (`IMPLEMENTED`), [src/tonemap_dither.h](../src/tonemap_dither.h) (`IMPLEMENTED`) `[VERIFIED]` |
| D3D11 state caching and redundant call filtering | `game-optimization-opportunities.md` (2026-11-15) | `GPU-02` (state filter) + Section 8 (`Clear*` rejected) | `EXTENSIBLE` / `CANDIDATE` | `ContextShadowState` for `VSSetShader` and `OMSetDepthStencilState` shipped in Wave 4A ([src/context_state_shadow.h](../src/context_state_shadow.h)); `Clear*` filtering was rejected (Section 8) `[VERIFIED]` |
| Resource and streaming optimization (`CreateTexture2D` / `UpdateSubresource` / `Map`) | `game-optimization-opportunities.md` (2026-11-15) | `MEM-01` (includes `GPU-04`), `MEM-02` | `CANDIDATE` / `RESEARCH_GATE` | EDPE's own stalls were fixed in Waves 1-2 ([docs/v0.8.2-optimizations.md](v0.8.2-optimizations.md), [src/cb_map_bounce.h](../src/cb_map_bounce.h)); Cobra's resource audit stays open under `MEM-01` `[VERIFIED]` |
| Geometry and draw call reduction (experimental) | `game-optimization-opportunities.md` (2026-11-15) | `station_opt` (Section 3.2) + `CULL-01`, `CULL-02`, `GPU-05` + Section 8 | `IMPLEMENTED` (hangars) / `RESEARCH_GATE` (other) | Implemented at the Cobra admission layer for hangars ([src/station_opt.cpp](../src/station_opt.cpp)); heuristic culling at `DrawIndexed` was rejected (Section 8) `[VERIFIED]` |
| `PRES-01` | `elite_dangerous_optimization_roadmap.md` | Section 3.2 (Phase 17.1) | `IMPLEMENTED` | Implemented and unit-tested on `master` in [src/d3d11_flip_model.h](../src/d3d11_flip_model.h) and [src/dxgi_observer.cpp](../src/dxgi_observer.cpp) (`[Latency] D3D11FlipModel=1`, `FlipBufferCount=2`); live Windows PresentMon validation pending `[VERIFIED]` |
| `PRES-02` | `elite_dangerous_optimization_roadmap.md` | Section 3.2 (Phase 17.3-17.5) | `IMPLEMENTED` | Implemented and unit-tested on `master` in [src/latency_manager.cpp](../src/latency_manager.cpp), [src/nvapi_reflex_backend.cpp](../src/nvapi_reflex_backend.cpp), [src/amd_antilag2_backend.cpp](../src/amd_antilag2_backend.cpp), [src/amd_antilag2_dx12_backend.cpp](../src/amd_antilag2_dx12_backend.cpp), [src/intel_xell_backend.cpp](../src/intel_xell_backend.cpp), and [src/sl_reflex_telemetry.h](../src/sl_reflex_telemetry.h); live hardware validation pending `[VERIFIED]` |
| `PRES-03` | `elite_dangerous_optimization_roadmap.md` | `PRES-03` (Tier 3) | `RESEARCH_GATE` | `PRES-01` prerequisite is now met on `master`; requires `Tex#6879` and 2-bit destination alpha audit in RenderDoc `[VERIFIED: src/d3d11_flip_model.h, docs/elite_dangerous_optimization_roadmap.md]` |
| `VIS-01` | `elite_dangerous_optimization_roadmap.md` | Section 3.2 (`BloomDither`) | `IMPLEMENTED` / `EXTENSIBLE` | TPDF IGN dithering for FP16-to-8-bit bloom resolve is implemented in [src/tonemap_dither.h](../src/tonemap_dither.h) (`[Upscaler] BloomDither=1`). The full cross-platform post-tonemap path (`HighPrecisionTonemapTarget=0|1` on `R16G16B16A16_FLOAT` plus `OutputDither=1`, independent of Windows-only `PRES-03`) is tracked in [docs/elite_dangerous_optimization_roadmap.md](elite_dangerous_optimization_roadmap.md) `[VERIFIED: STATUS.md, src/tonemap_dither.h]` |
| `VIS-02` | `elite_dangerous_optimization_roadmap.md` | Section 3.2 / Section 4 (`VIS-02`) | `IMPLEMENTED` | Live-verified on Windows 11 and Linux/Proton DXVK (`[Quality] ShadowAtlasPrecision=0|1|2`, default `2` `R32`/`D32F`): Stage 1 capture gate confirmed `GO` (`PID 16592`), Windows 11 `R32` run (`PID 9528`, 21,552 frames) and Linux/Proton RADV runs (`PID 1044` RX 9070 XT 126,320 frames; `PID 596`/`628` BC-250 ~198k frames) promoted `3072x3072` & `3072x1024` sun shadow atlases (`fmt 53→39`, DSV `fmt 40`) with `DepthBias=0`, `0` `VIS-02 ERROR` / copy mismatches, and `station_opt` `faults=0` `[VERIFIED: Windows & Linux/Proton edpe.log]` |
| `VIS-03` | `elite_dangerous_optimization_roadmap.md` | `VIS-03` (Tier 3) | `RESEARCH_GATE` | Waiting on `gameplay_supercruise.rdc` `[VERIFIED: docs/elite_dangerous_optimization_roadmap.md]` |
| `VIS-04` | `elite_dangerous_optimization_roadmap.md` | Section 3.2 (Phase 19.2-19.3) | `IN_PROGRESS` | Specified in [docs/phase-19-mod-compatibility-research.md](phase-19-mod-compatibility-research.md) and [PLAN.md](../PLAN.md) §4 `[VERIFIED]` |
| `GPU-01` | `elite_dangerous_optimization_roadmap.md` | Section 3.2 / Section 4 (`GPU-01`) | `IMPLEMENTED` | Live-verified on `feat/optimizations` (`src/shader_opt.h`, `src/shader_opt.cpp`, `src/shader_dump_targets.h`): 4 verified `GO` shader optimizations (`FastVolumetricSpots`, `FastClusteredIbl`, `FastSsao`, `DeferredLightCulling`) saving `-1.01 ms` on `DefLight+SSAO` with zero visual artifacts; `FastBloom`, `FastShadowFilter`, `SpotShadowAtlasScale`, `ShadowedSpot`, `ShadowedRect`, `OthCS` ruled `NO-GO` `[VERIFIED: PID 10996 edpe.log]` |
| `GPU-02` | `elite_dangerous_optimization_roadmap.md` | Section 3.2 / Section 4 (`GPU-02`) | `IMPLEMENTED` | Live-verified on `feat/optimizations` (`[Optimizations] StateFilter=1`, `src/context_state_shadow.h`): filters `92.7%–94.7%` redundant `PSSetSamplers` binds (~1,170–1,380 calls/frame, RTSS-compatible); `PS`/`RS`/`BS` confirmed `0.0%` redundant (`NO-GO`) `[VERIFIED: edpe.log]` |
| `GPU-03` | `elite_dangerous_optimization_roadmap.md` | `GPU-03` (Tier 2) | `NO-GO` | Ruled `NO-GO` (verified 2026-12-19): live `EnvRad` measured `0.04–0.08 ms` in concourse and `0.04–0.14 ms` steady in flight and daytime planetary port Currie's Inheritance (`PID 16732`) with zero 1 Hz spikes `[VERIFIED: PID 16732 edpe.log]` |
| `GPU-04` | `elite_dangerous_optimization_roadmap.md` | `MEM-01` (Tier 2) | `NO-GO` | Ruled `NO-GO` (verified 2026-12-20, `PID 17844`): only 2 `USAGE_DEFAULT` CB buckets (`sz=16 B` `0.99/f` + `sz=96 B` `1.96/f` = max `3.00/f`, `~0.0025 ms/f`, `0` spikes — 16.7× below `>= 50/f` gate) `[VERIFIED: PID 17844 edpe.log]` |
| `PLAT-01` | `elite_dangerous_optimization_roadmap.md` | Section 3.2 / Section 4 (`PLAT-04`) | `IMPLEMENTED` | Implemented on `feat/optimizations` (`[Linux] VramHeadroomMB` via `IDXGIAdapter3::QueryVideoMemoryInfo` hook in `src/dxgi_observer.cpp`); live Proton validation pending `[VERIFIED]` |
| `PLAT-02` | `elite_dangerous_optimization_roadmap.md` | Section 3.2 / Section 4 (`PLAT-04`) | `IMPLEMENTED` | Implemented on `feat/optimizations` (D3D12→D3D11 shared texture fallback with `ALLOW_SIMULTANEOUS_ACCESS | ALLOW_RENDER_TARGET` in `src/d3d12_bridge.cpp`, unit-tested in `tests/d3d11_d3d12_bridge_test.cpp`); live Proton validation pending `[VERIFIED]` |
| `PLAT-03` | `elite_dangerous_optimization_roadmap.md` | Section 3.2 (Phase 17.1) | `IMPLEMENTED` | Implemented and unit-tested on `master` in [src/max_frame_latency.cpp](../src/max_frame_latency.cpp) and [src/dxgi_observer.cpp](../src/dxgi_observer.cpp) (`[Latency] MaxFrameLatency=0..3`, with Wine/RenderDoc bypass); live Windows validation pending `[VERIFIED]` |

### 3.2 Implemented and active EDPE baseline

| Subsystem | Status | Summary and verified effect | Repository files |
| :--- | :--- | :--- | :--- |
| `GPU-01` Concourse & Deferred Lighting Shader Optimizations | `IMPLEMENTED` | 4 live-toggleable, empirically verified `GO` D3D11 SM 5.0 shader replacements (`FastVolumetricSpots` 8→4 steps `-0.44 ms` / `-41.9%`, `FastClusteredIbl` 4-corner tetrahedral SH `-0.34 ms` / `-20.6%`, `FastSsao` 24→12 taps `-0.15 ms` / `-26.3%`, `DeferredLightCulling` lossless TubeLight horizon cull `-0.11 ms` / `-6.6%`) saving `-1.01 ms` combined on `DefLight+SSAO` with zero visual artifacts; includes unclipped `DEV=1` `GPU-01` hardware timestamp profiler (`kMaxSpans=1024`, `kTopShaderCount=12`) and universal `[Overlay] DumpShaders` DXBC/ASM dumper `[VERIFIED: PID 10996 edpe.log]` | `src/shader_opt.h`, `src/shader_opt.cpp`, `src/shader_dump_targets.h`, `src/d3d11_proxy.cpp`, `src/context_census.cpp`, `tests/shader_opt_test.cpp`, `tests/shader_dump_targets_test.cpp` |
| `GPU-02` Redundant `PSSetSamplers` Bind Filtering | `IMPLEMENTED` | Extends `ContextShadowState` with `[Optimizations] StateFilter=1` post-remap `PSSetSamplers` deduplication (RTSS-compatible, auto-disabled only on chained `dxgi.dll` proxies). Filters `92.7%–94.7%` redundant binds (~1,170–1,380 calls/frame in concourse); `PSSetShader`/`RSSetState`/`OMSetBlendState` measured `0.0%` redundant (`NO-GO`) `[VERIFIED: edpe.log]` | `src/context_state_shadow.h`, `src/context_census.cpp`, `src/d3d11_proxy.cpp`, `src/config.h` |
| `CPU-01` EDPE Hook Hot-Path Optimization (`Unmap5376` & `WeaponMotionTracker`) | `IMPLEMENTED` | Fixes `Unmap5376` per-frame `memoSameProj` under active Cobra jitter, adds late-pass `lateHit` memoization, tracks `PS`/`BS`/`bsSampleMask` in `ContextShadowState` with ABA-safe `bsCacheEpoch_` gating, and adds a lock-free `hasTrackedShips_` fast path in `WeaponMotionTracker`. Live-verified in concourse (`PID 6012` vs `PID 10996`): `u5376` `0.336–0.342 ms` → `0.104–0.111 ms` (`-0.232 ms`, `-68.4%` / `-70.4%` per call), `CPU map` `0.403–0.410 ms` → `0.182–0.198 ms` (`-0.218 ms`, `-53.6%`), `wmCap` `~-4%` per call, 0 faults/rollbacks `[VERIFIED: PID 6012 edpe.log]` | [src/context_census.cpp](../src/context_census.cpp), [src/context_state_shadow.h](../src/context_state_shadow.h), [src/weapon_motion.h](../src/weapon_motion.h), [src/weapon_motion.cpp](../src/weapon_motion.cpp), [tests/context_state_shadow_test.cpp](../tests/context_state_shadow_test.cpp) |
| `PLAT-04` Linux/Proton Hardening (`PLAT-01`, `PLAT-02`, Spoof Diagnostics) | `IMPLEMENTED` | DXVK AMD-as-NVIDIA spoof diagnostics (`src/gpu_vendor.h`, F5/log hint), `IDXGIAdapter3::QueryVideoMemoryInfo` VRAM headroom reporting (`[Linux] VramHeadroomMB`, `src/dxgi_observer.cpp`), and D3D12→D3D11 shared texture fallback (`ALLOW_SIMULTANEOUS_ACCESS \| ALLOW_RENDER_TARGET`, `src/d3d12_bridge.cpp`); unit-tested (`gpu_vendor_test`, `d3d11_d3d12_bridge_test`), live Proton validation pending `[VERIFIED]` | `src/gpu_vendor.h`, `src/dxgi_observer.cpp`, `src/d3d12_bridge.cpp`, `src/config.h`, `src/ui.cpp`, `tests/gpu_vendor_test.cpp`, `tests/d3d11_d3d12_bridge_test.cpp` |
| `FG-01` D3D11/D3D12 Bridge Sync & Presenter Optimization | `IMPLEMENTED` | Coalesces redundant `D3D11D3D12Bridge::waitAllGpuIdle()` calls across resize bursts and reuses the `D3D12ProxyPresenter` `WS_CHILD` HWND across FG toggles to cut the ~175 ms DWM transient; unit-tested (`d3d11_d3d12_bridge_test`, `fg_integration_test`), live FG hardware validation pending `[VERIFIED]` | `src/d3d12_bridge.cpp`, `src/d3d12_bridge.h`, `src/fg_integration.cpp`, `src/fg_integration.h`, `tests/d3d11_d3d12_bridge_test.cpp`, `tests/fg_integration_test.cpp` |
| `VIS-02` Pass 06 Directional Shadow Atlas Precision Upgrade | `IMPLEMENTED` | Default-on `[Quality] ShadowAtlasPrecision=2` (`0` Off / `1` `R24G8` with `DepthBias * 256` companion RS / `2` `R32` default without RS swap when `DepthBias == 0`) with ABA-safe `SetPrivateDataInterface` registry, `GPU-02` RS invalidation, fail-open `CopyResource`/`CopySubresourceRegion` guard, and `station_opt` compatibility. Live-verified on Windows 11 (`PID 9528`, 21,552 frames) and Linux/Proton DXVK (`PID 1044` RX 9070 XT 126,320 frames; `PID 596`/`628` BC-250 ~198k frames): `3072x3072` & `3072x1024` promoted (`fmt 53→39`, DSV `fmt 40`), `DirShd=0.00–0.06 ms`, `0` errors/mismatches, `station_opt` `faults=0` `[VERIFIED: Windows & Linux/Proton edpe.log]` | `src/shadow_atlas_upgrade.h`, `src/shadow_atlas_probe.h`, `src/d3d11_proxy.cpp`, `src/context_census.cpp`, `src/station_opt_draw_mask.h`, `src/config.h`, `src/ui.cpp`, `tests/shadow_atlas_upgrade_test.cpp`, `tests/shadow_atlas_probe_test.cpp` |
| Optimized Stations (`edpe::station_opt`) | `IMPLEMENTED` / `EXTENSIBLE` | Lock-free exterior geometry culling via 8 Cobra hooks (`AdmissionStore`, `rigVeto`, `ProducerB[0..1]`, `PadReader[0..3]` for builds `337337/337574/337764`), D16 sun shadow skip (`OptimizedStationSunShadows`) in sealed hangars and on-foot in sun-off Station Concourse, deferred sun lighting gate, and read-only `ConcourseDiagState` / `ConcoursePrefixCensus` diagnostics `[VERIFIED]` | [src/station_opt.cpp](../src/station_opt.cpp), [src/station_opt_hooks.h](../src/station_opt_hooks.h), [src/station_opt_draw_mask.h](../src/station_opt_draw_mask.h), [src/station_opt_core.h](../src/station_opt_core.h) |
| EDPE Waves 1-4 (CPU/GPU/VRAM/Bridge) | `IMPLEMENTED` | Cut EDPE internal overhead to ~0.34 ms CPU and ~0.30 ms GPU (excluding upscaler evaluation) at 1440p; `ContextShadowState` (`VS`+`DS`), disk `ShaderCache`, precompiled FXC DXBC `MotionPass`, zero-copy/scissor `UiBlurPass`, `D3D11_USAGE_DYNAMIC` buffers, TAA/DittoSR packing, shared `ID3D12Device`, and direct `MotionPass` writes into shared UAVs `[VERIFIED]` | [docs/v0.8.2-optimizations.md](v0.8.2-optimizations.md), [src/context_state_shadow.h](../src/context_state_shadow.h), [src/shader_cache.cpp](../src/shader_cache.cpp), [tools/compile_motion_shaders.py](../tools/compile_motion_shaders.py), [src/ui_blur_pass.cpp](../src/ui_blur_pass.cpp), [src/d3d12_bridge.cpp](../src/d3d12_bridge.cpp) |
| Wine/Proton hardening and sampler/CB pool | `IMPLEMENTED` | `CbMapBounce` (8-slot RAM bounce for WC BAR `Map(WRITE_DISCARD)`), lock-free `SamplerBiasManager` (1024 slots), `EDPE_NO_LDS=1`, `-O1` compilation under Wine, and `gpu_vendor.h` AMD spoof guard `[VERIFIED]` | [src/cb_map_bounce.h](../src/cb_map_bounce.h), [src/sampler_bias_manager.cpp](../src/sampler_bias_manager.cpp), [src/gpu_vendor.h](../src/gpu_vendor.h), [tests/check_linux_shaders.py](../tests/check_linux_shaders.py) |
| Preserve Native UI, BloomDither, and FlareStab | `IMPLEMENTED` | 3-layer native `UiLayer`, linear `UiCompositePass`, station flare stabilization (`flare_stab.h`), and TPDF IGN dithering (`tonemap_dither.h`) `[VERIFIED]` | [src/ui_layer.cpp](../src/ui_layer.cpp), [src/ui_composite_pass.cpp](../src/ui_composite_pass.cpp), [src/flare_stab.h](../src/flare_stab.h), [src/tonemap_dither.h](../src/tonemap_dither.h) |
| Phase 17 Low-Latency (`PRES-01`, `PRES-02`, `PLAT-03`) | `IMPLEMENTED` | `17.1-17.5` implemented and unit-tested on `master`: `D3D11FlipModel` (`PRES-01`), `SetMaximumFrameLatency` (`PLAT-03`), `WaitableSwapChain`, `LatencyManager` (VRR Auto-Cap, stand-down, `pacing_metrics.h`), standalone NVAPI Reflex D3D11, AMD Anti-Lag 2 DX11/DX12, Intel XeLL, and Streamline Reflex telemetry (`sl_reflex_telemetry.h`); live hardware validation pending `[VERIFIED]` | [src/frame_limiter.cpp](../src/frame_limiter.cpp), [src/d3d11_flip_model.h](../src/d3d11_flip_model.h), [src/max_frame_latency.cpp](../src/max_frame_latency.cpp), [src/latency_manager.cpp](../src/latency_manager.cpp), [src/nvapi_reflex_backend.cpp](../src/nvapi_reflex_backend.cpp), [src/amd_antilag2_backend.cpp](../src/amd_antilag2_backend.cpp), [src/amd_antilag2_dx12_backend.cpp](../src/amd_antilag2_dx12_backend.cpp), [src/intel_xell_backend.cpp](../src/intel_xell_backend.cpp), [src/sl_reflex_telemetry.h](../src/sl_reflex_telemetry.h) |
| Phase 18 G-Buffer and DLSS-NR | `IN_PROGRESS` | `18.1` DXBC audit of `RTV0..3`, `18.2a` G-Buffer reactive/specular masking, `18.2b` Specular AA, `18.3` DLSS-NR; DLSS-RR rejected `[VERIFIED]` | [docs/phase-18-nvidia-dlss-rr-research.md](phase-18-nvidia-dlss-rr-research.md) |
| Phase 19 Mod Compat (`VIS-04`) | `IN_PROGRESS` | `[Proxy] ChainDxgiDll` is implemented; `ChainD3D11Dll`, `EdhmCompatMode`, and the `VIS-04` structural matcher are specified `[VERIFIED]` | [src/dxgi_proxy.cpp](../src/dxgi_proxy.cpp), [docs/phase-19-mod-compatibility-research.md](phase-19-mod-compatibility-research.md) |
| Runtime `.pdata` RVA Resolver | `IN_PROGRESS` | 4-tier resolution of all 9 Cobra hooks (`Tier 0..3`) so EDPE survives minor game hotfixes without manual offset updates `[VERIFIED]` | [docs/runtime_rva_resolver_design.md](runtime_rva_resolver_design.md) |

## 4. Tier 1: high ROI, lower risk

### `GPU-02`: Extended redundant D3D11 state-object bind filtering (`ContextShadowState`)

- Domain: CPU and D3D11 API / state overhead | Layer: `D3D11` | Status: `IMPLEMENTED` (`PSSetSamplers` `GO` at `92.7%–94.7%`; `PS`/`RS`/`BS` `NO-GO` at `0.0%`)
- Evidence: `[VERIFIED: docs/renderdoc-pipeline-analysis.md, src/context_state_shadow.h]` (9,412 API calls/frame in `gameplay.rdc`; base `ContextShadowState` for `VS` and `DS` already runs) / `[HYPOTHESIS: needs profiling]` (duplicate rate for `PS`, `RS`, `BS`, and `PSSetSamplers`)
- Bottleneck: In CPU-bound scenes (Odyssey settlements, stations) and especially on Linux/Proton where DXVK translates D3D11 state changes into Vulkan pipeline and descriptor state, repeated identical calls to `PSSetShader`, `RSSetState`, `OMSetBlendState`, and `PSSetSamplers` burn CPU time in driver validation `[INFERRED: D3D11/DXVK state-validation model]`.
- Mechanism:
  1. Profiling gate: add `DEV=1` counters in `src/context_census.cpp` to record `skipped / total` per slot across 300 frames in Scene B (settlement).
  2. Selective filtering: for any slot with `>= 15%` duplicates, extend [src/context_state_shadow.h](../src/context_state_shadow.h):
     - `OMSetBlendState`: key on `(pBlendState, BlendFactor[4]` normalized with `nullptr -> {1,1,1,1}`, `SampleMask)`.
     - `PSSetShader` and `VSSetShader`: bypass and invalidate whenever `NumClassInstances > 0`.
     - `PSSetSamplers`: run after `SamplerBiasManager` (comparing already-remapped pointers across slots `0..15`) so `MipLODBias` updates are never skipped.
     - `RSSetState`: run after any RS substitution from `VIS-02`, with mandatory invalidation on Pass 06 entry and exit.
     - ABA safety without `ComPtr` cycles: use non-owning pointers plus per-type `std::atomic<uint64_t>` epochs (`fetch_add(release)` in the existing `CreateVertexShader`, `CreatePixelShader`, and `CreateSamplerState` hooks and new `CreateRasterizerState` and `CreateBlendState` hooks in [src/d3d11_proxy.cpp](../src/d3d11_proxy.cpp)), with full invalidation on `ClearState`, `ExecuteCommandList(!Restore)`, `SwapDeviceContextState`, `Present`/`Present1`, and after every internal EDPE pass.
- EDPE pipeline compatibility: Compatible with DLSS, FSR, XeSS, DittoSR, TAAv2, `MotionPass`, Frame Generation (D3D11/D3D12 bridge), and `Preserve Native UI`, provided state invalidates after internal EDPE passes.
- Platform compatibility: Windows (D3D11) and Linux/Proton (DXVK, where relative gains should be highest). Deferred contexts (`D3D11_DEVICE_CONTEXT_DEFERRED`) are bypassed completely.
- Fail-open strategy: Opt-in (`[Optimizations] StateFilter=0` default). Safe with RTSS (overlay renders on Present, outside Cobra's draw loop); auto-disables when a chained `dxgi.dll` proxy (`ChainDxgiDll`) is loaded. Verified live at `92.7%–94.7%` filtered `PSSetSamplers` binds (~1,170–1,380 calls/frame) with zero visual regressions.
- Verification protocol:
  - Scene: Scene B (powered Odyssey settlement, on-foot) and Scene A (hangar/concourse).
  - Tools: `EDPE PROFILE_SUB` ([src/context_census.cpp](../src/context_census.cpp)), `ProfileZone` ([src/profiler.h](../src/profiler.h)), RenderDoc (FG Off, bit-identical frame check), `DXVK_HUD=fps,frametimes,drawcalls`, ETW/WPA.
  - Metrics: percent of filtered state calls, CPU render-thread time (ms), 1% low.
  - `GO / NO-GO`: `GO` if duplicate rate is `>= 15%` on at least one hot slot, CPU savings are `>= 0.15 ms` (Windows or DXVK), D3D11 Debug Layer reports 0 errors, and RenderDoc shows 0 visual diffs. Otherwise `NO-GO`.

### `CPU-01`: EDPE hook hot-path optimization in CPU-bound settlements

- Domain: CPU and D3D11 API / state overhead | Layer: `D3D11` | Status: `IMPLEMENTED` (live-verified `GO`: `-0.218 ms` / `-53.6%` on `CPU map`, `-0.232 ms` / `-68.4%` on `u5376`)
- Evidence: `[VERIFIED: docs/v0.8.2-optimizations.md]` (post-Waves 1-3 medians at 1440p DLSS Performance: `map` `0.147 ms`, `upscaleHook` `0.145 ms`, `om` `0.034 ms`, `draw` `0.014 ms`) / `[HYPOTHESIS: needs profiling]` (overhead scaling at 3,000-5,000+ draws/frame in settlements and under Wine/DXVK)
- Bottleneck: `src/context_census.cpp` (~19,312 lines) intercepts `Map`/`Unmap`, `OMSetRenderTargets*`, `PSSetSamplers`, `VSSetShader`, `OMSetDepthStencilState`, `ClearDepthStencilView`, and `Draw*` `[VERIFIED: src/context_census.cpp]`. In heavy Odyssey settlements, `Map`/`Unmap` and `Draw*` counts climb steeply. Even 50-100 ns of extra branching or hash lookups per call adds 0.2-0.5 ms on the main render thread `[INFERRED: linear hook overhead scaling]`.
- Mechanism:
  - Profile per-hook micro-latencies using `EDPE PROFILE_SUB` (`SubZone::MapMiss`, `Unmap208`, `Unmap5376`, `OmRtvScan`, `DeferredCb0Vp`, `WeaponCapture` in [src/context_census.cpp](../src/context_census.cpp)), `ProfileZone` (`MapUnmap`, `OMSetRenderTargets`, `DrawProbe` in [src/profiler.h](../src/profiler.h)), ETW/WPA CPU sampling, and the `hookbench` microbenchmark (developed on branch `feat/hookbench`).
  - Add an early O(1) exit in `observedMap`/`observedUnmap` for buffers whose byte width does not match tracked constant buffers (`5360`, `5376`, `208` bytes, and tracked dynamic CBs) via a lock-free cache check before touching context state.
  - Consolidate `observedDraw*` fast-path checks into a single bitmask of active frame phases (`uint32_t activeDrawPhases`, relaxed load) instead of separate checks for `s_hud_mask_active_pass`, `motion_pair_active`, `station_opt`, `LoadingMeshReplacer`, and `DeferredCb0ViewportJitterScope`. Outside the 3D window (`s_scene_window_closed_frame == cur`) and HUD window, the hook executes one `test + jz` and jumps straight to `origDraw`.
  - Skip `WeaponMotionTracker` checks until the main `DSV #2` has been captured in the current frame.
- EDPE pipeline compatibility: Zero behavioral change to Upscalers, `MotionPass`, FG, or `Preserve Native UI`. This is a pure fast-path reorganization.
- Platform compatibility: Windows (D3D11) and Linux/Proton (DXVK).
- Fail-open strategy: Reset all fast-path phase bits on `Present`/`Present1`, `ClearState`, and `ResizeBuffers`. Keep full coverage under `context_state_shadow`, `vtable_hook`, and `proxy_smoke` tests.
- Verification protocol:
  - Scene: Scene B (powered Odyssey settlement at CPU-bound 720p/Performance) plus synthetic `hookbench` (from branch `feat/hookbench`).
  - Tools: `EDPE PROFILE_SUB`, ETW/WPA (CPU sampling), `ctest`.
  - Metrics: combined median and p95 EDPE hook CPU time (`map + om + draw + wmCap + defVp`, ms/frame).
  - `GO / NO-GO`: **Completed (`GO`).** Live concourse profiling (`PID 6012` vs `PID 10996`, RTX 3060 / i7-10700K, 1440p Native DLAA, `EDPE PROFILE_SUB`) exceeded the `>= 20%` / `>= 0.10 ms` gate by >2.3x with zero regressions:
    - `u5376`: `0.336–0.342 ms` (`~250` calls/frame, `1.35 µs/call`) → **`0.104–0.111 ms`** (`260–280` calls/frame, `0.40 µs/call`) = **`-0.232 ms`** (`-68.4%` total, `-70.4%` per call) via jitter-aware `memoSameProj` and per-frame late-pass `lateHit` memoization.
    - `CPU map` total: `0.403–0.410 ms` → **`0.182–0.198 ms`** (**`-0.218 ms`**, **`-53.6%`**).
    - `wmCap`: `0.576–0.595 ms` (`~4,300` calls, `0.136 µs/call`) → `0.560–0.590 ms` (`4,231–4,508` calls, `0.130 µs/call`, `~-4%` per call) via `ContextShadowState` `PS`/`BS`/`bsSampleMask` gating, ABA-safe `bsCacheEpoch_`, and lock-free `hasTrackedShips_` early-out; further `wmCap` Phase 2 work deferred due to low ROI (`~0.10–0.20 ms` real CPU ceiling once `SubProfSampledScope` QPC overhead is excluded).
    - Integrity: `readFaults=0`, `writeFaults=0`, `rollbacks=0`, `WeaponMotion active matched=2 npcMatched=2 captured=2`, `GPU-01` and `GPU-02` unaffected.

### `GPU-01`: Simplifying heavy settlement and concourse passes (`DefLight` & `SSAO` Shader Optimizations)

- Domain: GPU shading, lighting, and post-processing | Layer: `DXBC` + `D3D11` | Status: `IMPLEMENTED` (4 verified `GO` shaders saving `-1.01 ms` on `DefLight+SSAO`; `Bloom`/`ShadowFilter`/`SpotShadowAtlasScale`/`ShadowedSpot`/`ShadowedRect`/`OthCS` ruled `NO-GO`)
- Evidence: `[VERIFIED: docs/renderdoc-pipeline-analysis.md]` (10-pass Kawase Bloom pyramid `Pass 36-45` from `1280x720` down to `80x45` and back to `1280x720`; SSAO `Pass 14-16` at `160x90` to `640x360`; Shadow Filter `Pass 07-08` at `1536x512 R16G16B16A16_UNORM`; Clustered Deferred Lighting `Pass 23-24`) / `[HYPOTHESIS: needs profiling]` (exact GPU ms split in a powered settlement)
- Bottleneck: Powered Odyssey surface settlements and station concourses activate 10-20+ local shadow-casting spotlights. Combined with 10-pass Bloom, SSAO, and shadow filtering, this drives a 30-50% GPU FPS drop `[INFERRED: docs/elite_dangerous_optimization_roadmap.md §4.2]`.
- Mechanism (strictly without heuristic per-`DrawIndexed` culling):
  1. Capture exact per-pass GPU timings in Scene B via Microsoft PIX (Windows) or `GpuProfileZone` / AMD RGP / Nsight (Linux).
  2. For each pass costing `>= 0.5 ms` at baseline (1440p Ultra, RTX 3060 class), add independent opt-in flags under `[GameOptimizations]` (all default `0`):
     - `FastBloom=1`: collapse the 10-pass Kawase Bloom (`Pass 36-45`) into a 6-pass dual-filter pyramid, or skip the finest `1280x720` mip while preserving the `Tex#44224` output contract expected by Pass 52 Tonemap.
     - `FastSsao=1` and `FastShadowFilter=1`: lower-sample compute shaders for `Pass 15-16` and `Pass 07-08` (compatible with `vkd3d-shader`, `EDPE_NO_LDS=1`, `-O1`).
     - `SpotShadowAtlasScale=0.5`: uniformly scale the spot-shadow atlas resolution at `CreateTexture2D` (only after verifying post-`CreateSwapChain` creation, zero descriptor collisions, and no `CopyResource` mismatches), paired with proportional `RSSetViewports` and `RSSetScissorRects` scaling.
- EDPE pipeline compatibility:
  - Upscalers and `MotionPass`: unaffected. `DSV #2`, `cb1`, and the G-Buffer stay untouched, and `FastBloom` runs after Pass 35.
  - `Preserve Native UI`: `FastBloom` must keep the exact `Tex#44224` format and dimensions for Pass 52 Tonemap and `UiLayer` re-issue.
  - Frame Generation: unaffected (runs before `D3D11D3D12Bridge`).
- Platform compatibility: Windows and Linux/Proton (must pass `python3 tests/check_linux_shaders.py --vkd3d`).
- Fail-open strategy: Every shader replacement validates both hash and binding signature, falling back quietly to the vanilla shader with a one-time `edpe.log` warning. For immutable `SpotShadowAtlasScale`, any `CopyResource` mismatch logs an error and disables the flag in `edpe.ini` for the next launch.
- Verification protocol:
  - Scene: Scene B (powered Odyssey settlement with active spotlights, 1440p Ultra).
  - Tools: Microsoft PIX (Windows), `GpuProfileZone` / AMD RGP (Linux), RenderDoc (visual diff), `tests/check_linux_shaders.py`.
  - Metrics: target pass GPU ms, total GPU frametime, 1% low.
  - `GO / NO-GO`: **Completed (`GO` for 4 shaders, `NO-GO` for 6 candidates).** Live `ID3D11Query` profiling (`PID 10996`, RTX 3060 1440p Native DLAA) confirmed `DefLight` (`9.09–9.19 ms`) and `SSAO` (`0.73–0.74 ms`) as the only concourse passes above the `>= 0.50 ms` gate. Implemented under `[Optimizations]` (all opt-in, default `0`, live-toggleable in ImGui):
  - `FastVolumetricSpots=1` (`DefLight/PS 0xA06033D8A3015744`, 8→4 midpoint steps): `1.05 ms` → `0.61 ms` (`-0.44 ms`, `-41.9%`, visually clean).
  - `FastClusteredIbl=1` (`DefLight/CS 0x5998146D464F5C0E`, 8-corner trilinear SH → branchless 4-corner tetrahedral SH, zero `x0[2]` spill): `1.64–1.65 ms` → `1.30–1.31 ms` (`-0.34 ms`, `-20.6%`, visually clean).
  - `FastSsao=1` (`SSAO/CS 0x9347F8FC2DCE0248`, 24→12 midpoint taps): `0.57 ms` → `0.42 ms` (`-0.15 ms`, `-26.3%`, visually clean).
  - `DeferredLightCulling=1` (`DefLight/PS 0x2DB678B6B558B604`, lossless TubeLight horizon cull): `1.67 ms` → `1.56 ms` (`-0.11 ms`, `-6.6%`, lossless).
  - Combined `DefLight + SSAO` savings: **`-1.01 ms`** (`9.88 ms` → `8.87 ms`; GPU frame `18.89 ms` → `18.02 ms`). Universal `DEV=1` `[Overlay] DumpShaders` (`all`/`*`/`1`, `ps`, `cs`, `vs`, `targets`, or hex hashes) retained in `src/shader_dump_targets.h` and `src/d3d11_proxy.cpp` for future shader audits.

### `PLAT-04`: Linux/Proton bundle: DXVK vendor-spoof diagnostics (FSR4), VRAM budget (`PLAT-01`), and interop fallback (`PLAT-02`)

- Domain: Linux / Proton (DXVK and `vkd3d-proton`) | Layer: `DXGI` + `D3D11/12` | Status: `IMPLEMENTED` (on `feat/optimizations`, unit-tested; live Proton validation pending)
- Evidence: `[VERIFIED: src/gpu_vendor.h, docs/linux-proton-and-renderdoc-research.md]` (DXVK forces NVIDIA vendor ID `0x10DE` / `0x1586` for `EliteDangerous64.exe`; known gaps in `VK_KHR_external_memory_win32`) / `[HYPOTHESIS: needs profiling]` (Cobra's reaction to `QueryVideoMemoryInfo` and 8 GB VRAM over-commit behavior)
- Bottleneck: Three linked issues degrade Linux/Proton sessions:
  1. Silent FSR 4 to FSR 3 fallback on AMD GPUs: DXVK's built-in app profile for `EliteDangerous64.exe` sets `dxgi.customVendorId=10de`, which can stop AMD FSR 4.1.1+ from recognizing RDNA3/4 hardware and silently drop it to FSR 3 `[INFERRED: src/gpu_vendor.h + Proton field reports]`.
  2. VRAM over-commit (`PLAT-01`): on 8 GB GPUs under Proton, Cobra plus DXVK plus EDPE (FSR 4, XeSS, or FG) can spill over PCIe into system RAM and trigger repeated `> 100 ms` hitches `[HYPOTHESIS: needs profiling]`.
  3. Inconsistent shared-handle interop (`PLAT-02`): support for `VK_KHR_external_memory_win32` and `VK_KHR_external_semaphore_win32` varies across Mesa RADV, NVK, and NVIDIA Linux drivers `[VERIFIED: docs/linux-proton-and-renderdoc-research.md §4]`.
- Mechanism:
  - DXVK vendor-spoof diagnostic: under `isRunningUnderWine()`, when `classifyGpuVendor()` ([src/gpu_vendor.h](../src/gpu_vendor.h)) detects an AMD GPU spoofed as `VendorId == 0x10DE` with FSR 4 selected, show a clear hint in the `F5` overlay and `edpe.log` pointing to `DXVK_CONFIG="dxgi.customVendorId=-1;dxgi.hideAmdGpu=False"`.
  - VRAM budget without wrapping `IDXGIAdapter*` (`PLAT-01`): attach direct COM vtable hooks (with TLS re-entrancy guards for EDPE's own queries) to real `IDXGIAdapter*` objects (`GetDesc*`, `QueryVideoMemoryInfo`), log how often and how Cobra queries VRAM, warn on `<= 8 GB` GPUs lacking a local `dxvk.conf`, and (if Cobra responds to budget changes) expose opt-in `[Linux] VramHeadroomMB=512`.
  - D3D12-to-D3D11 shared-handle fallback (`PLAT-02`): in [src/d3d12_bridge.cpp](../src/d3d12_bridge.cpp), fall back to creating the shared texture on the D3D12 side and importing it via `ID3D11Device1::OpenSharedResource1` when D3D11-to-D3D12 NT-handle import fails on a given Vulkan driver.
- EDPE pipeline compatibility: Improves FSR 4, XeSS 3, and FG reliability under Proton without touching `MotionPass` or `UiLayer`. Avoiding `IDXGIAdapter*` wrappers preserves EDHM/3Dmigoto compatibility.
- Platform compatibility: Strictly `[Linux/Proton-Only]` (complete no-op when `!isRunningUnderWine()`).
- Fail-open strategy: If both shared-handle directions or shared-fence (`OpenSharedFence`) fail, `D3D11D3D12Bridge` disables D3D12 features cleanly and falls back to native D3D11 (`FSR 3.1.2`, `DittoSR`, `TAAv2`). `VramHeadroomMB` defaults to off.
- Verification protocol:
  - Scene: Scene E (30-minute run: orbital glide, powered settlement, station on an 8 GB GPU under Proton Experimental / GE-Proton).
  - Tools: `DXVK_HUD=fps,frametimes,drawcalls,memory`, `EDPE PROFILE_SUB`, `d3d12PrepareMs`/`d3d12CopyMs`, `d3d11_d3d12_bridge_test`.
  - Metrics: count of VRAM-spill frametime spikes `> 100 ms`, FSR 4.1.2 activation status on AMD RDNA3/4, count of `VK_ERROR_DEVICE_LOST`.
  - `GO / NO-GO`: `GO` if a 30-minute run records 0 `VK_ERROR_DEVICE_LOST`, 0 VRAM-spill spikes `> 100 ms` (with the VRAM gate active), and accurate vendor-spoof diagnostics. Otherwise `NO-GO`.

### `VIS-02`: Pass 06 directional shadow atlas precision upgrade (`R16_TYPELESS` to `R24G8`/`R32`) and `DepthBias` scaling

- Domain: GPU shadows and temporal stability | Layer: `D3D11` | Status: `IMPLEMENTED` (`GO` — live-verified on Windows 11 and Linux/Proton DXVK, default `2` on `feat/optimizations`)
- Evidence: `[VERIFIED: docs/renderdoc-pipeline-analysis.md, PID 16592 & PID 9528 edpe.log, tests/shadow_atlas_upgrade_test.cpp]` (Stage 1 Capture Gate `PID 16592` confirmed post-`CreateSwapChain` creation `seenInCreateTex2D=1`, 0 descriptor collisions, 0 `CopyResource`/`CopySubresourceRegion` calls, and `DepthBias == 0` / `SlopeScaledDepthBias == 0` / `DepthBiasClamp == 0` on Pass 06 RS; Stage 3 live `R32` run `PID 9528` over 21,552 frames confirmed promotion of `3072x3072` and `3072x1024` sun shadow atlases `fmt=53->39`, DSV `fmt=40`, 0 `VIS-02 ERROR`, 0 copy mismatches, and `station_opt` `faults=0`)
- Bottleneck: 16-bit depth precision (65,536 steps) over station and planetary distances causes shadow acne and shadow-edge shimmer, which triggers false disocclusions and history flicker in DLSS, FSR, XeSS, and TAAv2 `[INFERRED: docs/elite_dangerous_optimization_roadmap.md §4.1]`.
- Mechanism:
  - `[Quality] ShadowAtlasPrecision=0|1|2` (`0` Off / `1` `R24G8` / `2` `R32` default, exposed in F5 UI; requires restart to apply at texture creation).
  - In `CreateTexture2D`, `CreateDepthStencilView` (slot 10), `CreateShaderResourceView` (slot 7), and `CreateRasterizerState` (slot 22) ([src/d3d11_proxy.cpp](../src/d3d11_proxy.cpp), [src/shadow_atlas_upgrade.h](../src/shadow_atlas_upgrade.h)), intercept verified sun shadow atlases (`3072x1024`, `3072x3072`, `6144x2048`, `6144x6144` `R16_TYPELESS` with `BIND_DEPTH_STENCIL | BIND_SHADER_RESOURCE`, `MipLevels==1`, `ArraySize==1`, `SampleDesc.Count==1`) and promote them to `R24G8_TYPELESS` (`D24_UNORM_S8_UINT` DSV + `R24_UNORM_X8_TYPELESS` SRV + companion `ID3D11RasterizerState` with `DepthBias * 256` when `DepthBias != 0`) or `R32_TYPELESS` (`D32_FLOAT` DSV + `R32_FLOAT` SRV without RS substitution when `DepthBias == 0`).
  - Guard the promoted-texture and companion-RS registries with `std::mutex` and `SetPrivateDataInterface` COM sentinels for ABA-safe removal on destroy without `ComPtr` cycles.
  - Coordinate with `GPU-02`: invalidate the RS slot (`s_primary_shadow_state.invalidateRs()`) in [src/context_census.cpp](../src/context_census.cpp) on Pass 06 entry and exit, holding the original RS in a `ComPtr` until unbind or `Present`.
- EDPE pipeline compatibility: Verified live with Native DLAA, `MotionPass`, `UiLayer`, `GPU-01` (`ShaderOpt`), `GPU-02` (`StateFilter`), and `OptimizedStationSunShadows` ([src/station_opt_draw_mask.h](../src/station_opt_draw_mask.h) `classifyDsv` updated to recognize `D24_UNORM_S8_UINT` and `D32_FLOAT`; `station_opt` `faults=0` across 3.6M+ skipped draws).
- Platform compatibility: Windows and Linux/Proton DXVK (both live-verified on `R32`/`VK_FORMAT_D32_SFLOAT` across RDNA 2 and RDNA 4 RADV; `check_linux_shaders.py` passes). Deferred contexts are bypassed.
- Fail-open strategy: Defaults to `[Quality] ShadowAtlasPrecision=2` (`R32`/`D32F`). On `CopyResource`/`CopySubresourceRegion` format mismatch involving a promoted atlas or view creation failure, logs a one-shot `VIS-02 ERROR` and auto-disables `ShadowAtlasPrecision=0` in `edpe.ini` for the next launch.
- Verification results (`PID 16592` & `PID 9528`, Windows 11 Build 26300, RTX 3060, 2560x1440 Native DLAA):
  - Unit tests: `shadow_atlas_upgrade_test`, `shadow_atlas_probe_test`, `context_state_shadow_test` — 3/3 Passed on Windows MSVC 14.44 and Linux `g++ -std=c++20 -Wall -Wextra -Werror`.
  - Live `R32` run on Windows 11 (`PID 9528`, 21,552 frames): `3072x3072` & `3072x1024` promoted (`fmt=53->39`, DSV `fmt=40`), non-sun `D16` textures (`512x512`, `256x256`, `1024x1024`, `2560x1440`) untouched, `DirShd=0.00–0.06 ms`, `ShdFilt=0.09–0.14 ms`, 0 `VIS-02 ERROR`, 0 copy mismatches, clean swapchain teardown.
  - Live `R32` runs on Linux/Proton DXVK (`Kurbo26` GE-Proton11-12 / RX 9070 XT RADV `PID 1044`, 126,320 frames; `GiloSaid` Wine 11.0 / AMD BC-250 RADV `PID 596` & `PID 628`, ~198k frames combined): `3072x3072` promoted (`fmt=53->39`, DSV `fmt=40`) on station and planet transitions, 0 `VIS-02 ERROR`, 0 copy mismatches, visually confirmed reduced cockpit shadow shimmer.
  - `GO / NO-GO`: **`GO`** (implemented and live-verified).

## 5. Tier 2: high impact, medium-to-high complexity

### `GPU-03`: Temporal amortization of `Pass 28-29` (Environment Probe / Cubemap) and `Pass 25-26` (Cockpit Radar)

- Domain: Scene culling and periodic render passes | Layer: `D3D11` | Status: `NO-GO (verified 2026-12-19)`
- Evidence: `[VERIFIED: docs/renderdoc-pipeline-analysis.md, PID 16732 edpe.log]` (`Pass 28-29`: `1024x1024 R11G11B10_FLOAT` + `D16_UNORM` + compute cubemap convolution; `Pass 25-26`: two `512x512` radar/hologram passes). Live hardware profiling (`GPU-01` 300-frame windows) measured `EnvRad = 0.04–0.08 ms` in Station Concourse and `0.04–0.14 ms` steady during flight and at the daytime planetary port Currie's Inheritance (`PID 16732`), with zero 1 Hz spikes. Neither gate (`>= 0.50 ms` average or `>= 2.0 ms` 1 Hz spike) was met, confirming `NO-GO`.
- Bottleneck: Auxiliary reflection and 3D radar passes spend GPU time every frame or produce periodic ~1 Hz frametime spikes during flight, docking, and combat `[INFERRED: docs/elite_dangerous_optimization_roadmap.md §4.2]`.
- Mechanism (strictly gated on RenderDoc target-persistence checks):
  - Atomically skip `Clear*`, draw/dispatch, and `CopySubresourceRegion`/`GenerateMips` on amortized frames for `Pass 28-29` (`[GameOptimizations] EnvProbeInterval`) and `Pass 25-26` (`[GameOptimizations] HalfRateRadar=1`).
  - Cubemap face-starvation guard: if Cobra updates 1 face per frame (`frameIndex % 6`), dividing by `2`, `3`, `4`, `6`, or `12` will permanently freeze some faces. Use a coprime stride (`5` or `7`) or a state machine that runs a 6-frame burst followed by `6 * k` sleep frames.
  - Force an immediate refresh (6-frame burst for the cubemap) whenever camera translation exceeds `5 m`, rotation exceeds `30 deg`, or a camera cut occurs, using `s_camera_now` and `s_camera_previous` ([src/context_census.cpp](../src/context_census.cpp)).
- EDPE pipeline compatibility: Leaves main `DSV #2`, `MotionPass`, and `UiLayer` untouched, provided RenderDoc confirms `Pass 28-29` and `Pass 25-26` targets are not aliased as scratch buffers for `Pass 30` or `Pass 35`. Compatible with all upscalers and FG.
- Platform compatibility: Windows and Linux/Proton.
- Fail-open strategy: Disabled by default. Automatically disables if `s_camera_now` is not captured or if target dimensions/formats differ from the verified signature.
- Verification protocol:
  - Scene: Scene A (hangar/concourse), Scene B (settlement), and active ship rotation/combat.
  - Tools: PIX (Windows), `GpuProfileZone` (Linux), RenderDoc (resource lifetime and aliasing check over 2-6 consecutive frames), PresentMon (1% / 0.1% lows).
  - Metrics: GPU ms for `Pass 28-29` and `Pass 25-26`, amplitude of 1 Hz spikes, visual integrity of all 6 reflection faces and cockpit radar.
  - `GO / NO-GO`: `GO` if the target pass costs `>= 0.5 ms` (or causes a `>= 2.0 ms` 1 Hz spike), RenderDoc confirms zero target aliasing, and no artifacts appear on canopy glass (`Pass 30`) or the radar. Otherwise `NO-GO`.

### `GPU-05`: Dynamic amortization of the far shadow cascade (`Pass 06` Cascade 2)

- Domain: Scene culling and shadow passes | Layer: `D3D11` | Status: `IMPLEMENTED (GO, live-verified 2026-12-20; opt-in)`
- Evidence: `[VERIFIED: PID 3308 edpe.log]` (build `f8c0f7a`, RTX 3060, `2560x1440` Native DLAA, `VIS-02 R32`, 43 stable 300-frame windows `f=13368..25968` + 2 transitional windows):
  - Atlas geometry & stability: `3072x1024`, `fmt=39` (`R32_TYPELESS`), `dsvFmt=40` (`D32_FLOAT`), `samples=1`, `uniqTex=1`, `texChg=0`, `clears=1.00/f` (`flags=0x3`, `depth=0.00`, reversed-Z).
  - Perfect tile isolation across 45/45 windows (`Other = 0.0` draws/f, `0.00 ms`):
    - `C0 (0, 0, 1024, 1024)`: `61.3 / 71.7 / 90.8` draws/f, `0.08 / 0.10 / 0.14 ms` (~14% GPU).
    - `C1 (1024, 0, 1024, 1024)`: `114.0 / 260.1 / 470.5` draws/f, `0.17 / 0.26 / 0.36 ms` (~36% GPU).
    - `C2 (2048, 0, 1024, 1024)`: `196.7 / 202.6 / 213.0` draws/f (`26.6%–52.9%`, med. `38.6%`), `0.31 / 0.34 / 0.47 ms` (`40.5%–56.7%`, med. `53.6%` of `DirShd`).
  - Phase 1 gate passed decisively (`C2 >= 25%` draws in 43/43 windows; `C2 >= 0.40 ms` in 7/43 windows).
- Bottleneck: Outside sealed hangars and sun-off Station Concourse (where `OptimizedStationSunShadows` already skips sun shadows `[VERIFIED: src/station_opt.cpp]`), Cobra re-renders all 3 directional cascades every frame. Cascade 2 alone accounts for ~39% of draws (~203 draws/f) and ~54% of `DirShd` GPU time (`0.31–0.47 ms`).
- Mechanism (Phase 2 implemented in [src/shadow_cascade_amortize.h](../src/shadow_cascade_amortize.h), [src/context_census.cpp](../src/context_census.cpp), [src/config.h](../src/config.h), [src/ui.cpp](../src/ui.cpp)):
  - **Save / Restore without altering `ClearDepthStencilView`:** preserves hardware Fast-Z / Hi-Z clear for `C0+C1`. Because D3D11 forbids `CopySubresourceRegion` sub-box copies on `D3D11_BIND_DEPTH_STENCIL` resources (silently dropping them), after a full `C2` render (`c2DrawsThisFrame > 0`) and once `kSunShadow` DSV is unbound (in `observedOMSetRenderTargets*` or `observedClearState`), saves the full atlas via D3D11-legal `CopyResource` into a private `D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE` cache texture matching the exact `srcDesc.Format` (`R16_TYPELESS`, `R24G8_TYPELESS`, `R32_TYPELESS`, or `R32G8X24_TYPELESS`). On skipped frames, restores only the `H×H` `C2` tile (`(2*H, 0)..(3*H, H)`) strictly **after** `ClearDepthStencilView` completes via a single depth-only fullscreen-triangle pass (`SV_Depth` from 1:1 `Texture2D<float>::Load`, with manual pipeline state save/restore and `s_primary_shadow_state` invalidation), and skips `C2` draws only after restore is confirmed.
  - **Strict near-stationary camera gating (`1/1 | 1/2 | 1/4` + 6-frame settle cooldown):** fed by `commitMainCamera` (`rotDeg`, `moveDist`, `sceneCut`, `teleportHold`, `originReanchor`, `cameraFallback`, `cameraReset`). Live testing (`PID 4504`, build `c3f703b`) confirmed that Cobra tightly refits Cascade 2's orthographic `LightVP_C2` to the camera frustum on every rotation or translation, so reusing a cached `C2` tile during turns or slow flight causes deferred lighting to sample stale depth with the new frame's matrix (terrain shadow flashing). Consequently, any active motion (`rotDeg >= 0.008` or `moveDist >= 0.015`) immediately invalidates the cache, forces `1/1` with zero `CopyResource` overhead, and requires 6 consecutive calm frames before re-entering `1/2` (`>= 0.002 deg` or `>= 0.003 m`) or `1/4` (stationary). Live `PID 4504` stationary `1/4` windows verified net `DirShd` drop from `0.68–0.72 ms` to `0.39–0.47 ms` (`-0.25` to `-0.30 ms` GPU, `-154` draws/f, zero flicker, `fb=0`).
- EDPE pipeline compatibility: Compatible with Upscalers, `MotionPass`, `UiLayer`, FG, `VIS-02` (`R16`/`R24G8`/`R32`), and `station_opt` (`OptimizedStationSunShadows` always takes precedence when active). Works at `DEV=0` as well as `DEV=1`.
- Platform compatibility: Windows (D3D11) and Linux/Proton (DXVK; portable C++20 controller verified with `-Wall -Wextra -Werror`).
- Fail-open strategy: Opt-in `[Optimizations] AmortizeSunShadowC2=0` by default (live ImGui switch `Amortize Far Sun Shadow (C2)`). Fails open immediately to full `1/1` rendering on any invalid atlas shape/MSAA/mip/array, `texPtr`/format change, `CreateTexture2D` failure, missing draw hooks, or camera discontinuity.
- Verification protocol (live Windows A/B checklist):
  - Scene: Scene B (daytime planetary surface settlement / port) and Scene D (low-altitude planetary flight + rapid camera pans).
  - Toggle `AmortizeSunShadowC2=0` vs `1` with `DEV=1` and inspect `EDPE PROFILE_SUB (300f GPU-05 PROBE)` and `EDPE PROFILE_SUB (300f GPU-05 AMORTIZE)` plus `DirShd` GPU ms.
  - Checklist:
    1. Net `DirShd` GPU ms drops in static (`1/4`) and slow flight (`1/2`) after `CopyResource` + depth-quad restore overhead.
    2. CPU draw count (`c2Skip/f`) drops proportionally (`~50%` at `1/2`, `~75%` at `1/4`) with `fb=0`.
    3. Rapid yaw/pitch turns and fast flight drop to `1/1` immediately with no visible shadow swimming or lag.
    4. Live ImGui toggle OFF -> ON -> OFF and `VIS-02` (`Off` / `R24G8` / `R32`) produce zero D3D11 artifacts or crashes.
  - Live verification (`[VERIFIED: PID 15640 edpe.log]`, build `f669e3b`, RTX 3060, `2560x1440` Native DLAA, `VIS-02 R32`):
    - Stationary → motion (`frame=11582`): `skipped=69/300 (23.0%)`, `cad(1/2/4)=207/1/92`, `c2Skip=38.9/f`, `c2Rend=130.4/f`, `restores=69`, `saves=24`, `inval=1`, `fb=0` (exact 75% skip rate on stationary stretch, immediate cache invalidation on motion start, zero `CopyResource` during `Full_1of1`).
    - Active flight & maneuvers (`frame=11882..19660`, 25+ consecutive 300-frame windows): `skipped=0/300 (0.0%)`, `cad(1/2/4)=300/0/0`, `restores=0`, `saves=0`, `inval=0`, `fb=0` — zero unnecessary `CopyResource` overhead and zero terrain shadow flicker.
    - Final stationary stop (`frame=20028`, `samples=214/300` prior to menu): vs active flight (`frame=19728`: `C2=220.1/f`, `0.38 ms`, `DirShd=0.74 ms`), `C2` dropped to `66.4/f` (`0.17 ms`, `-0.21 ms` GPU) and `DirShd` dropped to `0.39 ms`.
  - `GO / NO-GO`: **`GO`** (verified 2026-12-20 across `PID 4504` + `PID 15640`: `-0.21` to `-0.30 ms` net `DirShd` GPU savings and ~75% `C2` draw reduction when stationary, zero flicker and zero copy overhead during flight/turns, `fb=0`; kept opt-in `[Optimizations] AmortizeSunShadowC2=0`).

### `MEM-01`: Audit and mitigation of resource/shader creation hitches and synchronous CPU-GPU stalls (includes `GPU-04`)

- Domain: Memory, streaming, shader creation, and frame-time stutters | Layer: `D3D11` | Status: `NO-GO` for Phase 2 (verified 2026-12-20; Phase 1 read-only `DEV=1` probe retained)
- Evidence: `[VERIFIED: PID 17844 edpe.log, src/stutter_probe.h, src/d3d11_proxy.cpp, src/context_census.cpp, tests/stutter_probe_test.cpp]` (read-only `DEV=1` QPC probe live-verified over 34,331 frames / 114 windows in Scene E: `ovf=0/0`, `0` `edpe=1` spikes, `1,015` Cobra `>= 1.0 ms` spikes dominated by blocking `Map(READ)` `71.9%` and `CreateTex2D` `25.8%`; `GPU-04` `USAGE_DEFAULT` `UpdateSubresource` volume only `3.00/f` / `~0.0025 ms/f` with `0` spikes)
- Bottleneck: Instance transitions, orbital glides, and settlement approaches produce 15-60 ms frametime spikes (0.1% low drops). Likely D3D11-level causes are synchronous `CreateVertexShader`/`CreatePixelShader` driver or DXVK compiles on the render thread, `CreateTexture2D` and staging `CopyResource` stalls, blocking `Map(D3D11_MAP_READ)` calls without `DO_NOT_WAIT`, and heavy `UpdateSubresource*` traffic on `D3D11_USAGE_DEFAULT` buffers `[INFERRED: D3D11 architecture + docs/elite_dangerous_optimization_roadmap.md §4.2 GPU-04]`.
- Mechanism (two-phase, strictly driven by profiling data):
  - Phase 1 (Stutter Telemetry, `DEV=1`): add lightweight `QueryPerformanceCounter` timing to `CreateVertexShader`, `CreatePixelShader`, `CreateTexture2D`, `CreateBuffer`, `Map(READ)`, `UpdateSubresource`/`UpdateSubresource1`, and `STAGING` `Copy*` hooks. Log only calls taking `>= 1.0 ms`, grouped by `(ByteWidth/WidthxHeight, Format, BindFlags, MiscFlags)` and whether creation happened after `CreateSwapChain`.
  - Phase 2 (Targeted mitigation based on Phase 1 data):
    - For `GPU-04`: if hot `USAGE_DEFAULT` buffers satisfy every zero-collision rule (`pDstBox == nullptr` only, `IMMEDIATE` context only, zero `Copy*` writes, legal `BindFlags`/`MiscFlags`), add opt-in promotion to `D3D11_USAGE_DYNAMIC` with `Map(WRITE_DISCARD)` (routed through `CbMapBounce` under Wine/DXVK).
    - If EDPE's own lazy allocations or shader compiles dominate transitions (such as the `WeaponMotionTracker` SO pool or state-change recompiles), move warmup into the cache or async prep.
- EDPE pipeline compatibility: Compatible with all EDPE subsystems. Never alters `Map(READ)` semantics or returns fake data.
- Platform compatibility: Windows (D3D11) and Linux/Proton (DXVK, where surfacing `UpdateSubresource` and shader-compile stalls is particularly useful).
- Fail-open strategy: Phase 1 is read-only telemetry (`DEV=1`). Phase 2 is opt-in (`Default=0`); if an unexpected `pDstBox != nullptr`, deferred context, or `Copy*` hits a promoted buffer, fall back to a CPU shadow re-upload or log and auto-disable in `edpe.ini`.
- Phase 1 `DEV=1` log formats (`edpe.log`, zero overhead when `DEV=0`):
  - Immediate spike line (token-bucket rate-limited: burst 64, +16 per 300-frame window, fires on `>= 1.0 ms` calls):
    - `EDPE MEM-01 SPIKE frame=<N> kind=<CreateVS|CreatePS|CreateCS|CreateTex2D|CreateBuffer|MapRead|UpdateSub|CopyStaging> ms=<D> dim=<AxB> fmt=<F> bind=0x<X> usage=<U> misc=0x<X> postSC=<0|1> rThr=<0|1> edpe=<0|1>`
  - 300-frame spike summary:
    - `EDPE PROFILE_SUB (300f MEM-01 SPIKES) frame=<N> frames=300 spikes=<K> max=<M>ms | VS=.. PS=.. CS=.. Tex=.. Buf=.. MapR=.. Upd=.. CpyStg=.. | mapR=<tot>(blk=<blk>) cpyStg=<tot> updDef=<tot>(full=<full>) ovf=<sp>/<g4> sup=<S> | <top-8 buckets>`
  - 300-frame `GPU-04` `USAGE_DEFAULT` buffer audit (top 8 buckets by call count):
    - `EDPE PROFILE_SUB (300f MEM-01 GPU04) frame=<N> buckets=<B> | sz=<bytes> b=0x<bind> m=0x<misc> c=<tot>(f=<full>/p=<part>/d=<def>/cp=<copyDst>) pSC=<0|1> leg=<0|1> elig=<0|1> <tot>/<max>ms ...`
- Verification protocol & Scene E `GO / NO-GO` checklist for Phase 2:
  - Scene: Scene E (supercruise drop -> orbital glide -> planetary settlement approach & landing, `DEV=1` in `edpe.ini`).
  - Tools: `DEV=1` `edpe.log` (`EDPE MEM-01 SPIKE` + `300f MEM-01 SPIKES/GPU04`), PresentMon / CapFrameX (1% / 0.1% low, spikes `> 25 ms`), ETW/WPA, D3D11 Debug Layer.
  - Checklist for Phase 2 `GPU-04` (`USAGE_DEFAULT -> USAGE_DYNAMIC` opt-in promotion):
    1. Volume/cost gate: `updDef` reaches `>= 50` full-buffer `UpdateSubresource` calls/frame (`>= 15,000` per 300-frame window) OR recurring `>= 1.0 ms` `UpdateSub` stalls on Cobra (`edpe=0`) buffers.
    2. Zero-collision gate across ALL Scene E windows: candidate `(sz, b, m)` bucket reports `elig=1` (`p=0`, `d=0`, `cp=0`, `pSC=1`, `leg=1`) in every window with zero collisions.
    3. Dominant-cause check: if `MEM-01 SPIKES` shows `CreateVS/PS/CS`, `CreateTex2D`, `MapRead(blk)`, or `edpe=1` allocations dominate over `UpdateSub`, route Phase 2 to that actual bottleneck instead of `GPU-04`.
  - Live Scene E verification (`[VERIFIED: PID 17844 edpe.log]`, build `e3d0546`, Windows 11 Build 26300, i7-10700K, RTX 3060 12 GB, `2560x1440` Native DLAA, `VIS-02 R32`, `GPU-05` active with `fb=0`, 34,331 frames / 114 windows, `ovf=0/0`, `sup=247`):
    - **EDPE internal overhead (`edpe=1`):** `0` spikes across all 34,331 frames (100% of logged spikes were Cobra `edpe=0`, `postSC=1`, `rThr=1`).
    - **Spike distribution (`1,015` total `>= 1.0 ms` across 62/114 windows):**
      - `MapRead`: **`730` spikes (`71.9%`)**, `mapR=75,333` (`blk=12,630`, `16.8%` blocking without `DO_NOT_WAIT`), max **`18.80 ms`** (`f32754`). Dominated by a `24 B` staging buffer (`378+` immediate spikes, `1,880.3 ms` logged, up to `175–283 ms` stall per 300f window during orbital glide / settlement approach) and `1,764,028 B` (~1.68 MB) / `1,827,904 B` (~1.74 MB) terrain readbacks synchronized with 5 km `originReanchor=1` steps (`1.5–13.9 ms`), plus `6,144 B` (`53x`, max `1.78 ms`) and `1,600 B` (`9x`, max `8.57 ms`).
      - `CreateTex2D`: **`262` spikes (`25.8%`)**, max **`42.21 ms`** (`1024x1024 fmt=99` startup/load at `f3687`; `11.92 ms` at `f7290`; `1.0–4.9 ms` `2048x2048`/`1024x1024` streaming textures in flight).
      - `CreateBuffer`: **`15` spikes (`1.5%`)** (`1.1–3.1 ms`, mostly staging/structured/VB).
      - `CreateCS`: **`8` spikes (`0.8%`)**, max **`11.89 ms`** (`3,972,056 B` bytecode at menu/load `f6212`; `0` in flight).
      - `CreateVS` / `CreatePS` / `UpdateSubresource` / `CopyStaging` (`199,626` calls): **`0` spikes**.
    - **`GPU-04` `USAGE_DEFAULT` buffer audit (114 windows):** `69,728` total calls (`100%` full-buffer, `elig=1` in 100% of windows), only 2 unique descriptors: `sz=16 B` `bind=0x4` `misc=0x0` (`30,376` calls, `0.99/f`, `27.94 ms` total, max `0.29 ms`) and `sz=96 B` `bind=0x4` `misc=0x0` (`39,352` calls, `1.96/f`, `31.80 ms` total, max `0.11 ms`). Peak volume is `900` calls/300f (**`3.00/f`** — 16.7× below the `>= 50/f` gate) at **`~0.0025 ms/f`** CPU.
  - `GO / NO-GO`: **`NO-GO` for Phase 2** (verified 2026-12-20 on `PID 17844`): `GPU-04` promotion has negligible ROI (`3.00/f`, `~0.0025 ms/f`, `0` spikes), while real Scene E stutters are Cobra's synchronous `Map(D3D11_MAP_READ)` CPU readbacks (which cannot be faked or skipped per roadmap §5) and render-thread `CreateTexture2D` streaming. Keep Phase 1 permanently as a zero-overhead `DEV=1` diagnostic tool.

### `FG-01`: Reducing D3D11/D3D12 bridge overhead and sync waits (Frame Generation and D3D12 SR)

- Domain: Presentation, frame pacing, and D3D11/D3D12 bridge | Layer: `D3D11/12` | Status: `IMPLEMENTED` (on `feat/optimizations`, unit-tested; live FG hardware validation pending)
- Evidence: `[VERIFIED: PLAN.md §4 (Phase 17.4), src/d3d12_bridge.cpp, src/fg_integration.cpp]` (open items confirmed: `FgRuntime` resize `waitAllGpuIdle()`, `D3D11D3D12Bridge::cpuWaitCount()` audit, ~175 ms DWM transient on FG toggle) / `[HYPOTHESIS: needs profiling]` (savings from barrier cleanup and intermediate texture aliasing in the D3D12 SR + D3D12 FG chain)
- Bottleneck: Even after Wave 4B/4C unified `ID3D12Device` and wrote `MotionPass` directly into shared UAVs (~0.08 ms D3D12 copy at 1440p `[VERIFIED: STATUS.md]`), four issues remain: synchronous `waitAllGpuIdle()` on resize or mode switches, potential CPU waits on the shared fence (`cpuWaitCount()`) under load, a ~175 ms DWM visual hiccup when creating the `D3D12ProxyPresenter` `WS_CHILD` window on FG enable, and redundant resource barriers or VRAM copies when D3D12 upscalers (FSR 4, XeSS 3) run alongside D3D12 FG `[INFERRED: src/d3d12_bridge.cpp, src/fg_integration.cpp]`.
- Mechanism:
  - Profile `D3D11D3D12Bridge::cpuWaitCount()`, `d3d12PrepareMs`, and `d3d12CopyMs` in live Windows and Proton sessions (especially `FSR 4 + FSR FG` and `XeSS 3 + FSR FG`).
  - Coalesce back-to-back `waitAllGpuIdle()` calls during `ResizeBuffers` bursts and Alt-Tab.
  - Audit `D3D12ProxyPresenter` to pre-warm or reuse the `WS_CHILD` HWND without the ~175 ms DWM pause when toggling FG.
  - Check whether redundant `ResourceBarrier` transitions or intermediate copies can be removed when passing `hudlessColor`, `depth`, and `motion` directly from `Fsr4Engine`/`IntelXessEngine` to `FgRuntime` in D3D12.
- EDPE pipeline compatibility: Directly benefits D3D12 SR (`FSR 4`, `XeSS 3`) and Frame Generation (`FSR FG`, `DLSS-G`) while keeping `Preserve Native UI` (`FgUiPackPass`) and `ID3D11Fence`/`ID3D12Fence` sync invariants (no `KeyedMutex`).
- Platform compatibility: Windows (D3D12) and Linux/Proton (`vkd3d-proton`).
- Fail-open strategy: Any bridge or `D3D12ProxyPresenter` error drops presentation back to native D3D11 `Present` without a black screen `[VERIFIED: STATUS.md]`.
- Verification protocol:
  - Scene: Scene A (hangar) and Scene B (settlement) with `FSR 4 + FSR FG` and `DLSS + DLSS-G` / `FSR FG`, plus 10x Alt-Tab and FG On/Off toggles.
  - Tools: PIX (D3D12 timeline), PresentMon (`MsBetweenPresents` p99 and 0.1% low), `EDPE PROFILE_SUB` (`d3d12PrepareMs`, `d3d12CopyMs`, `cpuWaitCount`).
  - Metrics: `cpuWaitCount` per 1,000 frames, FG toggle time (ms), `d3d12PrepareMs + d3d12CopyMs`, 0.1% low.
  - `GO / NO-GO`: `GO` if `cpuWaitCount` drops to `0` in steady gameplay, FG-enable transient drops by `>= 50%`, or `d3d12PrepareMs + d3d12CopyMs` drops by `>= 20%`, with 0 `DEVICE_LOST` or deadlocks across 10x Alt-Tab. Otherwise `NO-GO`.

### `GPU-06`: Targeted DXBC patching for transparent overdraw (`Pass 27`), volumetric fog/atmosphere, and post-effects

- Domain: GPU shading, volumetrics, and transparency overdraw | Layer: `DXBC` | Status: `IMPLEMENTED` (Phase 2 live-verified on RTX 3060: `FastRingVolumetrics` **GO** `-1.54 ms` at 1440p Native DLAA / `-0.80 ms` at 720p DLSS Performance with zero artifacts; `FastCockpitGlass` kept opt-in `-0.01..-0.02 ms` at 1440p; `FastRingSprites` `0x59A23EE4E4F29063` tested **NO-GO** `0.00 ms` and removed)
- Evidence: `[VERIFIED: docs/renderdoc-pipeline-analysis.md]` (`Pass 27`: 56+ forward draws of space dust, engine trails, and transparent particles; DXBC analysis infrastructure exists in [src/dxbc_fanout.h](../src/dxbc_fanout.h) and [tools/remap_dxbc_hashes.py](../tools/remap_dxbc_hashes.py)) / `[HYPOTHESIS: needs profiling]` (GPU ms of `Pass 27` and volumetric/atmosphere raymarch shaders, plus their impact on 1% lows in rings and settlements)
- Bottleneck: In Odyssey settlement smoke/fires, dusty asteroid rings, and tenuous planetary atmospheres, layered full-resolution transparent particles and volumetric pixel shaders cause heavy pixel overdraw and ALU/bandwidth bottlenecks that in-game settings do not fix `[HYPOTHESIS: needs profiling]`.
- Mechanism (capture-gated):
  - Use PIX and RenderDoc in Scene C (dusty asteroid ring) and Scene D (atmospheric planet / settlement smoke) to isolate the top 5 most expensive pixel shaders in `Pass 27` and volumetric fog.
  - For raymarch or multi-tap filter shaders costing `>= 0.5 ms`, build opt-in DXBC replacements with fewer steps (for example, 50-65% of vanilla step count plus light blue-noise or IGN step jitter, which EDPE's active temporal upscaler reconstructs cleanly).
  - Store shader hash tables in the format supported by [tools/remap_dxbc_hashes.py](../tools/remap_dxbc_hashes.py) for quick updates after Frontier patches.
- EDPE pipeline compatibility:
  - Upscalers: pairs well with DLSS, FSR, XeSS, DittoSR, and TAAv2, because temporal reconstruction smooths the stochastic jitter from reduced step counts.
  - `MotionPass`, `Preserve Native UI`, and FG: does not touch `DSV #2`, `Pass 35` HUD, or `UiLayer`.
- Platform compatibility: Windows and Linux/Proton (strictly gated on `tests/check_linux_shaders.py --vkd3d`).
- Fail-open strategy: Strictly opt-in (`[GameOptimizations]`). Validates shader hash plus SRV/CB counts and types; any mismatch falls back to the vanilla Cobra DXBC with a one-time `edpe.log` entry.
- Verification protocol:
  - Scene: Scene C (dusty asteroid ring) and Scene D (atmospheric planet / settlement smoke).
  - Tools: PIX (Windows), `GpuProfileZone` / RGP (Linux), RenderDoc (DXBC disassembly), `tests/check_linux_shaders.py`.
  - Metrics: target shader GPU ms, total GPU frametime, visual A/B inspection for banding or noise under active DLSS/FSR/TAAv2.
  - `GO / NO-GO`: `GO` if the baseline shader costs `>= 0.5 ms`, the replacement cuts pass time by `>= 30%` with no obvious visual degradation at 100% zoom, and `--vkd3d` passes. Otherwise `NO-GO`.

## 6. Tier 3: deep engine and research gates

These items have high upside, but each requires a dedicated research pass (Ghidra, RenderDoc, or PIX) before writing production code.

### `CULL-01`: Extending `edpe::station_opt` (`AdmissionStore` / `rigVeto`) to Station Concourse, Odyssey settlement interiors, and planetary bases

- Domain: Scene culling and visibility | Layer: `Cobra` | Status: `RESEARCH_GATE`
- Evidence: `[VERIFIED: src/station_opt.cpp, src/station_opt_hooks.h, docs/runtime_rva_resolver_design.md]` (8 Cobra hooks run stably in sealed hangars on builds `337337/337574/337764`; `src/station_opt.cpp` already enables on-foot D16 sun-shadow skip in sun-off Concourse and runs read-only `ConcourseDiagState` / `ConcoursePrefixCensus` diagnostics) / `[HYPOTHESIS: needs profiling]` (Cobra zone/portal structure for geometry admission culling in Concourse and settlement interiors)
- Bottleneck: Even when the player stands inside a closed Odyssey settlement building (Power Building, Command Center) or Station Concourse, Cobra often keeps submitting large portions of exterior geometry, terrain, and distant scene nodes, loading both CPU traversal and the GPU `[HYPOTHESIS: needs profiling]`.
- Mechanism and research gate:
  1. Prerequisite: ship [Runtime .pdata RVA Resolver](runtime_rva_resolver_design.md) first so adding Cobra hooks does not multiply patch maintenance work.
  2. Ghidra and `Status.json` / `AdmissionStore` study: verify whether admission records (`record + 0x208` `viewMask`, `node + 0x00` node names, `rig + 0x3A8`) carry reliable markers for settlement interiors and Concourse, and figure out how to handle Concourse windows. Unlike a sealed hangar, the Concourse looks out into the docking bay through panoramic glass, so blind box culling would blank out the window view; a portal or frustum gate is needed.
  3. Strict ToS/gameplay rule: never cull NPCs, players, interactive objects, grenades/projectiles, or any geometry that affects combat visibility.
- EDPE pipeline compatibility: Compatible with Upscalers, `MotionPass`, `UiLayer`, and FG (culling happens before D3D11 submission, matching `station_opt`).
- Platform compatibility: Windows and Linux/Proton (`EliteDangerous64.exe` has an identical PE32+ image under Wine `[VERIFIED: docs/runtime_rva_resolver_design.md §6]`).
- Fail-open strategy: Gate-first checks, `uniqueness == 1` via `rva_resolver`, `isValidUserPtr`, `SehFaultGuard` circuit breaker (immediate disarm on first fault or uncertain zone state), and an opt-in `edpe.ini` toggle.
- Verification protocol:
  - Scene: Scene A (Station Concourse by the window and in the corridor) and Scene B (inside a powered settlement building).
  - Tools: Ghidra and [tools/findedpeoffsets.java](../tools/findedpeoffsets.java), RenderDoc (before/after draw counts), PresentMon / `F7` HUD.
  - Metrics: culled draws/frame, CPU/GPU FPS gain, 0 window popping glitches, 0 missing NPCs or interior walls.
  - `GO / NO-GO`: `GO` if a deterministic seal/portal marker is confirmed with zero false culling of window-visible geometry or NPCs, and target interiors gain `>= 10%` FPS. Otherwise `NO-GO`.

### `CULL-02`: Instancing and LOD pipeline audit for asteroid rings and planetary scatter

- Domain: Scene culling and geometry | Layer: `D3D11` / `Cobra` | Status: `RESEARCH_GATE`
- Evidence: `[HYPOTHESIS: needs profiling]` (submission path, whether GPU-driven `DrawIndexedInstancedIndirect` or CPU instancing, is not yet captured in repository `.rdc` files)
- Bottleneck: Asteroid rings (RES/hotspots) and Odyssey planetary scatter (rocks, flora) place heavy load on draw calls, vertex shaders, and shadow cascades `[HYPOTHESIS: needs profiling]`.
- Mechanism and research gate: Capture RenderDoc and PIX in Scene C (asteroid ring) and Scene D (dense planetary scatter) to measure: (a) how much GPU and CPU time scatter and asteroids consume in the G-Buffer and `Pass 06`; (b) whether small decorative rocks can be safely culled only from distant `Pass 06` shadow draws without touching visible geometry or collisions.
- EDPE pipeline compatibility: If scoped strictly to small decorative scatter shadows, it will not break `DSV #2`, `MotionPass`, Upscalers, `UiLayer`, or FG.
- Platform compatibility: Windows and Linux/Proton.
- Fail-open strategy: Opt-in; automatic bypass if buffer or shader signatures do not match.
- Verification protocol:
  - Scene: Scene C (asteroid ring) and Scene D (planetary surface).
  - Tools: RenderDoc, PIX, PresentMon.
  - Metrics: GPU ms and draw/instance counts for scatter and asteroids in the G-Buffer and `Pass 06`.
  - `GO / NO-GO`: `GO` if scatter/rings cost `>= 1.0 ms` GPU or `>= 25%` of `Pass 06` draws and a deterministic way exists to filter purely decorative shadows without popping large asteroids or props. Otherwise `NO-GO`.

### `ENG-01`: Live runtime render-scale switching without restart (bypassing `0.5f` clamp) and Dynamic Resolution Scaling (DRS) foundation

- Domain: Engine / upscaling pipeline | Layer: `Cobra` + `D3D11` | Status: `RESEARCH_GATE`
- Evidence: `[VERIFIED: PLAN.md §3 Phase 10, src/config.h, src/config.c, src/dxgi_proxy.cpp, docs/runtime_rva_resolver_design.md]` (EDPE currently syncs `<SSAAMultiplier>` via `Custom.*.fxcfg` in [src/config.h](../src/config.h) and [src/config.c](../src/config.c), with logging in [src/dxgi_proxy.cpp](../src/dxgi_proxy.cpp)) / `[HYPOTHESIS: needs profiling]` (exact location of Cobra's `0.5f` lower clamp and whether changing internal scale at runtime leaks memory or crashes `ResizeBuffers`)
- Bottleneck: Players cannot switch upscale quality (`Quality`, `Balanced`, `Performance`, `Ultra Performance` below 0.5x) on the fly without restarting the game. Without runtime scale switching, EDPE also cannot offer Dynamic Resolution Scaling (DRS) to hold 60/120 FPS when moving from space into a powered Odyssey settlement `[INFERRED: Phase 10 architecture]`.
- Mechanism and research gate:
  - Finish the Ghidra study of `EliteDangerous64.exe`'s render-scale apply routine (after `edpe::rva_resolver` is in place) and check two things: (1) whether relaxing the `0.5f` floor (down to `0.333f` for `Ultra Performance`) is safe; (2) whether Cobra rebuilds the G-Buffer and DSV cleanly without VRAM leaks at runtime, and whether `ContextCensus`, `MotionPass`, `UiLayer`, and `D3D11D3D12Bridge` pick up the new `renderW x renderH` without a black screen.
- EDPE pipeline compatibility: Requires synchronized upscaler history resets (DLSS, FSR, XeSS, DittoSR, TAAv2), `MotionPass` rebuild, and `FgRuntime` (`D3D11D3D12Bridge`) handling of input-resolution changes. `Preserve Native UI` (`UiLayer`) continues rendering at native display resolution.
- Platform compatibility: Windows and Linux/Proton (requires full `edpe::rva_resolver` support).
- Fail-open strategy: If RVA resolution does not return a unique match (`matches != 1`) or target recreation fails, fall back cleanly to the current `Custom.*.fxcfg` sync path.
- Verification protocol:
  - Scene: Scene A (hangar) and Scene B (settlement), 10 consecutive scale switches (`1.0x`, `0.67x`, `0.50x`, `0.33x`, `1.0x`) across DLSS, FSR 3.1.2/4.1.2, XeSS 3, TAAv2, and FG.
  - Tools: Ghidra, D3D11 Debug Layer, PIX / `DXVK_HUD=memory` (VRAM leak check across switches), `edpe.log`.
  - Metrics: 0 crashes, 0 VRAM leaks after 10 switches, switch time `< 250 ms`.
  - `GO / NO-GO`: `GO` if runtime scale changes pass 10/10 iterations with zero VRAM leaks, zero `MotionPass`/`UiLayer` artifacts, and zero FG crashes. Otherwise `NO-GO`.

### `MEM-02`: 8 GB GPU VRAM pressure audit (Upscaler + FG + `UiLayer`) and intermediate buffer aliasing

- Domain: Memory and VRAM management | Layer: `D3D11/12` | Status: `RESEARCH_GATE`
- Evidence: `[VERIFIED: docs/v0.8.2-optimizations.md §3.3]` (Wave 2 already cut 350-600+ MB of idle VRAM via lazy `sharedUi_` and `WeaponMotionTracker` allocation plus `releaseResources()`) / `[HYPOTHESIS: needs profiling]` (remaining combined VRAM peak under `Ultra + FSR 4 / XeSS 3 + FG + UiLayer + WeaponMotionTracker 64 MiB SO`)
- Bottleneck: On 8 GB GPUs, Odyssey Ultra textures combined with the 4-slot D3D11/D3D12 shared texture ring, three native `UiLayer` textures, and the 64 MiB `WeaponMotionTracker` SO pool can push close to the WDDM/DXVK budget and cause thrashing `[INFERRED: footprint estimates in docs/v0.8.2-optimizations.md]`.
- Mechanism and research gate:
  - Run a full per-object VRAM census of all EDPE allocations at 1440p and 4K via PIX Memory Profiler and `DXVK_HUD=memory`.
  - Evaluate three options: (1) shrinking or dynamically growing the `WeaponMotionTracker` SO pool ([src/weapon_motion.cpp](../src/weapon_motion.cpp)) instead of holding a fixed peak in scenes without NPCs; (2) trimming `sharedUi_` or intermediate ring depth where it does not raise `cpuWaitCount() > 0`; (3) testing how Cobra responds to `IDXGIAdapter3::QueryVideoMemoryInfo` (`PLAT-01`) on both Windows and Proton.
- EDPE pipeline compatibility: Improves stability across all Upscalers (DLSS, FSR, XeSS, DittoSR, TAAv2), `MotionPass` (dynamic `WeaponMotionTracker` SO pool with overflow fallback), FG, and `UiLayer` on 8 GB cards.
- Platform compatibility: Windows and Linux/Proton.
- Fail-open strategy: Conservative memory profile (opt-in or automatic on `<= 8 GB` GPUs) that expands back to the standard pool on overflow.
- Verification protocol:
  - Scene: Scene E (30 min: station, supercruise, powered settlement) on an 8 GB GPU at 1440p Ultra + SR + FG.
  - Tools: PIX Memory Profiler (Windows), `DXVK_HUD=memory` (Linux), `F7` HUD VRAM telemetry, PresentMon.
  - Metrics: peak EDPE VRAM (MB), WDDM/DXVK eviction count, 0.1% low.
  - `GO / NO-GO`: `GO` if the audit finds `>= 100 MB` of safely reducible or aliasable VRAM at 1440p with no rise in `cpuWaitCount()` or GPU frametime. Otherwise `NO-GO`.

### `VIS-03`: Orbit-line shader fix (AMD RDNA2/3 and analytic AA)

- Domain: GPU shading / visual fixes | Layer: `DXBC` | Status: `RESEARCH_GATE`
- Evidence: `[INFERRED: docs/elite_dangerous_optimization_roadmap.md §4.1 VIS-03]` / `[HYPOTHESIS: needs profiling]` (exact VS/PS DXBC hashes and `LINELIST` vs expanded-quad topology are not yet in a captured `.rdc`)
- Bottleneck / Defect: Orbit lines and exclusion zones in supercruise alias at 1 px on all GPUs and intermittently break or clip on AMD RDNA2/3 `[INFERRED: docs/elite_dangerous_optimization_roadmap.md]`.
- Mechanism: Capture `gameplay_supercruise.rdc`, check the draw topology (`LINELIST`/`LINESTRIP` vs quad ribbons), and replace the matching DXBC shader (adding `fwidth` smoothstep AA if quads, or an AMD-only fix if hardware 1 px lines).
- EDPE pipeline compatibility: Must not disturb `UiLayer` or `MotionPass`; compatible with all Upscalers and FG.
- Platform compatibility: Windows and Linux/Proton (`--vkd3d`).
- Fail-open strategy: `[Quality] FixOrbitLines=1` with fallback to the vanilla shader on hash or signature mismatch.
- Verification protocol:
  - Scene: Scene E (supercruise near a planet with orbit lines enabled).
  - Tools: RenderDoc (`gameplay_supercruise.rdc`), `tests/check_linux_shaders.py --vkd3d`, visual check on NVIDIA and AMD (Windows and RADV).
  - Metrics: intact orbit lines, 0 `UiLayer` artifacts, 0 `--vkd3d` errors.
  - `GO / NO-GO`: `GO` once hashes and topology are verified in `gameplay_supercruise.rdc` and tested on AMD RDNA2/3. Otherwise `NO-GO`.

### `PRES-03`: Optional 10-bit SDR (`R10G10B10A2_UNORM`) swapchain on top of `PRES-01`

- Domain: Presentation and color precision | Layer: `DXGI` + `D3D11` | Status: `RESEARCH_GATE`
- Evidence: `[VERIFIED: docs/renderdoc-pipeline-analysis.md]` (Cobra uses `R8G8B8A8_UNORM` for `Tex#6879` and swapchain `Tex#44`) / `[HYPOTHESIS: needs profiling]` (`Tex#6879` descriptor uniqueness at `CreateTexture2D` and whether `UiLayer`, ImGui, or Pass 54 rely on 8-bit destination alpha)
- Bottleneck / Defect: 8-bit output limits gradient precision on 10-bit SDR and OLED monitors even with dithering (`src/tonemap_dither.h`) `[INFERRED: docs/elite_dangerous_optimization_roadmap.md §4.3 PRES-03]`.
- Mechanism: With `PRES-01` (Flip Model) already implemented on `master`, add opt-in `[Presentation] TenBitOutput=0|1` gated on `IDXGIOutput6::GetDesc1().BitsPerColor >= 10` (queried via `MonitorFromWindow` + `EnumOutputs` before swapchain creation), promoting `Tex#6879` (or compositing from `s_clean_hdr_scene_texture`) and converting via `LinearBlitPass` if FG is toggled on at runtime.
- EDPE pipeline compatibility: Upscalers (DLSS, FSR, XeSS, DittoSR, TAAv2) and `MotionPass` are untouched because `PRES-03` operates at `Pass 52`/`Present`. Requires auditing `UiLayer`, ImGui, and `Pass 54` blend states for `DEST_ALPHA` (`R10G10B10A2` has only 2 alpha bits) plus `LinearBlitPass` fallback for FG.
- Platform compatibility: Strictly `[Windows-Only]` (`!isRunningUnderWine()`).
- Fail-open strategy: Default `0`; falls back automatically to `R8G8B8A8_UNORM` on 8-bit displays or if `CreateSwapChain` fails.
- Verification protocol:
  - Scene: Scene E (dark nebula and planetary atmosphere limb on a 10-bit monitor).
  - Tools: RenderDoc (confirm 10-bit end-to-end from Pass 52 to swapchain and audit blend states), live FG toggle test.
  - Metrics: 0 `CopyResource` or blend errors, visible banding reduction, clean FG transition.
  - `GO / NO-GO`: `GO` once RenderDoc confirms zero 2-bit dest-alpha artifacts on top of `PRES-01`. Otherwise `NO-GO`.

## 7. Measurement and profiling playbook

No `[HYPOTHESIS]` candidate moves into implementation without empirical validation under this protocol.

### 7.1 Standardized Elite Dangerous: Odyssey benchmark scenes

| Scene | Location and conditions | Primary load profile | Target candidates |
| :--- | :--- | :--- | :--- |
| Scene A: Station Hangar / Concourse | Orbital station (Coriolis/Orbis): sealed hangar plus Concourse by the panoramic window | Directional CSM (`Pass 06`), `Pass 28-29` Env Probe, `Pass 25-26` Radar, GPU-bound presentation queue | `VIS-02`, `GPU-03`, `FG-01`, `CULL-01`, `ENG-01`, Phase 17 |
| Scene B: Powered On-Foot Settlement | Powered Odyssey surface settlement at night or dusk with active spotlights and NPCs | Worst-case CPU draw calls (2,500-5,000+), Spot Shadows, SSAO (`Pass 14-16`), Deferred Lighting (`Pass 23-24`), Bloom (`Pass 36-45`) | `GPU-01`, `GPU-02`, `CPU-01`, `GPU-05`, `CULL-01`, `FG-01` |
| Scene C: Asteroid Ring (RES) | Dense planetary ring with dust/fog and direct sunlight | Instanced geometry/LOD, `Pass 27` transparent overdraw, shadow casters | `GPU-06`, `CULL-02` |
| Scene D: Planetary Surface (Atmosphere) | Low flight and landing on a thin-atmosphere planet with dense scatter | Atmospheric raymarching, planetary scatter, far shadow cascade (`Pass 06` Cascade 2) | `VIS-02`, `GPU-05`, `GPU-06`, `CULL-02` |
| Scene E: Supercruise and Orbital Glide Transition | Supercruise jump, pass by dark nebula and orbit lines, orbital glide, and settlement landing (15-30 min) | Asset streaming, `Create*`/staging/upload stalls, 8 GB VRAM over-commit, orbit lines, 8-bit banding | `MEM-01` (`GPU-04`), `MEM-02`, `PLAT-04` (`PLAT-01`/`PLAT-02`), `VIS-03`, `PRES-03` |

### 7.2 Data collection workflow and tools

1. Baseline FPS and frame pacing (PresentMon / CapFrameX):
   - Duration: `60 s` (Scenes A-D) or `15-30 min` (Scene E), fixed camera or route, 30 s warmup.
   - Record: `Avg FPS`, `1% Low`, `0.1% Low`, `p99 MsBetweenPresents`, `PresentMode`, `RenderQueue`, `MsUntilDisplayed` / `ClickToPhoton`.
2. Per-pass GPU timings (Microsoft PIX / AMD RGP / Nsight / `GpuProfileZone`):
   - On Windows, use Microsoft PIX for hardware GPU ms per pass (`Pass 06`, `07-08`, `14-16`, `23-24`, `25-26`, `28-29`, `36-45`).
   - On Linux/Proton, use AMD RGP, NVIDIA Nsight Graphics, or EDPE's built-in `GpuProfileZone` (`[Debug] EnableProfiler=1` logged to `edpe.log`). Never use RenderDoc replay timings to rank GPU ms.
3. Frame, resource, and shader inspection (RenderDoc with FG disabled):
   - Windows: launch with FG Off and `FSR 3.1.2` or `TAAv2` (`[RenderDoc] EnableAnnotations=1`, `[Overlay] DEV=1`), since NGX and D3D12 FG are automatically bypassed under `renderdoc.dll` `[VERIFIED: docs/linux-proton-and-renderdoc-research.md §3.2]`.
   - Linux/Proton: `WINEDLLOVERRIDES="dxgi=n,b" ENABLE_VULKAN_RENDERDOC_CAPTURE=1 DXVK_DEBUG=markers %command%` (`DXVK_ASYNC=0` for complete pipeline capture).
4. CPU profiling and hook overhead (ETW/WPA, `EDPE PROFILE_SUB`, `hookbench`):
   - Enable `[Debug] EnableProfiler=1` in `edpe.ini` to collect 120-frame medians, p95, and max per subzone (`map`, `om`, `draw`, `wmCap`, `defVp`, `upscaleHook`).
   - For lock contention, kernel waits, and D3D11 driver overhead, capture a 15-second ETW trace (WPR `CPU` + `DirectX`) and inspect it in Windows Performance Analyzer (WPA).
   - For isolated vtable/detour microbenchmarks, run `hookbench` (from branch `feat/hookbench` once merged to `master`).
5. Mandatory automated checks before opening a PR:
   - `ctest --test-dir build-ninja --output-on-failure`
   - `python3 tests/check_linux_shaders.py` (and `--vkd3d` in Linux CI) for any HLSL or DXBC changes.

### 7.3 Before/after benchmark record template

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

### 7.4 Scene B PIX Gate (`GPU-01`) & `GPU-02` Counter Capture Protocol

Use this checklist on a live Windows 10/11 machine running *Elite Dangerous: Odyssey* (`4.5.x`) to establish the empirical `GO / NO-GO` gates for `GPU-01` (`>= 0.5 ms` hardware GPU pass time) and `GPU-02` Phase 2 (`>= 15%` redundant bind rate):

1. **EDPE config (`edpe.ini`):** set `[Overlay] EnableProfiler=1`, `[Overlay] DEV=1`, `[FrameGeneration] Backend=0` (FG Off), and desired upscaler (`Native` or `DLAA/FSR` at `1440p Ultra`).
2. **Scene B position:** stand in a powered Odyssey surface settlement at night or dusk with active floodlights/spotlights and patrolling NPCs; hold camera steady for `>= 300` frames (`~5 s` at 60 FPS) so `EDPE PROFILE_SUB (300f GPU-02)` flushes to `edpe.log`.
3. **Built-in `GPU-01` hardware timer & universal DXBC/ASM dumper (no PIX/Nsight required):** with `DEV=1` and `EnableProfiler=1`, EDPE automatically runs an unclipped `ID3D11Query` (`D3D11_QUERY_TIMESTAMP`) pass profiler (`kMaxSpans=1024`, `kMaxTimestamps=2048`, `kMaxShaders=256`, `kTopShaderCount=12`) over 300-frame windows and logs `EDPE PROFILE_SUB (300f GPU-01)` (named Cobra buckets), `EDPE PROFILE_SUB (300f GPU-01 TOP)` (top 6 heaviest `CS`/`RTV`/`DSV` pass signatures in ms), and `EDPE PROFILE_SUB (300f GPU-01 SHADERS)` (top 12 PS/CS shader hashes inside `DefLight`, `SSAO`, and `OthCS`) directly to `edpe.log`. Setting `[Overlay] DumpShaders` (`all`/`*`/`1`, `ps`, `cs`, `vs`, `targets`, or comma-separated hex hashes) with `DEV=1` dumps deduplicated `.dxbc` and `D3DDisassemble` `.asm` files into `edpe_shaders/`.
4. **Record hardware GPU ms per pass and `GPU-02` bind percentages below:**

| Target Pass / Sub-Flag (`300f` concourse, RTX 3060 1440p DLAA) | Cobra Pass Range | Measured GPU ms | Gate (`>= 0.5 ms`) | Verdict (`GO` / `NO-GO`) |
| :--- | :--- | :--- | :--- | :--- |
| `FastBloom` (Kawase Bloom) | `Pass 36-45` | `0.08–0.10 ms` | `>= 0.50 ms` | `NO-GO` |
| `FastSsao` (SSAO) | `Pass 14-16` | `0.73–0.76 ms` (`~1.05 ms` w/ full-res `R8` resolve) | `>= 0.50 ms` | **`GO`** |
| `FastShadowFilter` (Shadow Filter) | `Pass 07-08` | `0.11–0.14 ms` | `>= 0.50 ms` | `NO-GO` |
| `Clustered Deferred Lighting` | `Pass 23-24` | `9.06–9.50 ms` (~48% of Cobra GPU frame) | `>= 0.50 ms` | **`GO`** (primary target) |
| `EnvProbe / Radar` (`GPU-03`) | `Pass 25-29` | `0.07–0.14 ms` | `>= 0.50 ms` | `NO-GO` |
| `SpotShadowAtlasScale` (Spot-Shadow Atlas) | Local Spot Shadows (`256/512 D16`) | `0.02–0.03 ms` steady (`0.08 ms` entry peak) | `>= 0.50 ms` | `NO-GO` |

| `GPU-02` State-Bind Slot (`300f` window in `edpe.log`, RTX 3060 1440p concourse) | Redundant / Total | Redundant % | Gate (`>= 15%`) | Phase 2 Filtering Verdict |
| :--- | :--- | :--- | :--- | :--- |
| `PSSetShader` | `0 / 412,959–562,630` | `0.0%` | `>= 15.0%` | `NO-GO` (Cobra already filters) |
| `RSSetState` | `0 / 25,130–36,185` | `0.0%` | `>= 15.0%` | `NO-GO` (Cobra already filters) |
| `OMSetBlendState` | `0 / 63,711–81,838` | `0.0%` | `>= 15.0%` | `NO-GO` (Cobra already filters) |
| `PSSetSamplers` (post-remap) | `315,072–413,245 / 336,898–438,781` | `93.5%–94.7%` | `>= 15.0%` | **`GO`** (`[Optimizations] StateFilter=1`, ~1,170–1,380 calls/frame) |

#### Live Shader-Level A/B Benchmark Record (`GPU-01`, `PID 10996`, 2026-12-19)

- Setup: Windows 11 (Build 26300), i7-10700K, RTX 3060 12 GB (driver `617.14`), 2560×1440 Native DLAA (Preset K, LDR), Flip Model (`buffers=2, tearing=1`), `StateFilter=1` (`93.1%–94.3%` `PSSamp` filtered), stationary Station Concourse (`rDist=0.0000`, `deg=0.00`, 300-frame windows).
- Validation: `ctest --test-dir build-ninja -R "shader_dump_targets|shader_opt"` (`2/2` passed, D3DCompile SM 5.0 clean), live compilation of all 4 shaders clean, user visual inspection confirmed zero artifacts.

| Shader / Pass | Baseline (All OFF, `25117–26317`) | 3 ON + IBL OFF (`28417–30217`) | All 4 ON (`30517–30817`, `32917–33217`) | Delta (A → C) | Verdict |
| :--- | :--- | :--- | :--- | :--- | :--- |
| **`frame` (GPU total)** | `18.86–18.95 ms` | `18.11–18.37 ms` | **`17.95–18.08 ms`** | **`~-0.9 ms`** | **`GO`** |
| **`DefLight` (full pass)** | `9.09–9.19 ms` | `8.54–8.59 ms` | **`8.25–8.31 ms`** | **`-0.86 ms`** | **`GO`** |
| **`SSAO` (full pass)** | `0.73–0.74 ms` | `0.58–0.60 ms` | **`0.58–0.59 ms`** | **`-0.15 ms`** | **`GO`** |
| `DefLight/CS` ClusteredIbl (`0x5998146D464F5C0E`) | `1.63–1.64 ms` | `1.64–1.66 ms` | **`1.30–1.31 ms`** | **`-0.34 ms` (`-20.6%`)** | **`GO`** (`FastClusteredIbl`) |
| `DefLight/PS` VolumetricSpot (`0xA06033D8A3015744`) | `1.04–1.06 ms` | `0.61–0.62 ms` | **`0.61–0.62 ms`** | **`-0.44 ms` (`-41.9%`)** | **`GO`** (`FastVolumetricSpots`) |
| `SSAO/CS` Deinterleaved (`0x9347F8FC2DCE0248`) | `0.56–0.58 ms` | `0.41–0.43 ms` | **`0.42–0.43 ms`** | **`-0.15 ms` (`-26.3%`)** | **`GO`** (`FastSsao`) |
| `DefLight/PS` TubeLight (`0x2DB678B6B558B604`) | `1.66–1.68 ms` | `1.55–1.57 ms` | **`1.55–1.57 ms`** | **`-0.11 ms` (`-6.6%`)** | **`GO`** (`DeferredLightCulling`) |
| `DefLight/PS` ShadowedSpot (`0x1A53D2791C12CE92`) | `0.95 ms` | `0.96 ms` | `0.96 ms` | `0.00 ms` (dropped; prior `discard` regressed `+0.04 ms`) | `NO-GO` (removed) |
| `DefLight/PS` ShadowedRect (`0xD3891373E13BAD40`) | `0.90 ms` | `0.90 ms` | `0.90 ms` | `0.00 ms` (dropped; prior `discard` regressed `+0.07 ms`) | `NO-GO` (removed) |

## 8. Rejected, low-ROI, and out-of-scope approaches (kill-list)

These approaches were evaluated and ruled out so engineering effort is not repeated on them:

| Rejected approach | Reason for `NO-GO` | Source / evidence |
| :--- | :--- | :--- |
| Global `D3D11On12` wrapper for the entire Cobra pipeline | Adds heavy CPU and driver translation overhead, breaks DXVK/Proton compatibility, and loses to the targeted `D3D11D3D12Bridge` plus native D3D11 Flip Model (`PRES-01`). | `[VERIFIED: docs/elite_dangerous_optimization_roadmap.md §5, docs/phase-17-low-latency-framework-research.md]` |
| Heuristic `DrawIndexed` culling by `indexCount` or bounding size in the D3D11 proxy | Walls, doors, and large occluders often have low triangle counts; culling by `indexCount` causes light leaking and geometry popping. Safe culling requires engine admission hooks (as in `station_opt`). | `[VERIFIED: docs/elite_dangerous_optimization_roadmap.md §5]` |
| Filtering `ClearRenderTargetView` / `ClearDepthStencilView` | Requires flawless tracking of every write via aliased views, UAVs, `Copy*`, `Resolve`, `GenerateMips`, and Flip-Model `Present`. One missed dirty state corrupts the frame for tiny ROI. | `[VERIFIED: docs/elite_dangerous_optimization_roadmap.md §5]` |
| Unconditional blocking or faking of `D3D11_MAP_READ` on game buffers | Returning stale or dummy data breaks CPU readbacks (occlusion queries, screenshots, internal logic). Only profiling and zero-collision `UpdateSubresource*` promotion (`MEM-01`/`GPU-04`) are allowed. | `[VERIFIED: docs/elite_dangerous_optimization_roadmap.md §5]` |
| NVIDIA DLSS-RR / AMD FSR Ray Regeneration / NRD / OIDN | Ray-tracing denoisers make no sense for Cobra's pure-raster D3D11 engine without DXR and require pre-lighting demodulated signals. | `[VERIFIED: PLAN.md §4 Phase 18, docs/phase-18-nvidia-dlss-rr-research.md]` |
| Skipping `OutDepth` (`EDPE_CanonicalDepth`) in `MotionPass` for FSR 4 / XeSS / FG | Regression trap: without `R32_FLOAT` `OutDepth`, FSR 4, XeSS, and FG lose the `CopyResource` fast path and trigger a separate 12 B/px depth-extract compute pass. Safe only for `BasicTaa` with `FG=Off`. | `[VERIFIED: docs/v0.8.2-optimizations.md §2 #3]` |
| Optimizing NPC AI, navmesh, physics, networking, or P2P instancing in `EliteDangerous64.exe` | Outside rendering scope, unreachable from D3D11, and carries unacceptable crash, desync, and ToS/anti-cheat risk. | `[VERIFIED: PLAN.md §1, docs/elite_dangerous_optimization_roadmap.md §5]` |
| Patching proprietary vendor DLLs (`sl.interposer.dll`) or reverse-chaining through `dinput8.dll` / ASI Loader | Conflicts with `src/input_hook.cpp` (`DINPUT8.dll`), breaks the early DXGI factory hook (`PRES-01`), breaks simple `WINEDLLOVERRIDES="dxgi=n,b"` on Proton, and brings legal/stability risks. | `[VERIFIED: docs/phase-19-mod-compatibility-research.md]` |
| Unconditional shader-hash patches without fail-open and signature validation | Break whenever Frontier recompiles `.arc` archives. Every DXBC replacement must validate its signature and fall back quietly to the vanilla shader. | `[VERIFIED: docs/elite_dangerous_optimization_roadmap.md §5]` |
| Per-pixel `discard` culling on `DefLight/PS` ShadowedSpot (`0x1A53D2791C12CE92`) and ShadowedRect (`0xD3891373E13BAD40`) | Empirically regressed in live `GPU-01` A/B (`+0.04 ms` and `+0.07 ms`) because `discard` broke early-Z / warp coherence on already-screen-bounded light volumes. Removed on `feat/optimizations`. | `[VERIFIED: PID 14924 & PID 10996 edpe.log]` |
| Optimizing `OthCS/CS 0x6FE04AF836BB1DBA`, `FastBloom`, `FastShadowFilter`, `SpotShadowAtlasScale`, and concourse `EnvProbe/Radar` | `FastBloom` (`0.08–0.10 ms`), `FastShadowFilter` (`0.11–0.14 ms`), `SpotShadowAtlasScale` (`0.02–0.03 ms` steady), and concourse `EnvProbe/Radar` (`0.07–0.14 ms`) all fell far below the `>= 0.50 ms` `GPU-01` gate; `OthCS 0x6FE04AF836BB1DBA` is a dense compute pass with no safe approximation. | `[VERIFIED: PID 10996 edpe.log, §7.4]` |
| Redundant bind filtering for `PSSetShader`, `RSSetState`, and `OMSetBlendState` (`GPU-02`) | Measured `0.0%` redundant binds across 300-frame concourse windows (`412k–562k` PS, `25k–36k` RS, `63k–81k` BS calls) because Cobra already filters these slots internally. Only `PSSetSamplers` (`92.7%–94.7%` redundant) passed the gate. | `[VERIFIED: edpe.log, §7.4]` |
