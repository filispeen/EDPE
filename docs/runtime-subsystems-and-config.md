# EDPE Runtime Subsystems, Platform Hardening & Configuration Reference

**Updated:** 2026-12-18 (initial audit: 2026-11-28)  
**Scope:** Upstream Cobra Camera Injection, CB Map Bounce Pool, Sampler Mip Bias, Post-Upscale Sharpening, Native 3-Layer `UiLayer`, Low-Latency Framework & Game FPS Limiter, Custom Loading Screen Mesh, Platform Hardening, and complete `edpe.ini` reference.  
**Status:** `VERIFIED` (Directly audited against `src/` on branch `feat/phase-17`).

---

## 1. Upstream Cobra Camera Jitter Injection (`src/cobra_camera_inject.h`)

Alongside D3D11 constant-buffer jitter injection (`observedUnmap` on 5376-byte `CB0` and 192/208-byte `cb0`), EDPE supports an optional **upstream Cobra engine camera injection route** controlled by `[Jitter] Mode = auto | d3d11 | upstream`:

- **Target Sites (`EliteDangerous64.exe`):**
  - Odyssey 4.5.x (build `337764`, primary): `kViewConstRefreshEntryRva337764 = 0x0594B70` (view-constant refresh entry, camera in `R8`)
  - Odyssey 4.5.x (build `337574`): `kViewConstRefreshEntryRva337574 = 0x0594BB0` (camera in `R8`)
  - Odyssey 4.5.0.0 ("Law & Disorder", build `337337`): `kViewConstRefreshEntryRva45 = 0x0594B10` (camera in `R8`)
  - Odyssey `<= 4.4` (legacy fallback): `kViewConstRefreshEntryRvaLegacy = 0x05921F0` (camera in `RCX`) and `kViewConstRefreshSiteRva = 0x0592300`
- **Fail-Open Safety (`WriteFaultTracker`):** Tracks write faults across a sliding **5,000 ms** window. Reaching `kThreshold = 8` faults permanently stands down upstream injection (`g_gate = 0`) and automatically falls back to the D3D11 constant-buffer injection path.
- **Clean Unjitter Flush (`InjectedCameraSet`):** A zero-allocation bounded set (`kCapacity = 16`) records every camera pointer that received transient upstream jitter. On the first non-injected refresh (jitter off, stand-down, or map/FSS `GuiFocus 6..9`), `consumeForFlush()` raises Cobra's dirty bits (`0x4 | 0x8` at `camera + 0x250`) once so Cobra recomputes a clean unjittered projection matrix.
- **Shader Classification Constants:** Identifies deferred lighting (`VS 0x7E38A6AA1269C901`, `PS 0x7CECABDE34FFBE9E`) and full-screen map/holo-canvas shaders (`VS 0xF576B509683F05FC` / legacy `0x12382D2EA45E9632`, `PS 0x855C469156AB997F`, `VS 0x9B1195D037242B7A` / legacy `0xC31238331D8AC3D4`).

---

## 2. Adaptive Constant-Buffer `Map(WRITE_DISCARD)` Bounce Pool (`src/cb_map_bounce.h`)

Under DXVK (Wine/Proton) and certain write-combined (WC) BAR GPU drivers, `D3D11_USAGE_DYNAMIC` constant buffers reside in uncached WC memory where CPU reads are ~100× slower (`3,000–20,000+ ns/KB`) than cached RAM (`20–300 ns/KB`).

- **Mechanism (`CbMapBounce`):** Maintains an **8-slot** (`kSlotCount = 8`, max `65,536 B`, 64-byte-aligned with 64-byte guard margins) cached RAM bounce pool for eligible constant buffer sizes (`192 B`, `208 B`, `272..4096 B`, `5360 B`, `5376 B`).
- **Operation:** When active, `observedMap(WRITE_DISCARD)` returns a cached RAM slot; `observedUnmap` reads and mutates the cached slot (camera extraction + jitter injection), then flushes once with a sequential `memcpy` to the real WC pointer right before calling the original `Unmap`.
- **Auto-Detection (`[Pipeline] MapBounceMode = auto | on | off`):**
  - Under Wine/Proton: automatically enabled immediately.
  - On native Windows (`Auto`): probes `kAutoSampleCount = 16` reads; enables automatically if average read latency exceeds `kSlowReadThresholdNsPerKb = 2000 ns/KB`.
  - **Fail-Open Trip:** Any unexpected remap, cross-context mismatch, or unclosed map at `Present` trips `MapBounceTrip` (`Remap`, `Present`, `Context`) and disables bouncing safely.

