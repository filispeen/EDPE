<div align="center">

# EDPE<br><sub>(Elite Dangerous Performance Enhanced)</sub>

![GitHub Actions Workflow Status](https://img.shields.io/github/actions/workflow/status/filispeen/EDPE/CI.yml?style=for-the-badge&color=rgba(0%2C%20143%2C%200%2C%200.8))
[![Tests](https://img.shields.io/badge/tests-69%2F69%20Passing-brightgreen.svg?style=for-the-badge&color=rgba(0%2C%20143%2C%200%2C%200.8))]()

![GitHub Release](https://img.shields.io/github/v/release/filispeen/EDPE?include_prereleases&filter=EDPE%20v*&display_name=release&style=for-the-badge)
![GitHub Downloads (all assets, all releases)](https://img.shields.io/github/downloads/filispeen/EDPE/total?style=for-the-badge&color=rgba(44%2C%2096%2C%20171%2C%200.8))

[![Status](https://img.shields.io/badge/status-in%20development-yellow.svg?style=for-the-badge)](STATUS.md)
[![Platforms](https://img.shields.io/badge/platforms-Windows%20|%20LINUX-blue.svg?style=for-the-badge)](#installation)

[![Discord](https://img.shields.io/badge/Discord-Join-5865F2?logo=discord&logoColor=white&style=for-the-badge)](https://discord.gg/KxDBRcKwMK)
[![Support Elite Dangerous Performance Enhanced](https://img.shields.io/badge/Donate-donatr.ee-6C5CE7?style=for-the-badge)](https://donatr.ee/filispeen)

</div>

EDPE is a `dxgi.dll` proxy for the 2D Direct3D 11 renderer in Elite Dangerous (Cobra engine). It intercepts DXGI and Direct3D 11 calls to add temporal anti-aliasing, Super Resolution upscaling, Frame Generation, low-latency pacing, Tier 1 and Tier 2 rendering optimizations, and native-resolution HUD preservation without modifying game binaries, gameplay, or network code.

Every stage is fail-open: if an upscaler, jitter hook, or frame generator fails to initialize or runs on unsupported hardware, EDPE disables that stage and presents the original frame normally.

## Features

### Supported upscalers and frame generation

| Feature | Type | GPU support | Extra DLLs next to `EliteDangerous64.exe` | Linux / Proton |
| :--- | :--- | :--- | :--- | :--- |
| NVIDIA DLSS / DLAA | Upscaling / AA | NVIDIA RTX (Presets Auto, E, J, K, L, M) | `nvngx_dlss.dll` | Yes (`PROTON_ENABLE_NVAPI=1`) |
| AMD FSR 3.1.2 | Upscaling / AA | All D3D11 GPUs (native compute) | None | Yes |
| AMD FSR 4.1.2 | Upscaling / AA | AMD RX 7000 / 9000 (D3D12 bridge) | `amd_fidelityfx_loader_dx12.dll`, `amd_fidelityfx_upscaler_dx12.dll` | Yes (`PROTON_FSR4_*_UPGRADE=1`) |
| Intel XeSS 3.0.2 | Upscaling / AA | Intel Arc (XMX), NVIDIA and AMD (DP4a) | `libxess.dll` | Yes (DP4a via vkd3d-proton) |
| DittoSR 0.7.0 | Upscaling / AA | All D3D11 SM 5.0 GPUs | None | Yes |
| TAA / Modded TAA (TAAv2) | Native AA | All D3D11 GPUs | None | Yes |
| AMD FSR Frame Generation | Frame Gen (2x) | D3D12-capable GPUs | `amd_fidelityfx_loader_dx12.dll`, `amd_fidelityfx_framegeneration_dx12.dll` | Supported via D3D12 bridge |
| NVIDIA DLSS-G | Frame Gen | NVIDIA RTX 40+ (Presets A, B, C; default C) | `sl.*.dll`, `nvngx_dlssg.dll` | Untested (PROTON_ENABLE_NVAPI=1) |
| NVIDIA DLSS 5 Neural Rendering (NR) | Neural Rendering | NVIDIA RTX 20+ (user-staged, opt-in) | `nvngx_dlssnr.dll` | Untested |

### Rendering optimizations (default-on)

All verified Tier 1 and Tier 2 optimizations are enabled by default under `[Optimizations]` and `[Quality]` and can be toggled individually:

- **Optimized Stations (`station_opt`)**: Culls exterior geometry and skips the D16 sun shadow cascade and deferred sun lighting while sealed inside a closed hangar (stations, outposts, fleet carriers), with automatic undock teardown.
- **Shader replacements (GPU-01, GPU-06)**: Optimized SM 5.0 replacements for `DeferredLightCulling`, `FastVolumetricSpots`, `FastSsao`, `FastClusteredIbl` (`-1.01 ms`), `FastRingVolumetrics` (`-1.54 ms` / `-72%` at 1440p Native DLAA, `-0.80 ms` / `-73%` at 720p), and `FastCockpitGlass`.
- **Pipeline and CPU savings (GPU-02, GPU-05, CPU-01, FG-01)**: `StateFilter` drops 92.7% to 94.7% of redundant `PSSetSamplers` binds (auto-disabled when chaining another DXGI proxy), `AmortizeSunShadowC2` reuses Cascade 2 while stationary (`-0.21` to `-0.30 ms` GPU and about 75% fewer C2 draws), `Unmap5376` cuts dynamic CB unmap overhead by 68.4%, and `D3D12ProxyPresenter` reuses its overlay HWND with coalesced GPU idle waits.
- **Visual polish (VIS-02)**: 32-bit float (`D32F`) shadow atlas precision (`[Quality] ShadowAtlasPrecision=2`, default-on; `0` = 16-bit vanilla, `1` = 24-bit `D24S8`), station light flare stabilization, TPDF IGN bloom dithering before 8-bit output, lock-free texture `MipLODBias`, and optional 16x anisotropic filtering.

### Low-latency pacing, HUD, and tools

- **Low-latency stack (`LatencyManager`)**: Single-owner pacing arbiter coordinating native D3D11 Flip Model (`D3D11FlipModel=1` default on Windows 10 1607+/11 with `ALLOW_TEARING`, 2 or 3 buffers, auto-bypass on Wine/Proton and RenderDoc), opt-in borderless Waitable SwapChain, `MaxFrameLatencyController` (`1..3`), vendor-neutral `ILatencyBackend` (NVIDIA Reflex D3D11 and FG-coupled Streamline `sl.reflex`/`sl.pcl`, AMD Anti-Lag 2 DX11/DX12, Intel XeLL DX12 via `libxell.dll`), and an asynchronous post-Present FPS limiter (`10..500` FPS) with `VrrAutoCap` and automatic loading/pause stand-down.
- **Native-resolution HUD and UI**: Cockpit holographic draws redirect into native-resolution HDR, LDR, and multiplicative layers and composite over the upscaled scene with Cobra tonemap re-issue and on-foot helmet visor delta compositing.
- **In-game tools**: Tabbed Dear ImGui menu (`F5`) with 5 themes and Kawase frosted blur, Performance Telemetry HUD (`F7`) with 1% / 0.1% Low FPS, frametime jitter, and `Sim / Q / GPU` latency readouts, `PluginHost` (`edpe_plugins/*.dll`, ABI v1), startup update checker (`F1`), animated loading-screen mesh replacer, and optional Discord Rich Presence.

## Installation

### Windows

1. Download the latest archive from [GitHub Releases](https://github.com/filispeen/EDPE/releases) or [Nexus Mods](https://www.nexusmods.com/elitedangerous/mods/15).
2. Open the folder containing `EliteDangerous64.exe` (typically `Products\elite-dangerous-odyssey-64` or `Products\elite-dangerous-64`).
3. Copy `dxgi.dll` and the optional runtime DLLs for the backends you plan to use (see the table above) next to `EliteDangerous64.exe`.
4. Launch Elite Dangerous through the Frontier Launcher or Steam.
5. Press `F5` in-game to open the EDPE menu and select your upscaler backend.

> [!IMPORTANT]
> Remove any legacy `d3d11.dll` left over from older versions before launching. If you use Frame Generation, disable in-game VSync to avoid pacing conflicts.

> [!NOTE]
> To uninstall EDPE, delete or rename `dxgi.dll` and any accompanying vendor SDK DLLs in the game folder. If something fails to initialize, inspect `edpe.log` next to `EliteDangerous64.exe`.

### Linux and SteamOS (Proton)

Copy `dxgi.dll` and any optional backend DLLs into your Steam game directory (`.../steamapps/common/Elite Dangerous/Products/elite-dangerous-odyssey-64/`), then set the Steam launch options matching your GPU and upscaler:

- **Standard (AMD FSR 3.1.2, DittoSR, Intel XeSS DP4a, TAAv2):**
  ```bash
  WINEDLLOVERRIDES="dxgi=n,b" %command%
  ```
- **NVIDIA DLSS / DLAA (also compatible with XeSS, FSR 3.1.2, and DittoSR):**
  ```bash
  PROTON_ENABLE_NVAPI=1 WINEDLLOVERRIDES="dxgi=n,b" %command%
  ```
- **AMD FSR 4.1.2 on Radeon RX 9000 / RDNA 4 (Proton Experimental, Hotfix, or GE-Proton):**
  ```bash
  PROTON_FSR4_UPGRADE=1 WINEDLLOVERRIDES="dxgi=n,b" %command%
  ```
  If your Proton build defaults to an older FSR 4 library, pass the path directly: `PROTON_FSR4_UPGRADE="/path/to/amdxcffx64.dll"`.
- **AMD FSR 4.1.2 on Radeon RX 7000 / RDNA 3 (GE-Proton or Proton-CachyOS):**
  ```bash
  PROTON_FSR4_RDNA3_UPGRADE=1 WINEDLLOVERRIDES="dxgi=n,b" %command%
  ```

> [!TIP]
> Under Wine and Proton, EDPE automatically enables its cached RAM constant-buffer bounce pool (`[Pipeline] MapBounceMode=auto`), sets `[Input] WrapDirectInputKeyboard=0` for reliable remapped keys, and supports `[Linux] VramHeadroomMB` with D3D12-to-D3D11 shared texture fallback. To chain EDPE with another `dxgi.dll` wrapper such as ReShade or a custom DXVK build, rename the other DLL (for example `dxgi_reshade.dll`) and set `[Proxy] ChainDxgiDll=dxgi_reshade.dll` in `edpe.ini`.

## Third-party mod compatibility

EDPE can run alongside EDHM (3Dmigoto), ReShade, and standard overlays at the same time on both Windows and Linux/Proton. Each mod sits in its own hook point so upscaling, HUD preservation, and post-processing run in the right order.

### Stacking EDPE, EDHM, and ReShade

EDPE + EDHM works out of the box with no edits to `edpe.ini`. Leave EDPE as `dxgi.dll` and install EDHM normally as `d3d11.dll` (with `d3dx.ini` and `ShaderFixes/`) next to `EliteDangerous64.exe`. EDPE forwards outer `D3D11CreateDevice` calls to EDHM automatically (`[Proxy] ChainD3D11Dll=Auto`), pins its own NVAPI calls to `System32\nvapi64.dll`, and keeps EDHM-recolored cockpit HUDs sharp under `Preserve Native UI` using Tier-1 vertex-shader fallback (`[HUD] EdhmCompatMode=Auto`) and resolution-independent blurred-backdrop filtering (`[HUD] StructuralHudMatch=1`). Leave `[System] proxy_d3d11` commented out in `d3dx.ini`, because pointing it back at `dxgi.dll` or an EDPE DLL creates a load loop (EDPE flags this in `edpe.log` and in the `F5` menu). For uncommon custom EDHM themes that replace vertex shaders, you can list 64-bit hex hashes in `[HUD] CustomVertexShaders` or `[HUD] CustomPixelShaders` (unmatched Pass 35 draws log once per pair when `DEV=1`).

To add ReShade on top of EDPE (either alone or together with EDHM), rename ReShade's DLL to `ReShade64.dll` or `dxgi_reshade.dll` next to `EliteDangerous64.exe` and add one line under `[Proxy]` in `edpe.ini`:

```ini
[Proxy]
ChainDxgiDll=ReShade64.dll
```

You can also set `AutoDiscoverProxy=1` instead of naming the file explicitly. EDPE sets `RESHADE_DISABLE_LOADING_CHECK=1` automatically and runs ReShade after upscaling so post-processing effects do not corrupt temporal history for DLSS, FSR, or XeSS. While EDPE Frame Generation (`D3D12ProxyPresenter`) is active, D3D11 `Present` is bypassed, so chained D3D11 ReShade pauses safely and resumes as soon as you turn Frame Generation off. EDPE Frame Generation and EDHM continue to work together normally.

### Overlays, frame limiters, and Linux layers

Steam, Discord, NVIDIA, AMD, and RTSS overlays work alongside EDPE, EDHM, and ReShade. Set the RTSS or MangoHud framerate cap to `0` whenever you use the EDPE Frame Limiter or Frame Generation so two limiters do not fight over pacing. Special K is discouraged with EDPE: disable its Flip Model and FPS limiter if you run it without Frame Generation, and disable Special K completely when Frame Generation is on to avoid swapchain resize deadlocks.

On Linux/Proton, stack EDPE, EDHM, MangoHud, and vkBasalt from Steam launch options:

```bash
ENABLE_VKBASALT=1 MANGOHUD=1 WINEDLLOVERRIDES="dxgi,d3d11,d3dcompiler_47=n,b" %command%
```

Prefer `vkBasalt` over D3D11 ReShade on Linux, since it runs as a Vulkan layer after DXVK and `vkd3d-proton` and stays active with both standard upscaling and Frame Generation. You can inspect active proxy chains, detected overlays, `d3dx.ini` status, and conflict warnings anytime in `F5 -> Debug -> Mod Ecosystem & Proxy Chain` or in the `--- Mod Ecosystem ---` section of `edpe.log`.

## Controls and hotkeys

| Hotkey | Action | Notes |
| :--- | :--- | :--- |
| `F5` | Toggle EDPE menu | Opens the Dear ImGui panel. When closed, all mouse and keyboard input passes straight to the game. |
| `F7` | Toggle Performance HUD | Shows FPS, Presented FPS (+FG), 1% / 0.1% Low FPS, jitter, Flip/MPO status, `Sim / Q / GPU` latency, frametime graph, GPU/VRAM usage, and FG status. |
| `F1` | Open update download page | Active during the 7-second startup update notification popup. |
| `F9` | Record jitter diagnostics | Requires `DEV=1` in `edpe.ini`. Toggles frame-indexed logging to `jitter_view.log`. |

The `F5` menu is organized into `Upscaling & FPS`, `HUD & Visuals`, `Appearance`, `Neural Rendering`, and `Plugins` tabs (plus `Debug` when `DEV=1`), covering backend and preset selection, Frame Generation, low-latency and FPS limiter controls, Tier 1/2 optimizations, HUD tonemapping, EDHM/mod HUD compatibility, themes, and diagnostics (including `Mod Ecosystem & Proxy Chain`).

## Configuration

EDPE reads and writes `edpe.ini` atomically next to `EliteDangerous64.exe` and logs diagnostics to `edpe.log`. Most settings can be changed live from the `F5` menu.

Upscaling quality ratios follow Elite Dangerous's in-game Supersampling setting (`Options -> Graphics -> Display -> Supersampling` or `<SSAAMultiplier>` in `Custom.*.fxcfg`) and are detected automatically from scene depth dimensions:

| In-game Supersampling | EDPE quality mode |
| :--- | :--- |
| `1.0x` | Native AA (DLAA, FSR Native AA, TAAv2) |
| `0.67x` | Quality |
| `0.58x` | Balanced |
| `0.50x` | Performance |
| `0.33x` | Ultra Performance |

See the default [`edpe.ini`](edpe.ini) in the repository root and [`docs/runtime-subsystems-and-config.md`](docs/runtime-subsystems-and-config.md) for the complete key reference across `[Upscaler]`, `[FrameGeneration]`, `[Latency]`, `[FrameLimiter]`, `[Optimizations]`, `[Quality]`, and `[Proxy]`.

## Architecture

EDPE keeps all Cobra engine observation (Elite Dangerous 4.5.x 5360-byte and legacy 5376-byte scene CBs), Halton (2,3) projection jitter injection, multi-source compute motion generation, Tier 1/2 optimizations, and 3-layer native HUD isolation inside a vendor-neutral D3D11 core. Upscaling SDKs sit behind `IUpscalerBackend` (fed by `TemporalFrameInputs`), Frame Generation SDKs sit behind `IFrameGenerationBackend` over a shared D3D11/D3D12 NT-handle and fence bridge, and low-latency SDKs sit behind `ILatencyBackend` under `LatencyManager`.

<details>
<summary>Pipeline diagram and subsystem map</summary>

```mermaid
flowchart TD
    Game["Elite Dangerous (Cobra D3D11)"] --> Proxy["dxgi.dll Proxy, StateFilter & StationOpt"]
    Proxy --> Census["Frame Capture, Camera Latch & Halton Jitter"]
    Census --> Motion["Compute MotionPass & Dynamic Trackers"]
    Motion --> Inputs["TemporalFrameInputs"]
    Inputs --> Upscaler["IUpscalerBackend (DLSS / FSR 3 & 4 / XeSS / DittoSR / TAAv2)"]
    Upscaler --> Post["Sharpen, FlareStab, BloomDither & 3-Layer Native HUD Composite"]
    Post --> Overlay["ImGui Menu (F5) & Perf HUD (F7)"]
    Overlay --> Bridge{"D3D11/D3D12 Bridge & FgRuntime"}
    Bridge -- "Off / Fail-Open" --> Present["IDXGISwapChain::Present (Flip Model)"]
    Bridge -- "Active" --> FG["IFrameGenerationBackend (FSR FG / DLSS-G)"]
    FG --> Present
    Present --> Latency["LatencyManager (Reflex / Anti-Lag 2 / XeLL) & FrameLimiter"]
```

| Subsystem | Role | Reference |
| :--- | :--- | :--- |
| Proxy, Hooks and Optimizations | DXGI/D3D11 interception, `CbMapBounce`, `ContextShadowState`, disk `ShaderCache`, `SamplerBiasManager`, `StationOpt`, Tier 1/2 shader and state passes | [`docs/runtime-subsystems-and-config.md`](docs/runtime-subsystems-and-config.md) |
| Motion Pipeline | Rigid camera+depth, skybox, cockpit tiles, Stream-Output viewmodels, Supercruise planets, rotating stations, optional `ResidualFlowPass` | [`docs/motion-pipeline-architecture.md`](docs/motion-pipeline-architecture.md) |
| Upscaler Backends | NVIDIA DLAA/DLSS, AMD FSR 3.1.2 / 4.1.2, Intel XeSS 3.0.2, DittoSR 0.7.0, TAA / TAAv2 | [`docs/shared-temporal-inputs.md`](docs/shared-temporal-inputs.md), [`docs/taa-v2-architecture.md`](docs/taa-v2-architecture.md) |
| Low-Latency and Pacing | `LatencyManager`, D3D11 Flip Model, Waitable SwapChain, `MaxFrameLatency`, Reflex/PCL, Anti-Lag 2, XeLL, `FrameLimiter` | [`docs/phase-17-low-latency-framework-research.md`](docs/phase-17-low-latency-framework-research.md) |
| D3D12 Interop and FG | Shared NT handles, fences, RGBA16F UI packing, Flip-model D3D12 overlay swapchain | [`docs/phase-13-d3d11-d3d12-interop-research.md`](docs/phase-13-d3d11-d3d12-interop-research.md) |

</details>

## Building from source

### Prerequisites

- Windows 10/11 x64
- Visual Studio 2022 with Desktop development with C++ (MSVC x64 toolchain and Windows SDK)
- CMake 3.25 or newer
- Python 3 (for build-time shader precompilation, asset baking, and optional SDK fetching)

You can install Git, CMake, and Visual Studio Build Tools automatically with:

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File .\install-build-requirements.ps1
```

### Build and test

From an **x64 Native Tools Command Prompt for VS 2022** (or x64 Developer PowerShell):

```powershell
git clone https://github.com/filispeen/EDPE.git
cd EDPE
git submodule update --init --recursive

cmake -S . -B build -A x64
cmake --build build --config Release --parallel
ctest --test-dir build -C Release --output-on-failure
```

Compiled binaries are written to `build/Release/dxgi.dll` and staged with available runtime DLLs in `build/stage/`.

<details>
<summary>Optional vendor SDKs, CMake flags, and cross-platform shader checks</summary>

Vendor SDKs are optional; omitting one disables that backend without breaking the build:

- **NVIDIA NGX / DLSS SDK** (`v310.9.16`): place under `external/DLSS`.
- **NVIDIA Streamline SDK**: place under `external/streamline` to enable `EDPE_ENABLE_STREAMLINE`.
- **AMD FidelityFX SDK v2.4.0 and Agility SDK**: run `python tools/fetch_fsr4_runtime.py --ffx-only` (and `--agility-only` for `D3D12Core.dll` 1.616.1). Pass `-DEDPE_REQUIRE_FSR4=ON` to treat missing FSR 4 inputs as a configure error.
- **Intel XeSS SDK 3.0.2**: fetched automatically by default (`-DEDPE_AUTO_FETCH_XESS=ON`, verified by pinned SHA-256). Pass `-DEDPE_AUTO_FETCH_XESS=OFF` for offline builds or `-DEDPE_REQUIRE_XESS=ON` in CI.
- **Build flags**: `-DEDPE_ENABLE_LTCG=ON` (default), `-DEDPE_PRECOMPILE_MOTION_SHADERS=ON` (default), `-DEDPE_ENABLE_ASAN=OFF`.

To check Wine/Proton HLSL compatibility and `MotionPass` precompilation scripts on any OS:

```bash
python3 tests/check_linux_shaders.py
python3 tests/test_compile_motion_shaders.py
```

</details>

## Documentation

- [`STATUS.md`](STATUS.md): Verified test results, current release status, and milestone logs.
- [`PLAN.md`](PLAN.md): Full 19-phase technical roadmap.
- [`AGENTS.md`](AGENTS.md): Architecture boundaries and engineering rules.
- [`docs/runtime-subsystems-and-config.md`](docs/runtime-subsystems-and-config.md): Full `edpe.ini` reference and runtime subsystems.
- [`docs/motion-pipeline-architecture.md`](docs/motion-pipeline-architecture.md): Motion vectors, dynamic trackers, and `ResidualFlowPass`.
- [`docs/phase-17-low-latency-framework-research.md`](docs/phase-17-low-latency-framework-research.md): Low-latency and frame pacing architecture (Phases 17.1 to 17.5).
- [`docs/elite_dangerous_optimization_roadmap.md`](docs/elite_dangerous_optimization_roadmap.md): Tier 1, Tier 2, and research optimization backlog.
- [`docs/game_update_checklist.md`](docs/game_update_checklist.md): Updating offsets, RVAs, and shader hashes after Elite Dangerous patches.

## Acknowledgments

- **DoctorEvil**: AMD FSR 4.1.2 D3D11/D3D12 bridge implementation, resource lifecycle optimization, and runtime packaging.
- **[Vancete/DittoSR](https://github.com/Vancete/DittoSR)** (MIT License, derived from Qualcomm Snapdragon GSR 2 under BSD 3-Clause): Native D3D11 SM 5.0 temporal upscaler shaders and algorithm.
- **[characterecho-sean/edvr-unofficial-patch](https://github.com/characterecho-sean/edvr-unofficial-patch)**: Reference for depth discovery and motion injection in Cobra.
- **[ocornut/imgui](https://github.com/ocornut/imgui)**: Dear ImGui overlay.
- **NVIDIA NGX / Streamline SDK**, **AMD FidelityFX SDK**, and **Intel XeSS SDK**.

*світла пам'ять соні, моїй любій кішці яка померла 24 жовтня 26-го року около 1:00 AM, день коли вона помирала і останній раз в своєму житті лежала у мене на ногах поки я працював над цим проєктом*