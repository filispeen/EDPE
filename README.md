<div align="center">

# EDPE<br><sub>(Elite Dangerous Performance Enhanced)</sub>

![GitHub Actions Workflow Status](https://img.shields.io/github/actions/workflow/status/filispeen/EDPE/CI.yml?style=for-the-badge&color=rgba(0%2C%20143%2C%200%2C%200.8))
[![Tests](https://img.shields.io/badge/tests-69%2F69%20Passing-brightgreen.svg?style=for-the-badge&color=rgba(0%2C%20143%2C%200%2C%200.8))]()
[![Tests](https://img.shields.io/badge/tests-69%2F69%20Passing-brightgreen.svg?style=for-the-badge&color=rgba(0%2C%20143%2C%200%2C%200.8))]()

![GitHub Release](https://img.shields.io/github/v/release/filispeen/EDPE?include_prereleases&filter=EDPE%20v*&display_name=release&style=for-the-badge)
![GitHub Downloads (all assets, all releases)](https://img.shields.io/github/downloads/filispeen/EDPE/total?style=for-the-badge&color=rgba(44%2C%2096%2C%20171%2C%200.8))

[![Status](https://img.shields.io/badge/status-in%20development-yellow.svg?style=for-the-badge)](STATUS.md)
[![Platforms](https://img.shields.io/badge/platforms-Windows%20|%20LINUX-blue.svg?style=for-the-badge)](#installation)

[![Discord](https://img.shields.io/badge/Discord-Join-5865F2?logo=discord&logoColor=white&style=for-the-badge)](https://discord.gg/KxDBRcKwMK)
[![Support Elite Dangerous Performance Enhanced](https://img.shields.io/badge/Donate-donatr.ee-6C5CE7?style=for-the-badge)](https://donatr.ee/filispeen)

</div>

EDPE is a `dxgi.dll` proxy for the 2D Direct3D 11 renderer in Elite Dangerous (Cobra engine). It intercepts DXGI and Direct3D 11 calls to add temporal anti-aliasing, Super Resolution upscaling, native-resolution HUD preservation, Frame Generation, and low-latency frame pacing without modifying game binaries, gameplay, or network code.

## Current status (`v0.10.0`, Phases 15-17.5 and Tier 1-2 optimizations)

As of December 2026, the working pipeline covers:
As of December 2026, the working pipeline covers:

* **DXGI / D3D11 proxy, hot-path hardening & StationOpt:** `dxgi.dll` forwards system DXGI calls (with optional third-party chaining via `[Proxy] ChainDxgiDll`), hooks `IDXGIFactory::CreateSwapChain`, `IDXGISwapChain::Present`, and `D3D11CreateDevice` / `D3D11CreateDeviceAndSwapChain` via IAT and `LiveCopy` vtable hooks, and writes `edpe.log` on a dedicated background thread. Adaptive constant-buffer `Map(WRITE_DISCARD)` bouncing (`CbMapBounce`) avoids slow CPU reads from DXVK/WC-BAR memory, `ContextShadowState` shadows `VSSetShader` / `OMSetDepthStencilState` to eliminate redundant getter locks, `ShaderCache` persists compiled DXBC blobs in `%LOCALAPPDATA%\EDPE\shader_cache\`, `MotionPass` shaders precompile at build time via `fxc.exe` (`compile_motion_shaders.py`), `SamplerBiasManager` adjusts `MipLODBias` lock-free for Super Resolution (with optional 16x anisotropy), and `gpu_vendor.h` guards against DXVK/Proton vendor-ID spoofing. Build-gated **Optimized Stations** (`station_opt`) culls exterior geometry and skips the D16 sun shadow cascade and deferred sun lighting pass while sealed inside a closed hangar (stations, outposts, fleet carriers), with automatic undock teardown and SEH fault protection.
* **Scene depth & camera tracking:** Reversed-Z scene depth discovery (`DSV #2`, `DXGI_FORMAT_R32G8X24_TYPELESS`, $B=0.025$) and once-per-frame parsing of the 5360-byte (Elite Dangerous 4.5.x builds `337337` / `337574` / `337764`) and legacy 5376-byte (`<= 4.4`) `cb1` scene constant buffers, with a 2nd-order kinematic filter and projection fallback to reject auxiliary eye, mirror, canopy reflection, and sagittal probes.
* **Subpixel projection jitter & multi-source compute motion pipeline:** Halton `(2,3)` projection jitter injected via the upstream Cobra camera hook (`cobra_camera_inject.h`, with fail-open `WriteFaultTracker` and clean unjitter flush) or D3D11 `CB0` fallback (`[Jitter] Mode=auto|d3d11|upstream`), with viewmodel sub-pass coherence and scaled 208-byte `cb0` support. The compute `MotionPass` (`8x8`) outputs `OutMotion` (`R16G16_FLOAT`), canonical `OutDepth` (`R32_FLOAT`), 8-class `OutClass` (`R8_UINT`), and `OutReactive` (`R8_UNORM`), combining rigid camera+depth reprojection, analytical skybox/star rotation at infinity, cockpit stencil `0x80` tile validation (`cs_cockpit_tiles`), D3D11 Stream-Output first-person viewmodel and tightened occluded reversed-Z NPC tracking (`WeaponMotionTracker`), Supercruise planetary tracking (`CelestialMotionTracker`), 3x3 Kabsch SVD rotating starport rigid-body tracking (`StationMotionTracker`), Elite 4.5 shader hashes, and an optional 5-pass sparse coarse-to-fine optical flow pass (`ResidualFlowPass`) for unvectored moving ships, SRVs, and NPCs.
* **Temporal reconstruction backends (`IUpscalerBackend`) & image polish:** Backend-neutral `TemporalFrameInputs` feed NVIDIA DLAA and DLSS Super Resolution (NGX Project ID `48d353f3-d07b-4048-876b-09f8622f5a27`, presets `Auto`, `E`, `J`, `K`, `L`, `M`), AMD FSR 3.1.2 Native AA and Super Resolution (native D3D11 compute with configurable `FsrVelocityFactor`), **AMD FSR 4.1.2** (working in-game on Radeon RX 7000/9000 via `Fsr4Engine` and `D3D11D3D12Bridge`, contributed by **DoctorEvil**), **Intel XeSS 3.0.2** (`IntelXessEngine`, dynamic `libxess.dll` over `D3D11D3D12Bridge`, universal DP4a path + XMX on Intel Arc), **DittoSR 0.7.0** (native D3D11 SM 5.0 4-pass compute temporal upscaler with fused 1x motion and perceptual CAS/RCAS sharpening, MIT-licensed, zero external DLLs), classic single-pass **TAA**, and **Modded TAA (TAAv2)** (`TaaPass`: `cs_taa_prepass` -> quarter-res `cs_taa_patch_div` -> `cs_taa_resolve` + non-feedback instability-aware `PostRCAS`). Paired with standalone post-upscale `SharpenPass`, automatic render-scale detection, `Custom.*.fxcfg` syncing (preserving `<SSAAMultiplier>` on default `Mode=0` while disabling in-game AA/FSR1 for all active upscalers), station light flare temporal stabilization (`flare_stab.h`, [#32](https://github.com/filispeen/EDPE/issues/32)), and **TPDF IGN bloom dithering** before 8-bit output (`tonemap_dither.h`, `[Upscaler] BloomDither=1`).
* **Native-resolution 3-layer UI & cockpit HUD (`UiLayer` & `UiCompositePass`):** Clean pre-HUD scene color goes to the upscaler while cockpit holographic draws redirect live into native-resolution `hdrLayerTex_` (`R16G16B16A16_FLOAT`), `ldrLayerTex_` (`R8G8B8A8_UNORM`), and `multLayerTex_` (`R8G8B8A8_UNORM`) layers with Cobra tonemap re-issue (`T(H)` + black-floor subtraction), 3D hologram shader remapping, supercruise speed bar GS expansion, and post-upscale on-foot helmet visor delta compositing.
* **D3D11-to-D3D12 interop & Frame Generation (`FgRuntime`, `D3D11D3D12Bridge`, `D3D12ProxyPresenter`):** Unified shared `ID3D12Device` across FSR 4, XeSS, and FG with direct `MotionPass` shared UAV writes, shared NT handle transfers, shared fences, and premultiplied `RGBA16F` UI packing (`FgUiPackPass`) to a Flip-model D3D12 child overlay swapchain. Supports **AMD FSR Frame Generation** (verified in-game with `amd_fsr_fg_logic.h` version negotiation, `2x` scaling, `0.08 ms` bridge copy, and automatic menu/loading stand-down) and **NVIDIA Streamline DLSS-G** (capability-gated for RTX 40+ with Reflex/PCL markers, selectable DLSS-G presets `[FrameGeneration] DlssgPreset` defaulting to Preset C, on-foot HUD and skinned viewmodel ghosting fixes, and clean fail-open fallback).
* **Game-side D3D11, shadow & shader optimizations (Tier 1 and Tier 2):** Enabled by default under `[Optimizations]` (and toggleable at runtime in the `DEV=1` `Pipeline & Shader Optimizations` section). Includes four `GPU-01` SM 5.0 shader replacements (`DeferredLightCulling`, `FastVolumetricSpots`, `FastSsao`, `FastClusteredIbl`, saving `-1.01 ms` on `DefLight+SSAO`), `GPU-06` `FastRingVolumetrics` (`-1.54 ms` / `-72%` at 1440p Native DLAA, `-0.80 ms` / `-73%` at 720p) and `FastCockpitGlass`, `GPU-02` `StateFilter` (filters `92.7%` to `94.7%` of redundant `PSSetSamplers` binds, auto-disabled on chained DXGI proxies), `GPU-05` `AmortizeSunShadowC2` (reuses Pass 06 Cascade 2 via `CopyResource` + `SV_Depth` restore when stationary, saving `-0.21` to `-0.30 ms` GPU and about 75% of C2 draws with `0 ms` overhead in flight), `CPU-01` (`Unmap5376` `-68.4%`), `FG-01` (coalesced `waitAllGpuIdle` and `D3D12ProxyPresenter` HWND reuse), and `PLAT-04` (Linux/Proton `[Linux] VramHeadroomMB` headroom reporting and D3D12-to-D3D11 shared texture fallback). Opt-in `VIS-02` `Sun Shadow Precision` (`[Quality] ShadowAtlasPrecision=0|1|2`: 16-bit Vanilla, 24-bit `D24S8`, or 32-bit Float `D32F`) and read-only `DEV=1` `GPU-01`/`GPU-05`/`MEM-01` profiling probes are included as well.
* **Low-Latency Framework & frame pacing (Phases 17.1–17.5):** Single-owner pacing arbiter (`LatencyManager`, zero double-sleep invariant) coordinating native **D3D11 Flip Model** (`PRES-01`, `D3D11FlipModel=1` by default on supported Windows 10 1607+/11 with `ALLOW_TEARING`, auto-bypassed on Wine/Proton and RenderDoc), opt-in borderless **Waitable SwapChain** (`WaitableSwapChain=0` with finite `1000 ms` timeout & 3-timeout watchdog), **`IDXGIDevice1::SetMaximumFrameLatency`** queue cap (`PLAT-03`, `MaxFrameLatencyController`), vendor-neutral **`ILatencyBackend`** (**NVIDIA Reflex D3D11**, FG-coupled **Streamline `sl.reflex`/`sl.pcl`** `InputSample` + live F7 telemetry, **AMD Anti-Lag 2 DX11 & FG-coupled DX12**, and D3D12-only **Intel XeLL** via dynamic `libxell.dll`), asynchronous post-`Present` **Game FPS Limiter** (`FrameLimiter`, `10..500` FPS) with **VRR Auto-Cap** (`VrrAutoCap`), automatic loading/pause/occluded/low-FPS watchdog **Stand-Down**, and `DEV=1` **Reflex Flash Indicator**.
* **UI theming, plugins, social/updates & diagnostics:** Elite 4.5-compatible animated **Loading Screen Mesh Replacer** (`loading_mesh.cpp`), backwards-compatible **Plugin Host** (`PluginHost`, `edpe_plugins/*.dll`, ABI v1 & `EdpeUiApi` v2 with dedicated `Plugins` tab), **Discord Rich Presence** (`discord_rpc.cpp` with `F5` toggles), **Startup Update Checker** (`update_checker.cpp` with themed 7-second popup, `F1` download shortcut, and dual GitHub/Nexus Mods release packaging), DirectInput/`WndProc`/`ClipCursor` input isolation, Wine-safe atomic config writes, SEH crash minidump logging, RenderDoc In-App API & D3D11/D3D12/Vulkan debug markers, tabbed Dear ImGui menu (`F5`, ProggyForever vector font) with 5 appearance presets, custom colors/layouts (`ui_theme.cpp`), quarter-resolution Kawase frosted-glass blur (`UiBlurPass`), Performance Telemetry HUD (`F7`, 120-sample frametime graph, 1% / 0.1% Low FPS, frametime jitter, pacing & driver latency breakdown, NVML GPU/VRAM polling, `Presented FPS (+FG)`), sequential comparison capture (`comparison/`), `DEV=1` developer panels (`Tuning` tab, `TAAv2`, `MotionClassDebugPass`, `FgDebugView`, `Reflex Flash Indicator`, `CameraTrace`, `F9` `jitter_view.log`), and game-update maintenance tools (`docs/game_update_checklist.md`, `tools/findedpeoffsets.java`, `tools/remap_dxbc_hashes.py`).

## Roadmap

| Phase | Milestone | Status | Summary |
|:---:|:---|:---|:---|
| 0-2 | Reconnaissance and resource census | Verified | Tracked D3D11 context calls, swapchain layout (`2560x1440 R8G8B8A8`), MRT bindings, and scene CB lifecycle. |
| 3 | Scene depth extraction | Verified | Confirmed `DSV #2` reversed-Z depth buffer ($B=0.025$) for full-frame geometry. |
| 4 | Camera and projection tracking | Verified | Parsed the 5360/5376-byte dynamic scene CB (Elite 4.5+ and `<= 4.4`) and latched the primary 3D camera once per frame. |
| 5 | Projection jitter injection | Verified | Injected Halton `(2,3)` jitter via upstream Cobra hook or scene CB fallback with fail-open bypass when upscaling is off. |
| 6 | Motion vectors pass | Verified | Multi-source compute `MotionPass` (`OutMotion`/`OutDepth`/`OutClass`/`OutReactive`) with skybox, cockpit, weapon SO, celestial, station, and `ResidualFlowPass`. |
| 7 | Shared temporal input layer | Verified | Implemented backend-neutral `TemporalFrameInputs`, `IUpscalerBackend`, and native D3D11 TAAv2. |
| 8 | NVIDIA DLAA | Verified | Integrated official NGX DLAA at native resolution (~0.3 ms GPU time at 1440p). |
| 9-10 | Render scale and NVIDIA DLSS SR | Verified | Lowered 3D render scale via Cobra `<SSAAMultiplier>` (< 1.0x) with automatic resolution detection and lock-free `MipLODBias`. |
| 11 | AMD FSR 3.1.2 | Verified | Integrated native D3D11 FidelityFX FSR 3.1.2 for both Native AA and Super Resolution. |
| 12 | Native-resolution HUD separation | Verified | Redirected cockpit HUD draws into 3-layer native `UiLayer` with tonemap re-issue and composited native UI over the upscaled scene (`UiCompositePass`). |
| 13 | D3D11/D3D12 interoperability | Verified | Implemented shared NT handle texture/fence bridge (`D3D11D3D12Bridge`) and Flip-model D3D12 child overlay swapchain (`D3D12ProxyPresenter`). |
| 14 | AMD FSR Frame Generation | Verified | Integrated official FidelityFX Frame Generation DX12 via `AmdFsrFgBackend`; verified in-game with UI packing and automatic menu stand-down. |
| 15 | NVIDIA Streamline / DLSS-G | Verified | Integrated official Streamline v2.14.16 (`NvidiaStreamlineFgBackend`, Reflex/PCL/DLSS-G) with hardware capability gating and fail-open fallback. |
| 16 | Intel XeSS, AMD FSR 4 & DittoSR | Verified (Except XMX on Intel ARC) | **AMD FSR 4.1.2** verified in-game via `D3D11D3D12Bridge` ([#27](https://github.com/filispeen/EDPE/issues/27), thanks to **DoctorEvil**); **[DittoSR](https://github.com/Vancete/DittoSR)** implemented natively on D3D11 SM 5.0 (`DittoSrPass`); **Intel XeSS** (`IntelXessEngine`, dynamic `libxess.dll` over `D3D11D3D12Bridge`, XMX on Intel Arc & DP4a everywhere) implemented. |
| 17 | Low-latency, frame pacing & stability | Implemented (`17.1`–`17.5`, Unit-Tested) | `17.1`–`17.5` implemented & unit-tested: D3D11 Flip Model (`PRES-01`), opt-in borderless Waitable SwapChain, `SetMaximumFrameLatency` (`PLAT-03`), `LatencyManager` single-owner arbiter, VRR auto-cap & stand-down, F7 0.1% Low / jitter / latency telemetry, NVAPI Reflex D3D11, Streamline `sl.reflex`/`sl.pcl` InputSample & telemetry, AMD Anti-Lag 2 DX11 & FG-coupled DX12, D3D12-only Intel XeLL (`libxell.dll`), and `DEV=1` bridge/flash diagnostics. |
| 18 | Neural Rendering (DLSS-NR) & G-Buffer Reconstruction | Research (`18.1`–`18.3`) | Phased G-Buffer DXBC audit (`18.1`), cross-vendor D3D11 reactive/specular masking & Specular AA gate (`18.2`), and NVIDIA DLSS-NR (`sl.dlss_nr`, initially loaded from user-staged community libraries until official public SDK ships; DLSS-RR rejected). |
| 19 | Third-party mod compatibility | Prototype | Phased (`19.1`–`19.4`) proxy chaining (`[Proxy] ChainDxgiDll` shipped; `ReShadeDisableLoadingCheck`, cooperative `ChainD3D11Dll`, EDHM Tier-1/`VIS-04` HUD protection, `nvapi64.dll` isolation, Phase 17/FG & Linux/Proton coexistence). |

See [STATUS.md](STATUS.md) for verified test and capture logs, and [PLAN.md](PLAN.md) for the full technical roadmap.

## Architecture

EDPE keeps all Elite Dangerous (Cobra) observation, jitter injection, multi-source motion generation, and native HUD isolation inside a vendor-neutral core. Upscaling SDKs sit behind `IUpscalerBackend` (fed by `TemporalFrameInputs`), and Frame Generation SDKs sit behind `IFrameGenerationBackend` over a shared D3D11/D3D12 interop bridge.

```mermaid
flowchart TD
    Game["Elite Dangerous (Cobra D3D11)"] --> Proxy["dxgi.dll Proxy & Hooks<br/>IAT / LiveCopy VTable Hooks, ChainDxgiDll<br/>CbMapBounce, ContextShadowState, ShaderCache<br/>SamplerBiasManager & StationOpt"]

    Proxy --> Census["ContextCensus & Frame Capture<br/>Reversed-Z Depth (DSV #2) & Stencil<br/>Scene CB Camera Latch (5360/5376B) & Probe Filter<br/>Halton (2,3) Jitter (Upstream Cobra / Scene CB)<br/>3-Layer UiLayer Redirection & LoadingMesh"]
    Proxy --> Swapchain["DxgiObserver & InputHook<br/>Backbuffer, Present & ResizeBuffers<br/>WndProc / DirectInput8 / ClipCursor Isolation"]

    subgraph MotionSub["Multi-Source Motion Pipeline (Compute)"]
        Trackers["Dynamic Object Trackers<br/>WeaponMotionTracker (D3D11 SO 24 MiB)<br/>CelestialMotionTracker (Status.json)<br/>StationMotionTracker (t33 Kabsch SVD)<br/>cs_cockpit_tiles (Stencil 0x80)"]
        MotionCS["MotionPass (8x8 Precompiled FXC)<br/>OutMotion (R16G16F), OutDepth (R32F)<br/>OutClass (R8_UINT), OutReactive (R8_UNORM)"]
        RFlow["ResidualFlowPass (Optional, 5-Pass)<br/>Sparse Coarse-to-Fine Optical Flow"]
        Trackers --> MotionCS --> RFlow
    end

    Census --> Trackers
    Census --> MotionCS

    RFlow --> SharedInputs["TemporalFrameInputs<br/>(Clean Scene, Canonical Depth, Refined MV,<br/>MotionClass, ReactiveMask, Jitter)"]
    Census --> SharedInputs
    Swapchain --> SharedInputs

    subgraph Backends["IUpscalerBackend (Reconstruction)"]
        Nvidia["NVIDIA NGX<br/>(DLAA / DLSS SR)"]
        Amd["AMD FidelityFX<br/>(FSR 3.1.2 D3D11 / FSR 4.1.2 D3D12 Bridge)"]
        Xess["Intel XeSS 3.0.2<br/>(D3D12 Bridge, XMX / DP4a)"]
        Ditto["DittoSR 0.7.0<br/>(Native D3D11 SM 5.0 4-Pass Compute)"]
        Taa["Native D3D11 TAA / TAAv2<br/>(Prepass -> PatchDiv -> Resolve -> PostRCAS)"]
    end

    SharedInputs --> Nvidia
    SharedInputs --> Amd
    SharedInputs --> Xess
    SharedInputs --> Ditto
    SharedInputs --> Taa

    Nvidia --> Post["SharpenPass, FlareStab, TPDF BloomDither<br/>LinearBlitPass & UiCompositePass<br/>3-Layer Native HUD, Tonemap Re-Issue & Visor"]
    Amd --> Post
    Xess --> Post
    Ditto --> Post
    Taa --> Post

    Post --> Overlay["Dear ImGui Menu (F5), Perf HUD (F7), Update Popup (F1)<br/>UiTheme, Kawase Blur (UiBlurPass), Discord RPC & Debug Views"]
    Overlay --> Bridge{"FgRuntime & D3D11D3D12Bridge<br/>Unified Shared D3D12 + Direct Motion UAVs"}

    Bridge -- "Off / Fail-Open" --> Present["IDXGISwapChain::Present<br/>(D3D11 Flip Model / MaxFrameLatency)"]
    Bridge -- "Active" --> FG["IFrameGenerationBackend (D3D12)<br/>AMD FSR FG / NVIDIA Streamline DLSS-G<br/>(D3D12ProxyPresenter Flip-Model Child Swapchain)"]
    FG --> Present
    Present --> Limiter["LatencyManager & FrameLimiter<br/>ILatencyBackend (NVAPI Reflex / Anti-Lag 2 DX11)<br/>VRR Auto-Cap, Stand-Down & Waitable Timer"]
```

### Architectural Boundaries & Fail-Open Guarantees

| Subsystem | Role | Detailed Reference |
|:---|:---|:---|
| **Proxy, Hooks & Optimizations** | Intercepts DXGI/D3D11 creation, `Map`/`Unmap`, `OMSetRenderTargets`, `PSSetSamplers`, and `Present` with `CbMapBounce` WC-BAR buffering, `ContextShadowState`, disk `ShaderCache`, lock-free `SamplerBiasManager`, and build-gated `StationOpt` hangar culling. | [docs/runtime-subsystems-and-config.md](docs/runtime-subsystems-and-config.md) |
| **Motion Pipeline** | Combines rigid camera+depth, skybox rotation, cockpit tiles, Stream-Output viewmodels, Supercruise planets, rotating stations, and optional 5-pass `ResidualFlowPass` into shared `OutMotion`/`OutDepth`/`OutClass`/`OutReactive` textures. | [docs/motion-pipeline-architecture.md](docs/motion-pipeline-architecture.md) |
| **Upscaler Backends** | Evaluates NVIDIA DLAA/DLSS SR, AMD FSR 3.1.2 / 4.1.2, Intel XeSS 3.0.2 (via unified `D3D11D3D12Bridge`), native D3D11 DittoSR 0.7.0, classic TAA, or multi-pass compute TAAv2 from `TemporalFrameInputs`. | [docs/taa-v2-architecture.md](docs/taa-v2-architecture.md), [docs/shared-temporal-inputs.md](docs/shared-temporal-inputs.md) |
| **Native UI, Visuals & Extras** | Redirects cockpit holographic draws into native-resolution `HDR`/`LDR`/`Mult` layers (`UiLayer`), stabilizes station flares (`flare_stab.h`), applies TPDF bloom dithering (`tonemap_dither.h`), composites menus/HUD (`UiCompositePass`), and runs `PluginHost`, `DiscordRpc`, and `UpdateChecker`. | [docs/runtime-subsystems-and-config.md](docs/runtime-subsystems-and-config.md) |
| **D3D12 Interop & FG** | Shares D3D11 depth, motion, HUD-less color, and packed `RGBA16F` UI over NT handles and shared fences to `AmdFsrFgBackend` or `NvidiaStreamlineFgBackend` on a Flip-model child overlay swapchain. | [docs/phase-13-d3d11-d3d12-interop-research.md](docs/phase-13-d3d11-d3d12-interop-research.md) |
| **Low-Latency & Frame Pacing** | Single-owner `LatencyManager` arbiter coordinating D3D11 Flip Model (`PRES-01`), opt-in Waitable SwapChain, `MaxFrameLatencyController` (`PLAT-03`), `ILatencyBackend` (NVAPI Reflex D3D11, Streamline `sl.reflex`/`sl.pcl`, AMD Anti-Lag 2 DX11/DX12, D3D12-only Intel XeLL), VRR auto-cap, loading/watchdog stand-down, and `FrameLimiter`. | [docs/phase-17-low-latency-framework-research.md](docs/phase-17-low-latency-framework-research.md) |

Every stage is **fail-open**: if an upscaler, upstream jitter hook, bounce pool, or Frame Generation backend fails to initialize or evaluate (or runs on unsupported hardware), EDPE disables the failing stage, restores the original frame, and presents normally without black screens.

## Installation

1. Build the project or download a release archive from [GitHub Releases](https://github.com/filispeen/EDPE/releases/latest) or [Nexus Mods](https://www.nexusmods.com/elitedangerous/mods/15?tab=files) (releases ship dual `EDPE(<tag>).zip` packages preconfigured for GitHub or Nexus Mods update links, plus an optional `EDPE(<tag>)-DEBUG.zip` with `dxgi.pdb`/`dxgi.map` for crash troubleshooting).
2. Open the folder containing `EliteDangerous64.exe` (for example `Products\elite-dangerous-odyssey-64` or `Products\elite-dangerous-64`).
3. Copy `build/stage/dxgi.dll` and the optional runtime DLLs you want to use next to `EliteDangerous64.exe` (`nvngx_dlss.dll` for NVIDIA DLAA/DLSS, `amd_fidelityfx_loader_dx12.dll` + `amd_fidelityfx_upscaler_dx12.dll` for AMD FSR 4.1.2, `libxess.dll` for Intel XeSS, and `amd_fidelityfx_framegeneration_dx12.dll` / `sl.*.dll` + `nvngx_dlssg.dll` for Frame Generation). Remove any legacy `d3d11.dll` from older versions.
4. Launch Elite Dangerous through the Frontier Launcher or Steam.
5. Press `F5` in-game to open the menu and select an upscaler backend. Check `edpe.log` next to `EliteDangerous64.exe` if something fails to initialize.

To uninstall, delete or rename `dxgi.dll` and any accompanying vendor SDK DLLs in the game folder.

### Linux / SteamOS (Proton)

1. Copy `dxgi.dll` and the runtime DLLs for the upscalers you want to use next to `EliteDangerous64.exe` inside your Steam library (`.../steamapps/common/Elite Dangerous/Products/elite-dangerous-odyssey-64/`): `nvngx_dlss.dll` (DLSS/DLAA), `amd_fidelityfx_loader_dx12.dll` + `amd_fidelityfx_upscaler_dx12.dll` (AMD FSR 4.1.2), `libxess.dll` (Intel XeSS).
2. Set the Steam launch options for Elite Dangerous:
   * **Standard (AMD FSR 3.1.2 / DittoSR / Intel XeSS / TAAv2):**
     ```bash
     WINEDLLOVERRIDES="dxgi=n,b" %command%
     ```
     *(Intel XeSS runs over `D3D11D3D12Bridge` via `vkd3d-proton` using the cross-vendor DP4a path on NVIDIA, AMD, and Intel GPUs; no extra Proton flags are required beyond `dxgi=n,b` and `libxess.dll` next to `EliteDangerous64.exe`.)*
   * **NVIDIA DLSS / DLAA (also compatible with Intel XeSS / FSR 3.1.2 / DittoSR):**
     ```bash
     PROTON_ENABLE_NVAPI=1 WINEDLLOVERRIDES="dxgi=n,b" %command%
     ```
   * **AMD FSR 4.1.2 (Radeon RX 9000 / RDNA 4, Proton Experimental / Hotfix / GE-Proton):**
     ```bash
     PROTON_FSR4_UPGRADE=1 WINEDLLOVERRIDES="dxgi=n,b" %command%
     ```
     *(If your Proton build defaults to an older FSR 4 DLL, you can point `PROTON_FSR4_UPGRADE="/path/to/amdxcffx64.dll"` directly to your FSR 4.1.2 library.)*
   * **AMD FSR 4.1.2 (Radeon RX 7000 / RDNA 3, GE-Proton / Proton-CachyOS):**
     ```bash
     PROTON_FSR4_RDNA3_UPGRADE=1 WINEDLLOVERRIDES="dxgi=n,b" %command%
     ```
3. **DXVK constant-buffer performance:** EDPE automatically enables its cached RAM constant-buffer map-bounce pool (`[Pipeline] MapBounceMode=auto`) under Wine/Proton to avoid slow CPU reads from DXVK write-combined BAR memory. For diagnostic comparison, you can set `MapBounceMode=off` in `edpe.ini` and test `d3d11.cachedDynamicResources = c` in a `dxvk.conf` file next to `EliteDangerous64.exe`.
4. **Input & logs:** `[Input] WrapDirectInputKeyboard` defaults to `0` under Wine/Proton so remapped and virtual keys work reliably. Diagnostic logs (`edpe.log`) are written directly next to `EliteDangerous64.exe`.
5. **Optional `dxgi.dll` chaining:** To chain EDPE with another `dxgi.dll` wrapper (such as ReShade or a custom DXVK build), rename the other DLL (for example `dxgi_reshade.dll`) and set `[Proxy] ChainDxgiDll=dxgi_reshade.dll` in `edpe.ini`.

## Controls and hotkeys

| Hotkey | Action | Notes |
|:---:|:---|:---|
| `F1` | Open update download page | Active only while the 7-second startup update notification popup is visible; dismisses the popup and opens the GitHub or Nexus Mods release page. |
| `F5` | Toggle EDPE menu | Opens and closes the Dear ImGui panel. When closed, mouse and keyboard input passes straight to the game. |
| `F7` | Toggle Performance HUD | Shows or hides FPS, `Presented FPS (+FG)`, 1% / 0.1% low FPS, frametime jitter, game/upscaler/total frametimes, frametime graph, pacing & Flip/MPO chip, driver latency breakdown (`Sim / Q / GPU ms`), GPU/VRAM usage, and Frame Gen status. |
| `F9` | Record jitter diagnostics | Available only when `DEV=1`. Starts or stops frame-indexed logging to `jitter_view.log`. |

Inside the tabbed `F5` menu (`Upscaling & FPS`, `HUD & Visuals`, `Appearance`, `Debug`, `Plugins`, plus `Tuning` when `DEV=1`):

* `Upscaling & FPS` — `Upscaler & Image Quality`: switch between `Native (Bypass)`, `NVIDIA DLSS / DLAA`, `AMD FSR 3.1.2`, `AMD FSR 4.1.2 (D3D12 bridge)`, `DittoSR (Native AA / SR, D3D11)`, `Intel XeSS (D3D12 bridge)`, `TAA`, and `Modded TAA`, choose the DLSS preset (`Auto`, `E (CNN Fast)`, `J`, `K`, `L`, `M`), adjust sharpening (`0.00` to `1.00`), `Texture MIP Bias Offset`, `FSR Velocity Factor`, DittoSR controls (`Frame Weight`, `Sharpness`, `Sharpen Filter`, `Anti-Shimmer`, `10-bit History`), `Preserve Native UI`, `Preserve Cockpit HUD`, `Smooth Bloom Gradients (Dither)`, `Rotating Station Motion Vectors`, `Optimized Stations (Hangar Culling)` / `Skip Sun Shadow Cascade in Hangar`, `Sun Shadow Precision` (`VIS-02`, 16-bit / 24-bit / 32-bit Float), and (under `DEV=1`) the collapsible `Pipeline & Shader Optimizations` panel.
* `Upscaling & FPS` — `Frame Generation`: switch between `Off`, `AMD FSR Frame Generation`, and `NVIDIA DLSS-G` (availability and multiplier options are capability-driven; includes `DLSS-G Preset` defaulting to Preset C, `Dilate Motion Vectors`, in-game VSync warning, `Rendered FPS`, `Presented FPS`, `Total Generated`, `D3D12 Copy` latency, and `DEV=1` DLSS-G diagnostics).
* `Upscaling & FPS` — `Low Latency & Frame Pacing`: configure vendor `Low Latency` (`Off`, `On`, `On + Boost` for NVIDIA Reflex; `On` for AMD Anti-Lag 2 DX11/DX12 and Intel XeLL DX12), `D3D11 Flip Model [Windows-Only]` + opt-in `Waitable SwapChain [Windows-Only]` + `Flip Buffer Count` (`2` or `3`), `Max Frame Latency [Windows-Only]` (`Game Default`, `1`–`3`), asynchronous post-`Present` `Game FPS Limiter` (`0 = Off`, `10..500` FPS), `VRR Auto-Cap`, and `Stand-Down on Loading`.
* `HUD & Visuals`: configure `In-Game HUD Tonemapping (UiLayer)`, `Loading Screen Dancer`, `Discord Rich Presence` (`Enable Discord Rich Presence`, `Show Upscaler & Resolution Details`, live connection status), and `Updates` (`Check for Updates on Startup`, current/latest version & channel status, download button, and `DEV=1` 7s popup preview).
* `Appearance`: switch `UI Preset & Color Theme` (5 presets), configure `Performance HUD & Overlay Scaling` (8 anchor positions or drag HUD while menu is open, `HUD Scale`, `UI Scale`), customize `UI & HUD Appearance (Builder)`, and edit `Overlay & HUD Colors` / Kawase frosted blur.
* `Tuning` (`DEV=1` only): `TAAv2 Tuning & Debug`, `Jitter & Telemetry Tuning`, and `Motion Vectors Tuning` (`ZeroMotion`, `InvertX`, `InvertY`, `Scale`, `ResidualFlow`, `EmissiveReactive`).
* `Debug`: `Debug View` (`None`, `Subpixel Jitter`, `Motion Class (DEV)` with live GPU histogram, `FG Debug View (DEV)`; HUD mask debug via `[HUD] DebugView=1`), `Reflex Flash Indicator (DEV)` & `LatencyManager`/`MaxFrameLatency` live telemetry, `Profiler & Keybinds`, `RenderDoc`, `Diagnostics & Captures` (`Reconstruction Screenshot Comparison` in `comparison/`, `CameraTrace`, DSV/snapshot viewers), and `F9` (`jitter_view.log`).
* `Plugins`: displays loaded `edpe_plugins/*.dll` plugins (`PluginHost`, ABI v1) and renders plugin UI panels via `EdpeUiApi`.

## Configuration (`edpe.ini`)

EDPE reads and writes `edpe.ini` atomically in the same folder as `EliteDangerous64.exe`, and writes runtime diagnostics to `edpe.log`.

Upscaling quality ratios follow Elite Dangerous's in-game **Supersampling** setting (`Options -> Graphics -> Display -> Supersampling` or `<SSAAMultiplier>` in `Custom.*.fxcfg`), determined automatically from scene depth dimensions:

* `1.0x`: Native AA (DLAA, FSR Native AA, or TAAv2)
* `0.67x`: Quality
* `0.58x`: Balanced
* `0.50x`: Performance
* `0.33x`: Ultra Performance

Example `edpe.ini` matching the defaults in `src/config.h` (see [docs/runtime-subsystems-and-config.md](docs/runtime-subsystems-and-config.md) for the complete key reference):

```ini
[Upscaler]
; 0 = Native (Bypass), 1 = NVIDIA DLSS/DLAA, 2 = AMD FSR 3.1.2, 3 = Modded TAA (TAAv2), 4 = TAA, 5 = AMD FSR 4.1.2, 6 = DittoSR, 7 = Intel XeSS
Backend=0
; 0 = Native, 1 = Native AA, 2 = Quality, 3 = Balanced, 4 = Performance, 5 = Ultra Performance
Mode=0
; DLSS Preset: 0 = Auto (K), 5 = E (CNN Fast), 10 = J, 11 = K, 12 = L, 13 = M
Preset=0
AutoSyncEliteConfig=1
PreserveNativeUi=1
PreserveCockpitHud=1
BloomDither=1
HdrInput=0
Sharpness=0.00
FsrVelocityFactor=0.50
MipLodBiasOffset=0.00

[TAA]
MinAlpha=0.045
MaxAlpha=0.25
BaseGamma=1.25
LockMaxGamma=2.25
RcasSharpness=0.30
ForceAniso16x=1
; DebugView (DEV=1 only): 0=Off, 1=Disocclusion, 2=ThinFeatureLock, 3=LumaInstability, 4=SampleCount
DebugView=0

[DittoSR]
; 0 = Stability (Recommended), 1 = Default (DittoSR 0.7.0), 2 = Motion
Preset=0
FrameWeight=1.00
Sharpness=0.60
; 0 = CAS (Default), 1 = RCAS (Robust), 2 = Off
SharpenMode=0
; -1.00 = Auto, 0.00 = Off, 0.01..0.90 = manual
AntiShimmer=-1.00
History10Bit=0
; DebugView (DEV=1 only): 0=Off, 1=Motion, 2=NewFrameShare, 3=Stability, 4=Clip/Cut/Conf
DebugView=0

[FrameGeneration]
; 0 = Off, 1 = AMD FSR Frame Generation, 2 = NVIDIA DLSS-G
Backend=0
Multiplier=2
DynamicMfg=0
DynamicTargetFps=0.0
ReflexBoost=0
DilateMvec=0
; NVIDIA DLSS-G preset: 1 = Preset A, 2 = Preset B, 3 = Preset C (default)
DlssgPreset=3

[FrameLimiter]
; Asynchronous post-Present Game FPS cap (0 = Off, 10..500)
GameFpsLimit=0.0
; Automatic VRR-safe FPS cap below active display refresh rate (0 = Off, 1 = On)
VrrAutoCap=0
; Automatically stand down limiter/latency sleep on loading screens (1 = On, 0 = Off)
StandDownOnLoading=1

[Latency]
; 0 = Off (default, fail-open), 1 = On (Reflex / Anti-Lag 2), 2 = On + Boost (NVIDIA; On on AMD)
Mode=0
; Native D3D11 Flip Model upgrade in Borderless (defaults to 1 on Win10 1607+/11, 0 on older Windows/Wine/RenderDoc)
D3D11FlipModel=1
; Flip Model buffer count (2 = lowest latency, 3 = smoother)
FlipBufferCount=2
; Fallback IDXGIDevice1::SetMaximumFrameLatency when Reflex/Anti-Lag 2/FG are Off (0 = game default, 1..3; Windows-only)
MaxFrameLatency=0
; Reflex Flash Indicator 16x16 white box on mouse click (DEV=1 only, 0 = Off, 1 = On)
FlashIndicator=0

[Jitter]
Enabled=1
InvertX=0
InvertY=0
SwapXY=0
Scale=1.00
PhaseCount=8
; auto (Upstream Cobra hook -> D3D11 CB fallback), d3d11, upstream
Mode=auto

[Motion]
ZeroMotion=0
InvertX=0
InvertY=0
Scale=1.00
ResidualFlow=0
StationMotion=1
EmissiveReactive=1
EmissiveReactiveScale=0.85

[Optimizations]
OptimizedStations=1
OptimizedStationSunShadows=1
StateFilter=1
DeferredLightCulling=1
FastVolumetricSpots=1
FastSsao=1
FastClusteredIbl=1
FastRingVolumetrics=1
FastCockpitGlass=1
AmortizeSunShadowC2=1

[Quality]
; Pass 06 directional sun-shadow atlas precision: 0 = Off (16-bit Vanilla), 1 = 24-bit (D24S8), 2 = 32-bit Float (D32F; restart required)
ShadowAtlasPrecision=0
StateFilter=1
DeferredLightCulling=1
FastVolumetricSpots=1
FastSsao=1
FastClusteredIbl=1
FastRingVolumetrics=1
FastCockpitGlass=1
AmortizeSunShadowC2=1

[Quality]
; Pass 06 directional sun-shadow atlas precision: 0 = Off (16-bit Vanilla), 1 = 24-bit (D24S8), 2 = 32-bit Float (D32F; restart required)
ShadowAtlasPrecision=0

[Overlay]
ShowPerfOverlay=0
EnableProfiler=0
; 0=Top-Left, 1=Top, 2=Top-Right, 3=Left, 4=Right, 5=Bottom-Left, 6=Bottom, 7=Bottom-Right
Corner=0
Scale=1.00
UiScale=1.00
PosX=-1.0
PosY=-1.0
DEV=0

[Appearance]
; Preset: 0=SiG Hybrid, 1=Minimal Glass, 2=Cockpit Holo, 3=Tactical RTSS, 4=Sidebar + Bar HUD
Preset=0
; ColorTheme: 0=Slate, 1=Amber, 2=High Contrast (defaults to 1 for Preset=0, 0 otherwise)
ColorTheme=1
ColorMode=0
CustomColors=0
MenuAccentRgb=FF8C24
MenuBgRgb=120E0A
MenuAlpha=94
HudAccentRgb=FF8C24
HudBgRgb=120E0A
HudAlpha=87
FrostEnabled=1
FrostBlurRadius=20

[Pipeline]
DebugView=0
; auto (enabled on Wine/Proton or slow WC-BAR reads), on, off
MapBounceMode=auto

[RenderDoc]
EnableAnnotations=1
ForceAnnotations=0

[Input]
WrapDirectInputMouse=1
; Defaults to 0 under Wine/Proton, 1 on Windows
WrapDirectInputKeyboard=1

[Proxy]
; Optional chained DXGI DLL (e.g. dxgi_reshade.dll)
ChainDxgiDll=

[LoadingScreen]
DancerEnabled=1
DancerSpin=1
DancerAllHolograms=0
DancerSpeed=1.00

[Discord]
Enabled=1
ShowDetails=0

[Update]
CheckForUpdates=1
; 0 = GitHub Releases, 1 = Nexus Mods
Nexus=0
```

## Building

Requirements:

* Windows 10/11 x64
* Visual Studio 2022 with **Desktop development with C++** (MSVC x64 toolchain and Windows SDK)
* CMake 3.25 or newer
* Python 3 (CMake runs `tools/compile_motion_shaders.py` with Windows SDK `fxc.exe` when `EDPE_PRECOMPILE_MOTION_SHADERS=ON` [default; pass `-DEDPE_PRECOMPILE_MOTION_SHADERS=OFF` for runtime `D3DCompile`], runs `tools/fetch_ffx_dx11.py` if `external/ffx-dx11` is missing, runs `tools/fetch_xess_runtime.py` if `external/xess/libxess.dll` is missing when `EDPE_AUTO_FETCH_XESS=ON`, and runs `tools/bake_loading_mesh.py` to bake `src/assets/loading_character.fbx`)
* `external/imgui` Git submodule
* Optional build flags: `-DEDPE_ENABLE_LTCG=ON` (default, MSVC `/GL` + `/LTCG` Whole Program Optimization for `EDPE_DXGI`), `-DEDPE_ENABLE_ASAN=OFF`
* Optional: NVIDIA NGX / DLSS SDK (`v310.9.16`) under `external/DLSS` (if omitted, CMake builds without DLAA/DLSS support)
* Optional: AMD FidelityFX SDK v2.4.0 under `external/ffx-sdk` (`python tools/fetch_fsr4_runtime.py --ffx-only` fetches it with a sparse checkout of `Kits/FidelityFX/api`, `framegeneration`, `upscalers` and `signedbin`; CI runs the same script). If the frame generation headers are present, it enables `EDPE_ENABLE_FFX_FG` / `amd_fidelityfx_framegeneration_dx12.dll` runtime staging. If the `upscalers` headers and the signed `amd_fidelityfx_upscaler_dx12.dll` are also present, it enables AMD FSR 4.1.2 (`EDPE_ENABLE_FFX_FSR4`); otherwise the FSR 4.1.2 menu entry stays greyed out. CMake logs `FSR 4: enabled` or `FSR 4: disabled` with the missing inputs; `-DEDPE_REQUIRE_FSR4=ON` turns missing inputs into a configure error (CI sets it, so a broken SDK layout cannot pass as the inert stub). The signed DLLs are never committed.
* Optional: Agility SDK `D3D12Core.dll` (Microsoft.Direct3D.D3D12 1.616.1) at `external/agility/D3D12Core.dll` (`python tools/fetch_fsr4_runtime.py --agility-only` downloads it from NuGet and checks a pinned SHA-256). If present it is staged under `D3D12/` and the D3D11-D3D12 bridge uses it; without it the bridge uses the system D3D12 runtime.
* Optional: NVIDIA Streamline SDK under `external/streamline` (if present, enables `EDPE_ENABLE_STREAMLINE` / `sl.*.dll` runtime staging)
* Optional: Intel XeSS SDK 3.0.2 runtime (`external/xess/libxess.dll`). Fetched automatically during CMake configure (`-DEDPE_AUTO_FETCH_XESS=ON`, default) or manually via `python tools/fetch_xess_runtime.py` with pinned SHA-256 verification. Pass `-DEDPE_AUTO_FETCH_XESS=OFF` for offline builds or `-DEDPE_REQUIRE_XESS=ON` (used by CI) to fail configure if `libxess.dll` is missing.

Clone and initialize submodules:

```powershell
git clone https://github.com/filispeen/EDPE.git
cd EDPE
git submodule update --init --recursive
```

Optionally, `install-build-requirements.ps1` installs Git, CMake, and Visual Studio Build Tools via `winget` and initializes submodules:

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File .\install-build-requirements.ps1
```

Configure and build from an **x64 Native Tools Command Prompt for VS 2022** (or x64 Developer PowerShell):

```powershell
cmake -S . -B build -A x64
cmake --build build --config Release --parallel
```

Build outputs:

* `build/Release/dxgi.dll`: compiled proxy DLL
* `build/stage/`: staged runtime files (`dxgi.dll`, plus `nvngx_dlss.dll`, `amd_fidelityfx_loader_dx12.dll` / `amd_fidelityfx_framegeneration_dx12.dll` / `amd_fidelityfx_upscaler_dx12.dll`, `libxess.dll`, and `sl.*.dll` / `nvngx_dlssg.dll` when the optional vendor SDKs are present)

Run the automated test suite (58 CTest targets when both NGX and Streamline SDKs are present; 57 otherwise):

```powershell
ctest --test-dir build -C Release --output-on-failure
```

To verify Wine/Proton HLSL compatibility rules and MotionPass FXC precompilation scripts on any platform:

```bash
python3 tests/check_linux_shaders.py
python3 tests/test_compile_motion_shaders.py
```

Test targets in `CMakeLists.txt`:

* **Math, Camera & Motion:** `temporal_math`, `camera_delta`, `camera_trace`, `motion_stage2`, `station_motion`, `motion_gpu`, `residual_flow`, `jitter_view_report`
* **Upscaling, FSR 4, XeSS, DittoSR, TAAv2 & Image Quality:** `temporal_inputs`, `upscaler_dejitter`, `fsr4_logic`, `guarded_call`, `amd_fsr4_engine`, `xess_logic`, `dittosr_pass`, `taa_motion_ghosting`, `sharpen_pass`, `linear_blit_pass`, `sampler_bias`, `capture_format`, `flare_stab`, `tonemap_dither`
* **UI, HUD & Overlay:** `ui_composite`, `hud_debug`, `ui_menu_size`, `loading_mesh`
* **D3D11/D3D12 Interop & Frame Generation:** `d3d11_d3d12_bridge`, `d3d12_presenter`, `fg_backend`, `amd_fsr_fg`, `amd_fsr_fg_logic`, `nvidia_sl_fg`, `fg_integration`, `ngx_streamline_interop` *(when NGX + Streamline SDKs are present)*
* **Low-Latency, Frame Pacing & Telemetry:** `d3d11_flip_model`, `max_frame_latency`, `frame_limiter`, `pacing_arbitration`, `latency_backend`, `perf_overlay_metrics`
* **Proxy, Hooks, Plugins, Optimizations & Platform Hardening:** `station_opt`, `cb_map_bounce`, `context_state_shadow`, `shader_cache`, `gpu_vendor`, `clip_cursor_state`, `atomic_file`, `dxbc_fanout`, `vtable_hook`, `plugin_host_abi`, `crash_logger`, `system_info`, `discord_rpc`, `update_checker`, `renderdoc_support`, `proxy_smoke`, `proxy_shader_probe`, `proxy_alias_smoke`

## Project structure

```text
EDPE/
├── external/
│   └── imgui/                              # Dear ImGui submodule (plus optional DLSS / ffx-dx11 / ffx-sdk / streamline / xess SDKs)
├── src/
│   ├── assets/
│   │   └── loading_character.fbx           # Source mesh baked into loading_dancer.bin
│   ├── shaders/
│   │   └── ui_layer_composite_cs.hlsl      # Compute shader for 3-layer native UI compositing
│   ├── amd_antilag2_backend.cpp / .h       # AMD Anti-Lag 2 DX11 standalone ILatencyBackend
│   ├── amd_antilag2_dx12_backend.cpp / .h  # AMD Anti-Lag 2 DX12 FG-coupled ILatencyBackend
│   ├── intel_xell_backend.cpp / .h         # Intel XeLL (D3D12-only, dynamic libxell.dll)
│   ├── sl_reflex_telemetry.h               # Lock-free Streamline PCL InputSample gate & Reflex telemetry parser
│   ├── amd_fsr4_engine.cpp / .h            # AMD FSR 4.1.2 D3D11->D3D12 bridge engine (by DoctorEvil)
│   ├── amd_fsr_fg_backend.cpp / .h         # AMD FidelityFX Frame Generation DX12 backend
│   ├── amd_fsr_fg_logic.h                  # AMD FSR FG API version negotiation and failure logic
│   ├── atomic_file.h                       # Wine-safe atomic file writer
│   ├── camera_delta.h / camera_trace.h     # Camera motion delta, reset detection, and CameraTrace diagnostics
│   ├── capture_format.h                    # Texture format unpackers and tone-mapping helpers
│   ├── cb_map_bounce.h                     # Adaptive WC-BAR constant-buffer RAM bounce pool
│   ├── celestial_motion.cpp / .h           # Supercruise planetary motion tracker (Status.json)
│   ├── clip_cursor_state.h                 # Cursor clipping isolation helpers
│   ├── cobra_camera_inject.h               # Upstream Cobra camera projection jitter injection (4.5+ & <= 4.4)
│   ├── code_hook.h / vtable_hook.h         # Inline/IAT and LiveCopy vtable hooking utilities
│   ├── config.h / version.cpp              # Central edpe.ini serialization, fxcfg sync, kVersion
│   ├── context_census.cpp / .h             # D3D11 observation, scene CB parsing, pipeline orchestration
│   ├── context_state_shadow.h              # Immediate-context VS/DS state shadow tracking
│   ├── crash_logger.cpp / .h               # SEH unhandled exception handler and minidump writer
│   ├── d3d11_flip_model.h                  # Native D3D11 Flip Model (PRES-01) upgrade & tearing guards
│   ├── d3d11_proxy.cpp / .h                # D3D11CreateDevice IAT hooks
│   ├── d3d12_bridge.cpp / .h               # Shared D3D11/D3D12 NT handle texture, fence, and device registry
│   ├── d3d12_presenter.cpp / .h            # Flip-model D3D12 child overlay proxy swapchain
│   ├── d3d_compile_flags.h                 # Wine/Proton-safe D3DCompile optimization flags
│   ├── discord_rpc.cpp / .h                # Discord Rich Presence IPC client and activity formatter
│   ├── dittosr_pass.cpp / .h               # Native D3D11 SM 5.0 DittoSR 0.7.0 temporal upscaler
│   ├── dittosr_shader.h                    # Embedded DittoSR 0.7.0 HLSL compute shaders
│   ├── dinput_proxy.h                      # DirectInput8 isolation when menu is active
│   ├── dllmain.cpp                         # DLL entry point
│   ├── dxbc_hash.cpp / dxbc_fanout.h       # DXBC shader hashing and draw fanout
│   ├── dxgi_observer.cpp                   # Swapchain Present / ResizeBuffers observation
│   ├── dxgi_proxy.cpp / .def               # dxgi.dll export forwarding, chaining, and factory hooks
│   ├── edpe_plugin_abi.h                   # Plugin ABI v1 and EdpeUiApi v2 host-plugin interface
│   ├── elite_camera.h                      # 5360/5376-byte scene CB camera parser (Elite 4.5+ & <= 4.4)
│   ├── fg_backend.cpp / .h                 # Vendor-neutral IFrameGenerationBackend & manager
│   ├── fg_integration.cpp / .h             # Live FgRuntime DXGI Present / UI / Bridge integration
│   ├── fg_ui_pack_pass.cpp / .h            # Premultiplied RGBA16F UI packing pass for FG
│   ├── flare_stab.h                        # Station light flare & glare temporal stabilization (#32)
│   ├── frame_limiter.cpp / .h              # Async post-Present high-res waitable timer FPS limiter
│   ├── fsr4_logic.h / guarded_call.h       # FSR 4 provider selection, fallback state, SEH call guard
│   ├── gpu_vendor.h                        # GPU vendor classification with DXVK/Proton spoof guard
│   ├── hud_debug_pass.cpp / .h             # HUD mask debug shader pass (with hud_debug_shader.h)
│   ├── intel_xess_engine.cpp / .h          # Intel XeSS D3D11->D3D12 bridge engine (xess_logic.h)
│   ├── input_hook.cpp / .h                 # WndProc and DirectInput interception
│   ├── jitter_debug_pass.cpp / .h          # Subpixel jitter debug visualization pass
│   ├── jitter_logger.cpp / .h              # Background jitter.log writer
│   ├── jitter_view_recorder.cpp / .h       # F9 jitter_view.log recorder (DEV=1)
│   ├── latency_backend.h                   # Vendor-neutral ILatencyBackend, LatencyMode & telemetry contract
│   ├── latency_manager.cpp / .h            # Single-owner pacing arbiter, VRR auto-cap, stand-down & watchdog
│   ├── linear_blit_pass.cpp / .h           # Fullscreen linear blit for Borderless display-resolution scaling
│   ├── loading_mesh.cpp / .h / .rc         # Embedded EDPM loading-screen hologram mesh replacer
│   ├── log.cpp / .h                        # Asynchronous background edpe.log writer
│   ├── max_frame_latency.cpp / .h          # IDXGIDevice1::SetMaximumFrameLatency (PLAT-03) controller
│   ├── motion_class_debug_pass.cpp / .h    # 8-class MotionPixelClass debug overlay & GPU histogram
│   ├── motion_pass.cpp / .h                # Compute motion pass (OutMotion/OutDepth/OutClass/OutReactive)
│   ├── ngx_context.cpp / .h                # NVIDIA NGX DLAA/DLSS wrapper
│   ├── nvapi_reflex_backend.cpp / .h       # Dynamic nvapi64.dll NVIDIA Reflex D3D11 ILatencyBackend
│   ├── nvidia_sl_fg_backend.cpp / .h       # NVIDIA Streamline DLSS-G backend & capability probe
│   ├── pacing_metrics.h                    # 1000-sample 0.1% Low, p99, jitter & latency HUD formatters
│   ├── perf_overlay.cpp / .h               # F7 Performance HUD, pacing telemetry, and NVML poller
│   ├── plugin_host.cpp / .h                # Optional edpe_plugins/*.dll loader and lifecycle host
│   ├── profiler.h                          # QPC per-pass profiler
│   ├── renderdoc_support.cpp / .h          # RenderDoc In-App API and D3D11/D3D12/Vulkan annotations
│   ├── residual_flow_pass.cpp / .h         # 5-pass sparse coarse-to-fine residual optical flow
│   ├── sampler_bias_manager.cpp / .h       # Lock-free MipLODBias and 16x anisotropy sampler remapper
│   ├── shader_cache.cpp / .h               # Disk DXBC shader cache (%LOCALAPPDATA%\EDPE\shader_cache\)
│   ├── shader_probe.h / system_dll.h       # Shader probe helpers and system DLL resolution
│   ├── sharpen_pass.cpp / .h               # Standalone HDR/LDR post-upscale sharpening pass
│   ├── station_motion.cpp / .h             # Rotating starport t33 instance pool rigid-body solver
│   ├── station_opt.cpp / .h / _hooks.*     # Optimized Stations hangar culling coordinator & build-gated hooks
│   ├── system_info.cpp / .h                # Runtime OS/hardware/Wine diagnostic info
│   ├── taa_pass.cpp / .h                   # Native D3D11 TAAv2 multi-pass compute pipeline
│   ├── temporal_inputs.h                   # Backend-neutral TemporalFrameInputs contract
│   ├── temporal_math.h                     # Halton sequence and matrix validation math
│   ├── tonemap_dither.h                    # TPDF IGN bloom dithering shader pass before 8-bit output
│   ├── ui.cpp / .h                         # Dear ImGui F5 menu, snapshot windows, hotkeys
│   ├── ui_blur_pass.cpp / .h               # Quarter-resolution D3D11 Kawase frosted blur for UI backdrops
│   ├── ui_composite_pass.cpp / .h          # Native UI and HUD composite pass
│   ├── ui_layer.cpp / .h                   # Live 3-layer cockpit HUD draw redirection & tonemap re-issue
│   ├── ui_theme.cpp / .h                   # F5/F7 presets, palettes, and appearance builder
│   ├── update_checker.cpp / .h             # GitHub/Nexus update checker and themed 7s F1 popup
│   ├── upscaler_backend.cpp / .h           # IUpscalerBackend implementations (DLSS, FSR 3.1.2/4.1.2, XeSS, DittoSR, TAA/TAAv2)
│   └── weapon_motion.cpp / .h              # D3D11 Stream-Output first-person viewmodel motion tracker
├── tests/                                  # 58 files (56 C++ suites + check_linux_shaders.py + test_compile_motion_shaders.py) -> 58 CTest targets
├── tools/
│   ├── bake_loading_mesh.py                # Bakes loading_character.fbx into EDPM binary
│   ├── compile_motion_shaders.py           # Precompiles MotionPass HLSL shaders with fxc.exe at build time
│   ├── fetch_ffx_dx11.py                   # Fetches and builds FidelityFX DX11 SDK
│   ├── fetch_fsr4_runtime.py               # Fetches FidelityFX v2.4.0 signedbin & Agility SDK D3D12Core.dll
│   ├── fetch_xess_runtime.py               # Fetches official Intel XeSS SDK 3.0.2 runtime (libxess.dll)
│   ├── findedpeoffsets.java                # Ghidra script to locate/verify Cobra camera & StationOpt RVAs
│   ├── rdoc_export.py                      # RenderDoc capture export helper
│   ├── remap_dxbc_hashes.py                # Remaps DXBC/FNV-1a-64 shader hashes across Elite updates
│   └── ngx_probe/                          # Standalone hardware NGX diagnostic probe
├── docs/                                   # Architecture specs, reverse-engineering notes, input contracts
├── PLAN.md                                 # 19-phase architectural roadmap
├── STATUS.md                               # Verified empirical findings and milestone log
└── AGENTS.md                               # Project architecture and engineering rules
```

## Documentation

* [STATUS.md](STATUS.md): verified facts, milestone logs, and test status
* [PLAN.md](PLAN.md): full 19-phase roadmap
* [AGENTS.md](AGENTS.md): engineering rules and architecture boundaries
* [BUILD.md](BUILD.md): legacy NMake build notes
* [docs/motion-pipeline-architecture.md](docs/motion-pipeline-architecture.md): compute `MotionPass`, weapon/celestial/station trackers, and `ResidualFlowPass`
* [docs/taa-v2-architecture.md](docs/taa-v2-architecture.md): native D3D11 TAAv2 multi-pass compute pipeline and tuning
* [docs/runtime-subsystems-and-config.md](docs/runtime-subsystems-and-config.md): upstream Cobra jitter, `CbMapBounce`, `SamplerBiasManager`, 3-layer `UiLayer`, `LatencyManager`/`FrameLimiter`, `LoadingMesh`, and full `edpe.ini` reference
* [docs/render-passes.md](docs/render-passes.md): complete render and compute pass execution reference
* [docs/render-pipeline-observations.md](docs/render-pipeline-observations.md): Elite Dangerous MRT layout, depth buffers, and pass order
* [docs/nvidia-dlaa-input-contract.md](docs/nvidia-dlaa-input-contract.md): NVIDIA NGX DLAA input requirements
* [docs/amd-fsr-input-contract.md](docs/amd-fsr-input-contract.md): AMD FidelityFX FSR input requirements
* [docs/elite-input-conventions.md](docs/elite-input-conventions.md): Cobra camera, coordinate system, and projection conventions
* [docs/shared-temporal-inputs.md](docs/shared-temporal-inputs.md): `TemporalFrameInputs` specification
* [docs/linux-proton-and-renderdoc-research.md](docs/linux-proton-and-renderdoc-research.md): Linux/Proton and RenderDoc diagnostics notes
* [docs/v0.8.2-optimizations.md](docs/v0.8.2-optimizations.md): Waves 1–4 CPU/GPU/VRAM optimization audit and live profile numbers
* [docs/elite_dangerous_optimization_roadmap.md](docs/elite_dangerous_optimization_roadmap.md): prioritized D3D11/DXGI fix and optimization backlog
* [docs/roadmap-research-overview.md](docs/roadmap-research-overview.md): cross-phase technical overview & licensing matrix for Phases 13–19
* [docs/phase-17-low-latency-framework-research.md](docs/phase-17-low-latency-framework-research.md): Phase 17 low-latency, frame pacing & stability architecture (`17.1`–`17.5`), compatibility matrices, and verification plan
* [docs/phase-18-nvidia-dlss-rr-research.md](docs/phase-18-nvidia-dlss-rr-research.md): Phase 18 NVIDIA DLSS-NR (`sl.dlss_nr`) & G-Buffer reconstruction research, cross-vendor alternatives, and phased `18.1`–`18.3` roadmap
* [docs/phase-19-mod-compatibility-research.md](docs/phase-19-mod-compatibility-research.md): Phase 19 third-party mod compatibility (`ChainDxgiDll`, ReShade, EDHM, Special K, RTSS, Linux/Proton)
* [docs/game_update_checklist.md](docs/game_update_checklist.md): checklist for updating `cb1` offsets, Cobra RVAs, `StationOpt`, and DXBC hashes after Elite patches
* [docs/runtime_rva_resolver_design.md](docs/runtime_rva_resolver_design.md): design document for the Runtime `.pdata` RVA Resolver

## Acknowledgments

* **DoctorEvil**: AMD FSR 4.1.2 D3D11/D3D12 bridge implementation, resource lifecycle optimization, and runtime packaging (`Fsr4Engine`, `fsr4_logic.h`, `fetch_fsr4_runtime.py`)
* [Vancete/DittoSR](https://github.com/Vancete/DittoSR) (MIT License, derived from Qualcomm Snapdragon GSR 2 under BSD 3-Clause): native D3D11 SM 5.0 temporal upscaler shaders and algorithm
* [characterecho-sean/edvr-unofficial-patch](https://github.com/characterecho-sean/edvr-unofficial-patch): reference for depth discovery and motion injection in Cobra
* [ocornut/imgui](https://github.com/ocornut/imgui): Dear ImGui overlay
* NVIDIA NGX SDK and AMD FidelityFX SDK

світла пам'ять соні, моїй любій кішці яка померла 24 січня 26-го року около 1:00 AM, день коли вона помирала і останній раз в своєму житті лежала у мене на ногах поки я працював над цим проєктом