---

## 3. Lock-Free Sampler Mip LOD Bias & Anisotropy (`src/sampler_bias_manager.h/.cpp`)

When rendering below native resolution (Super Resolution), textures become blurry unless `MipLODBias` is shifted negative to match output-resolution mip density.

- **Tracking & Remapping (`SamplerBiasManager`):** Tracks up to **512** eligible game samplers (`!isComparison && (isLinearMip || isAnisotropic) && MaxLOD > 0.5f`) created via `CreateSamplerState`, and remaps them lock-free in `PSSetSamplers` using atomic variant pointers.
- **Live Bias Formula (`computeLiveMipLodBias`):**
  - Bypass (`backend == 0`): `0.0f`
  - Native 1.0× TAA (`backend == 3` and `ratio >= 0.99`): clamped to `[-0.25, +2.0]` to prevent grazing-angle mip aliasing (`nativeTaaBiasGuard`).
  - Super Resolution (`ratio < 1.0`): `clamp(log2(renderWidth / outputWidth) + userOffset, -3.0, +2.0)`.
- **Forced 16× Anisotropy (`[TAA] ForceAniso16x=1`):** Optionally upgrades eligible tracked samplers to 16× anisotropic filtering via cached variant keys.

---

## 4. Native 3-Layer `UiLayer` & Post-Upscale Sharpening (`src/ui_layer.h/.cpp`, `src/sharpen_pass.h/.cpp`)

### Native-Resolution 3-Layer `UiLayer`
Replaces simple diff-only UI extraction with live native-resolution draw redirection:
- **Three Offscreen Layers (Output Resolution):**
  - `hdrLayerTex_` (`DXGI_FORMAT_R16G16B16A16_FLOAT`): Linear cockpit HUD emission (`.rgb`) and accumulated transmittance $T = \prod(1-\alpha)$ (`.a`).
  - `ldrLayerTex_` (`DXGI_FORMAT_R8G8B8A8_UNORM`): Tonemapped HUD + 2D menu UI emission.
  - `multLayerTex_` (`DXGI_FORMAT_R8G8B8A8_UNORM`): Multiplicative backdrop darkening under cockpit panels.
- **Tonemap Re-Issue (`beginTonemapReissue` / `endTonemapReissue`):** Replays Cobra's exact bound tonemapper (`LUT`, exposure `CB`, `zeroBloomTex_`) on `hdrLayerTex_` (`E = T(H)`), paired with `blackFloorCs_` to subtract the filmic black floor accurately.
- **Specialized Sub-Features:**
  - **3D Ship/Target Hologram Remap (`beginHoloRemap`):** Lazily patches hologram pixel shaders (`cb13`) to remap `SV_Position` and Sobel edge radius when rendering at native output resolution during Super Resolution.
  - **Supercruise Speed Bars (`beginSupercruiseBars`):** Geometry Shader expanding 1-pixel `LINELIST` supercruise bars into antialiased strips at native resolution.
  - **On-Foot Helmet Visor Delta (`setVisorDeltaSrvs`):** Composites `(tVisorLdr - tCleanLdr) * atten` post-upscale (`EID 18188`) to eliminate skybox camera-rotation ghosting trails.
  - **Dual Composite Paths:** `composite()` (compute UAV) or `compositeToRtv()` (direct pixel shader RTV without intermediate copy), with integrated sharpening and `TonemapTuning`.

### Standalone `SharpenPass` (`src/sharpen_pass.h/.cpp`)
- Full-screen triangle VS/PS sharpening pass supporting both HDR (`R11G11B10_FLOAT`, `R16G16B16A16_FLOAT`, `R32G32B32A32_FLOAT`) and LDR (`R8G8B8A8_UNORM`, `B8G8R8A8_UNORM`, `R10G10B10A2_UNORM`) targets.
- Runs post-upscale (`Upscaler.Sharpness`), keeping AMD FSR's internal RCAS disabled (`dispatchDesc.enableSharpening = false`) so sharpening behavior is consistent across backends.

---

## 5. Low-Latency Framework & Post-`Present` Game FPS Limiter (`src/latency_manager.h/.cpp`, `src/frame_limiter.h/.cpp`)

- **Single-Owner Pacing Arbiter (`LatencyManager`):** Resolves one authoritative sleep/cap owner per frame (zero double-sleep invariant) across Streamline Reflex (`DLSS-G`), standalone `ILatencyBackend` (`NvidiaReflexD3D11Backend` via dynamic `nvapi64.dll` and `AmdAntiLag2D3D11Backend` via header-only `ffx_antilag2_dx11.h`), `FrameLimiter`, and automatic stand-down (`DXGI_PRESENT_TEST`, loading screens, pause/modal menus, occluded windows, and sustained `< 15 FPS` watchdog).
- **Native D3D11 Flip Model (`src/d3d11_flip_model.h`) & Queue Cap (`src/max_frame_latency.h/.cpp`):** Upgrades Borderless D3D11 swapchains to `DXGI_SWAP_EFFECT_FLIP_DISCARD` + `ALLOW_TEARING` by default on supported Windows 10 1607+/11 (`[Latency] D3D11FlipModel=1`, `FlipBufferCount=2..3`, auto-bypassed on older Windows, Wine/Proton, and RenderDoc) and provides a fallback `IDXGIDevice1::SetMaximumFrameLatency` hook (`[Latency] MaxFrameLatency=0..3`, automatically restored to Cobra's value when Reflex, Anti-Lag 2, or FG is active).
- **Precision Game FPS Limiter & VRR Auto-Cap (`FrameLimiter`):** Caps rendered simulation/game FPS (`[FrameLimiter] GameFpsLimit`, range `10.0..500.0` FPS, `0 = Off`) using Win32 `CreateWaitableTimerExW(..., CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, ...)` (spin margin `1.5 ms`; fallback `2.5 ms`; minimum kernel sleep `0.5 ms`; periodic phase rebase every `65,536` frames), with optional VRR-safe auto-capping (`[FrameLimiter] VrrAutoCap=1`, dividing by FG multiplier) and loading stand-down (`StandDownOnLoading=1`).

---

## 6. Custom Loading Screen Mesh Replacer (`src/loading_mesh.h/.cpp`, `tools/bake_loading_mesh.py`)

- **Binary Format (`EDPM` v1):** `tools/bake_loading_mesh.py` bakes `src/assets/loading_character.fbx` at CMake configure/build time into `src/assets/loading_dancer.bin`, embedded into `dxgi.dll` via `src/loading_mesh.rc` (`EDPE_HAVE_EMBEDDED_LOADING_MESH=1`).
- **Structure:** 32-byte `LoadingMeshHeader` (`magic = 0x4D504445`), 56-byte `LoadingMeshVertex` (pos, normal, tangent, UV, 4 bone indices/weights), `uint16_t` indices, and row-major 3×4 bone animation frames (up to `kMaxLoadingMeshBones = 48`).
- **Runtime Replacement:** Matches Cobra's spinning loading hologram (`kLoadingScreenHoloIndexCount = 231870` on Commander loading screens, or all loading holograms when `DancerAllHolograms=1`) in `DrawIndexedInstanced` and substitutes EDPE's skinned vertex shader (`cb2_` bone palette) while reusing Cobra's hologram pixel shader. Controlled via `[LoadingScreen]` in `edpe.ini`.
- **Elite Dangerous 4.5 (build 337337) RE Findings (`VERIFIED` 2026-12-13 via RenderDoc captures `4.5Loading-frame10547.rdc` & `4.5Loading-frame30227.rdc`):**
  - **Shifted CB1 & Shader Digests:** Shrinking `cb1` from 336 to 335 rows shifted the hologram VS render-origin read (`cb1[275]` -> `cb1[274]`) and PS lighting reads (`cb1[277..279]` -> `cb1[276..278]`), changing DXBC header digests:
    - VS: `85c510ee-eee8af00-72ea964b-915a7889` (`<= 4.4`) -> `2a5762aa-c2799fc6-ab6764bd-bc2ea9a4` (`4.5+`)
    - PS: `cdb8de4c-3ba248aa-bf32bb26-864a5b22` (`<= 4.4`) -> `459acbe1-65046491-144e7406-1f610d96` (`4.5+`)
  - **Ship Loading Screens (`4.5Loading-frame10547.rdc`, EID 75/76):** Ship holograms render with smaller `t33` instance scale (e.g. `0.043` vs `0.8` for Commander) and multiple submesh draws sharing `startInstance` (`indexCount = 90669` + `13632`). `LoadingMeshReplacer` normalizes turntable scale to `kLoadingScreenTurntableScale = 0.8f` when `cbOrigin == (0,0,0)` and `instPos` is near `(0, 0.2, 2.0)`, and suppresses secondary submeshes in the same frame/instance after replacing the first draw.

---

## 7. Platform Hardening & Diagnostics

- **GPU Vendor Spoof Guard (`src/gpu_vendor.h`):** `classifyGpuVendor()` inspects the adapter description before trusting PCI `VendorId`, and explicitly detects DXVK/Proton's spoofed AMD device ID (`VendorId == 0x10DE && DeviceId == 0x1586` under Wine) so AMD GPUs under Proton are never misclassified as NVIDIA.
- **Wine-Safe Atomic File Writes (`src/atomic_file.h`):** `replaceFileAtomicWithOps()` attempts `FileRenameInfoEx` + `FILE_RENAME_FLAG_POSIX_SEMANTICS`, latches `g_posixRenameUnsupported` once if Wine or an older filesystem returns `INVALID_PARAMETER` / `NOT_SUPPORTED` / `CALL_NOT_IMPLEMENTED` (or `FALSE` with `ERROR_SUCCESS`), and falls back cleanly to `MoveFileExW`.
- **Crash Logger (`src/crash_logger.h/.cpp`):** Installs an SEH unhandled-exception filter writing minidumps and stack traces beside `EliteDangerous64.exe` (unit-tested in `crash_logger_test`).
- **Sub-Pass Profiler (`src/profiler.h`):** Gated by `[Overlay] EnableProfiler=1`, records per-pass CPU/GPU timings for the `F5`/`F7` diagnostic views.

---

## 8. Complete `edpe.ini` Configuration Reference (`VERIFIED` in `src/config.h`)

| Section | Key | Default | Description |
| :--- | :--- | :---: | :--- |
| `[Upscaler]` | `Backend` | `0` | `0`=Native (Bypass), `1`=NVIDIA DLSS/DLAA, `2`=AMD FSR 3.1.2, `3`=Modded TAA (TAAv2), `4`=TAA, `5`=AMD FSR 4.1.2, `6`=DittoSR 0.7.0, `7`=Intel XeSS 3.0.2 |
| `[Upscaler]` | `Mode` | `0` | `0`=Native, `1`=Native AA, `2`=Quality, `3`=Balanced, `4`=Performance, `5`=Ultra Performance |
| `[Upscaler]` | `Preset` | `0` | NVIDIA DLSS preset (`0`=Auto, `5`=E, `10`=J, `11`=K, `12`=L, `13`=M) |
| `[Upscaler]` | `AutoSyncEliteConfig` | `1` | Auto-sync Elite `Custom.*.fxcfg` `<SSAAMultiplier>` |
| `[Upscaler]` | `PreserveNativeUi` | `1` | Separate and composite native-resolution UI (`UiLayer` / `UiCompositePass`) |
| `[Upscaler]` | `PreserveCockpitHud` | `1` | Intercept and composite cockpit holographic HUD at native resolution |
| `[Upscaler]` | `BloomDither` | `1` | TPDF IGN bloom dithering before 8-bit output (`tonemap_dither.h`) |
| `[Upscaler]` | `HdrInput` | `0` | Feed linear HDR pre-tonemap scene color to upscaler when supported |
| `[Upscaler]` | `Sharpness` | `0.0` | Post-upscale sharpening strength (`0.0..1.0`) |
| `[Upscaler]` | `FsrVelocityFactor` | `0.50` | AMD FSR 3.1.2 `FVELOCITYFACTOR` (`0.0..1.0`) |
| `[Upscaler]` | `MipLodBiasOffset` | `0.00` | Additional user offset added to automatic `MipLODBias` (`-2.0..+2.0`) |
| `[TAA]` | `MinAlpha` / `MaxAlpha` | `0.045` / `0.25` | TAAv2 temporal blend weight bounds |
| `[TAA]` | `BaseGamma` / `LockMaxGamma` | `1.25` / `2.25` | TAAv2 variance-clipping bounds |
| `[TAA]` | `RcasSharpness` | `0.30` | TAAv2 non-feedback Post-RCAS sharpness |
| `[TAA]` | `ForceAniso16x` | `1` | Force 16× anisotropic filtering on eligible samplers while TAAv2 is active |
| `[TAA]` | `DebugView` | `0` | TAAv2 debug view (`DEV=1`: `0`=Off, `1`=Disocclusion, `2`=ThinFeatureLock, `3`=LumaInstability, `4`=SampleCount) |
| `[DittoSR]` | `Preset` / `FrameWeight` / `Sharpness` / `SharpenMode` / `AntiShimmer` / `History10Bit` / `DebugView` | `0` / `1.00` / `0.60` / `0` / `-1.00` / `0` / `0` | Native D3D11 SM 5.0 DittoSR 0.7.0 reconstruction, sharpening (`0`=CAS, `1`=RCAS, `2`=Off), and `DEV=1` debug view controls |
| `[FrameGeneration]` | `Backend` | `0` | `0`=Off, `1`=AMD FSR Frame Generation, `2`=NVIDIA DLSS-G |
| `[FrameGeneration]` | `Multiplier` | `2` | Target FG multiplier (`2..4`, capability-gated) |
| `[FrameGeneration]` | `DynamicMfg` / `DynamicTargetFps` | `0` / `0.0` | NVIDIA Dynamic Multi Frame Generation toggle & target FPS (`0..1000`) |
| `[FrameGeneration]` | `ReflexBoost` / `DilateMvec` / `DlssgPreset` | `0` / `0` / `3` | Streamline Reflex Boost, FG motion-vector dilation, and DLSS-G preset (`1`=A, `2`=B, `3`=C default) |
| `[FrameLimiter]` | `GameFpsLimit` | `0.0` | Async post-`Present` Game FPS cap (`0`=Off, `10..500`) |
| `[FrameLimiter]` | `VrrAutoCap` / `StandDownOnLoading` | `0` / `1` | Automatic VRR-safe cap below display refresh rate (divided by FG multiplier) and loading-screen stand-down |
| `[Latency]` | `Mode` | `0` | Standalone Low Latency (`0`=Off, `1`=On [NVAPI Reflex / AMD Anti-Lag 2], `2`=On+Boost [NVIDIA; syncs `ReflexBoost=1`]) |
| `[Latency]` | `D3D11FlipModel` / `FlipBufferCount` | `1` (Win10 1607+/11) / `2` | Native D3D11 Flip Model (`PRES-01`) in Borderless (auto-bypassed on older Windows/Wine/RenderDoc) & buffer count (`2..3`) |
| `[Latency]` | `MaxFrameLatency` / `FlashIndicator` | `0` / `0` | `IDXGIDevice1::SetMaximumFrameLatency` fallback (`0`=game default, `1..3`, Windows-only) & `DEV=1` Reflex Flash Indicator |
| `[Jitter]` | `Enabled` / `InvertX` / `InvertY` / `SwapXY` / `Scale` | `1` / `0` / `0` / `0` / `1.0` | Subpixel Halton jitter controls |
| `[Jitter]` | `PhaseCount` | `8` | Base Halton phase count (auto-scaled upward for Super Resolution / TAAv2) |
| `[Jitter]` | `Mode` | `auto` | Injection route: `auto` (Upstream Cobra -> D3D11 CB fallback), `d3d11`, `upstream` |
| `[Jitter]` | `LogEnabled` / `LogInterval` / `LogFlushMs` | `0` / `10` / `1000` | Jitter logger controls |
| `[Jitter]` | `DebugView` / `DebugSensitivity` / `DebugThreshold` / `DebugMode` | `0` / `1.5` / `0.02` / `0` | Subpixel jitter debug pass settings (`F5 -> Debug -> Debug View` / `F9` when `DEV=1`) |
| `[HUD]` | `DebugView` / `DebugOpacity` / `DebugThreshold` / `DebugMode` | `0` / `1.0` / `0.02` / `0` | Cockpit HUD & UI debug view (`0..4`) |
| `[Motion]` | `ZeroMotion` / `InvertX` / `InvertY` / `Scale` | `0` / `0` / `0` / `1.0` | Motion vector debug/tuning overrides |
| `[Motion]` | `ResidualFlow` / `StationMotion` | `0` / `1` | Sparse coarse-to-fine residual optical flow (Modded TAA / AMD FSR only) and rotating starport motion tracking |
| `[Motion]` | `EmissiveReactive` / `EmissiveReactiveScale` | `1` / `0.85` | Enable and scale emissive RTV3 reactive mask contribution |
| `[Optimizations]` | `OptimizedStations` / `OptimizedStationSunShadows` | `1` / `1` | Build-gated hangar exterior culling and D16 sun shadow cascade skip while sealed inside a closed hangar |
| `[Overlay]` | `ShowPerfOverlay` / `Corner` / `Scale` / `UiScale` / `PosX` / `PosY` | `0` / `0` / `1.0` / `1.0` / `-1` / `-1` | Performance Telemetry HUD (`F7`) & Dear ImGui (`F5`) scaling/position |
| `[Overlay]` | `MenuPosX` / `MenuPosY` / `MenuWidth` / `MenuHeight` | `-1.0` | Persisted `F5` menu geometry |
| `[Overlay]` | `CaptureOverlayInComparison` / `EnableProfiler` / `DEV` | `0` / `0` / `0` | Benchmark HUD stamp, sub-pass profiler, Developer Mode (`F5 -> Tuning`, `F5 -> Debug -> Debug View`, `F9`) |
| `[Appearance]` | `Preset` / `ColorTheme` / `ColorMode` / `CustomColors` / `Menu*` / `Hud*` / `Frost*` | `0` / `1` / `0` / `0` | F5/F7 UI appearance presets, colors, Kawase frosted-glass blur, and modular layout overrides (`ui_theme.cpp`) |
| `[Pipeline]` | `DebugView` / `MapBounceMode` | `0` / `auto` | Pipeline debug view & CB `Map(WRITE_DISCARD)` bounce mode (`auto`/`on`/`off`) |
| `[RenderDoc]` | `EnableAnnotations` / `ForceAnnotations` | `1` / `0` | D3D11/D3D12/Vulkan debug markers (`ForceAnnotations=1` forces markers even without `renderdoc.dll`) |
| `[Input]` | `WrapDirectInputMouse` / `WrapDirectInputKeyboard` | `1` / `1` (`0` on Wine) | DirectInput8 isolation when ImGui menu is open |
| `[Proxy]` | `ChainDxgiDll` | *(empty)* | Optional chained DXGI DLL (e.g. `dxgi_reshade.dll`) loaded via `LoadChainedOrSystemDll` |
| `[Proxy]` | `ChainD3D11Dll` | `1` | Create the game device through a `d3d11.dll` in the game folder (EDHM / 3Dmigoto) and hook the real device underneath it; `0` = always use the system DLL |
| `[LoadingScreen]` | `DancerEnabled` / `DancerSpin` / `DancerAllHolograms` / `DancerSpeed` | `1` / `1` / `0` / `1.0` | Custom animated loading-screen hologram mesh replacer controls |
| `[Diagnostics]` | `CameraTrace` / `CameraTraceMaxFrames` / `CameraTraceMvReadback` / `CameraTraceOnFootOnly` | `0` / `300` / `0` / `1` | Frame-by-frame camera/MV trace logging (also overridable via `EDPE_CAMERA_TRACE*` env vars) |
| `[Discord]` | `Enabled` / `ShowDetails` | `1` / `0` | Discord Rich Presence integration and upscaler/resolution detail toggle |
| `[Update]` | `CheckForUpdates` / `Nexus` | `1` / `0` | Startup update checker (`0`=GitHub Releases, `1`=Nexus Mods; `F1` opens download page during 7s popup) |
