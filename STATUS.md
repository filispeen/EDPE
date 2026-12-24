# EDPE Status — Elite Dangerous Performance Enhanced

**Last updated:** 2026-12-20
**Last updated:** 2026-12-20

This file documents **verified facts only**. Unverified claims, hypotheses, or speculative results are not recorded here. See `AGENTS.md` and `PLAN.md` for project governance and roadmap.

---

## Repository

- **Target version:** `v0.10.0` (branch `master`; build version string injected by CI from Git tag when released)
- **Target version:** `v0.10.0` (branch `master`; build version string injected by CI from Git tag when released)
- **Git tags:** `v0.0.1` (initial roadmap), `v0.1.0` (verified in-game NVIDIA DLAA), `v0.2.1` (verified in-game DLSS SR, native UI protection, auto render scaling), `v0.3.5` (verified in-game AMD FSR 3.1.2 Native AA & SR, Performance HUD, input leak isolation), `v0.4.0` (verified in-game native D3D11 TAA reconstruction backend, HUD scaling and mouse dragging), `v0.4.1` (verified in-game native TAA stabilization, subpixel de-jittering, Karis clipping, cockpit depth stabilization), `v0.4.4` (verified in-game analytical skybox/star rotational motion vectors at infinity, elimination of star erasure during ship maneuvers, star bloom/corona motion coherence and artifact resolution across all reconstruction backends), `v0.4.6` (verified in-game canopy reflection sub-camera filtering, elimination of TAA docked station pulsing, adaptive stationary variance scaling, Performance HUD mouse cursor isolation when overlay is closed), `v0.4.7` (HOTAS/DirectInput isolation), `v0.4.8` (hot-path CPU overhead elimination), `v0.4.9` (crash logger and diagnostics subsystem), `v0.4.10` (AMD driver 26.10.1 FSR fix & UI scale slider), `v0.5.0` (cross-device scene rendering & DXGI Keyed Mutex, native UI composite pass, auxiliary camera/eye probe filtering, 2nd-order kinematic probe filter, pilot camera projection fallback, sharpening control), `v0.6.0` (real-time frametime graph in Performance HUD, multi-backend automated comparison benchmark with warmup & HUD stamp, 66.66ms telemetry & profiler rate limiting, DEV mode toggle in edpe.ini gating F8/F9 binds, sticky window footer with interactive author link), `v0.7.0-rc1`–`v0.7.0-rc3` / `v0.7.0` (cockpit holographic HUD live draw redirection & compute composite `UiLayer`, HUD debug view in F8 debug window, ImGui overlay refactor with ProggyForever vector font, cross-device Keyed Mutex synchronization, color source debounce, `CodeHook`/`VTableHook` D3D11 hook hot-path CPU optimization, EDO row-major deferred lighting/shadow/clustered CB2 jitter fixes, distant decal & on-foot hangar camera/HUD fixes), `v0.7.1` (hot-path CPU/GPU optimization, Preset E, `EnableProfiler=1` sub-pass profiling), `v0.7.2` (on-foot tool/rifle viewmodel sub-pass jitter coherence and 208B scaled `cb0` support, planetary ring HUD-layer isolation, on-foot helmet visor post-upscale delta composition, Smooth Motion auxiliary device isolation and context hook race hardening), `v0.7.3`–`v0.7.5-rc1` (Linux/Wine/Proton startup & ABI hardening, RenderDoc In-App API & debug annotations, linear-light HUD tonemapped composite `T(H) + F*T`, bloom/flare ghosting fixes, built-in FXAA/MLAA/SMAA blocking during reconstruction), `v0.8.0-beta`–`v0.8.0` (D3D11/D3D12 interop & Frame Generation, display-resolution reconstruction + borderless linear blit), `v0.8.1` (DLSS Presets L/M & 4.5 Auto defaults, Residual Flow bypass on DLSS), `v0.8.2` (on-foot DLSS-G HUD ghosting fix #50, 16-slot deferred viewport jitter tracking, `Status.json` background poller, `StationMotion` toggle, AO warning, `CbMapBounce` guard pages), `v0.8.3` (Elite Dangerous 4.5.0.0 "Law & Disorder" 5360B `cb1` & Cobra camera hook compatibility #53, planetary atmosphere NDC offset fix), `v0.8.4` (Elite Dangerous 4.5 build 337337 shader hashes for HUD, holograms, and motion trackers)
- **Build artifacts:** Consolidated `dxgi.dll` deployed beside `EliteDangerous64.exe`; staged in `build/stage/` (CI releases also publish dual `EDPE(<tag>).zip` packages for GitHub `Nexus=0` and Nexus Mods `Nexus=1`, plus `EDPE(<tag>)-DEBUG.zip` with `dxgi.pdb`/`dxgi.map`)
- **Source:** `src/` contains modular C++ modules (`capture_format.h`, `camera_delta.h`, `camera_trace.h`, `temporal_inputs.h`, `upscaler_backend.h/.cpp`, `motion_pass.cpp`, `residual_flow_pass.cpp`, `weapon_motion.cpp`, `celestial_motion.cpp`, `station_motion.cpp`, `ngx_context.cpp`, `amd_fsr4_engine.cpp`, `intel_xess_engine.cpp`, `dittosr_pass.cpp`, `taa_pass.cpp`, `sharpen_pass.cpp`, `linear_blit_pass.cpp`, `flare_stab.h`, `tonemap_dither.h`, `ui_layer.cpp`, `ui_composite_pass.cpp`, `ui_theme.cpp`, `ui_blur_pass.cpp`, `frame_limiter.cpp`, `d3d11_flip_model.h`, `max_frame_latency.cpp`, `pacing_metrics.h`, `latency_manager.cpp`, `latency_backend.h`, `nvapi_reflex_backend.cpp`, `amd_antilag2_backend.cpp`, `loading_mesh.cpp`, `shader_cache.cpp`, `context_state_shadow.h`, `station_opt.cpp`, `station_opt_hooks.cpp`, `discord_rpc.cpp`, `update_checker.cpp`, `renderdoc_support.cpp`, `d3d12_bridge.cpp`, `d3d12_presenter.cpp`, `fg_backend.cpp`, `fg_ui_pack_pass.cpp`, `amd_fsr_fg_backend.cpp`, `amd_fsr_fg_logic.h`, `nvidia_sl_fg_backend.cpp`, `fg_integration.cpp`, `vtable_hook.h`, `code_hook.h`, `crash_logger.cpp`, `version.cpp`, etc.); `tools/` contains build/SDK/RE helpers (`bake_loading_mesh.py`, `compile_motion_shaders.py`, `fetch_ffx_dx11.py`, `fetch_fsr4_runtime.py`, `fetch_xess_runtime.py`, `findedpeoffsets.java`, `remap_dxbc_hashes.py`, `rdoc_export.py`, `ngx_probe/`)
- **Test suite:** 69 automated CTest targets (68 when NGX+Streamline SDKs are omitted) plus 2 Python CI checks (`tests/check_linux_shaders.py`, `tests/test_compile_motion_shaders.py`)
- **Test suite:** 69 automated CTest targets (68 when NGX+Streamline SDKs are omitted) plus 2 Python CI checks (`tests/check_linux_shaders.py`, `tests/test_compile_motion_shaders.py`)

---

## Roadmap phase status

| Phase | Status | Current state |
|-------|--------|---------------|
| 0. Reconnaissance | **Substantially complete; ongoing** | Target is Elite Dangerous Odyssey's 2D D3D11 path. Executable imports, swapchain (2560×1440, R8G8B8A8_UNORM), proxy behavior, MRT layout, and render resources investigated and documented. |
| 1. D3D11 injection | **Working prototype; verified in-game** | Consolidated `dxgi.dll` proxies DXGI factories, swapchains, and `Present`, and hooks D3D11 device creation. F5 ImGui overlay fully operational in-game without black screens or crashes. |
| 2. Resource census | **Substantially complete for temporal path** | D3D11 context instrumentation tracks render/depth target binds, MRT patterns, 5376-byte dynamic constant buffers, and draw calls. Full engine inventory across multi-scene transitions remains ongoing. |
| 3. Scene depth | **Verified in-game (DSV #2)** | In-game capture (2026-10-15, build 332841) confirmed DSV #2 (`DXGI_FORMAT_R32G8X24_TYPELESS`) is the authoritative scene depth buffer with reversed-Z ($B=0.025$). Decoded BMP shows coherent full-frame geometry. |
| 4. Camera and projection | **Measured & verified on GPU** | Both 5360-byte (Elite 4.5.0.0 build 337337) and legacy 5376-byte (`<= 4.4`) `cb1` scene constant buffers parsed via `parseEliteCamera()` with runtime `SceneCbLayout` auto-detection; primary scene camera latched once per frame. |
| 5. Projection jitter | **Verified & active in runtime (fail-open)** | Halton `(2,3)` subpixel offsets injected via upstream Cobra camera hook (`cobra_camera_inject.h`, `<= 4.4` RVA `0x05921F0`, `4.5+` RVA `0x0594B10` with chained `.pdata`/`UNWIND_INFO` validation) or D3D11 CB0 fallback. Fail-open stand-down when upscaler inactive; verified across DLAA/DLSS, FSR, XeSS, DittoSR, and TAAv2. |
| 6. Motion vectors | **Verified in-game (multi-source compute)** | `MotionPass` (FXC-precompiled DXBC via `compile_motion_shaders.py`) outputs `OutMotion` (`R16G16_FLOAT`), canonical `OutDepth` (`R32_FLOAT`), `OutClass` (`R8_UINT`), and `OutReactive` (`R8_UNORM`), combining rigid camera+depth, skybox rotation, `cs_cockpit_tiles`, `WeaponMotionTracker` (viewmodels, skinned NPCs with tightened occluded reversed-Z tolerance, ship attachments), `CelestialMotionTracker`, `StationMotionTracker` (3x3 Kabsch SVD), and optional `ResidualFlowPass`. |
| 7. Shared temporal input layer | **Implemented & verified** | Vendor-neutral `TemporalFrameInputs` handoff, `IUpscalerBackend`, and `UpscalerManager` coordinator implemented and unit-tested. |
| 8. NVIDIA DLAA | **Verified & working in-game** | Official NVIDIA NGX / DLSS SDK (`v310.9.16`) linked. `NgxContext` evaluates DLAA at native 2560×1440 (`MVLowRes | DepthInverted`, Preset K, LDR mode) on the finished swapchain backbuffer at `Present` before ImGui overlay rendering. Verified in-game: clean, rock-solid temporal anti-aliasing (~0.3 ms GPU time) with zero image vibration. |
| 9. NVIDIA DLSS Super Resolution | **Verified & working in-game** | `NgxContext` and `NvidiaUpscalerBackend` reconstruct low-res LDR scene target (`scene_ldr_source`) into native backbuffer with verified temporal inputs and presets (`Auto`, `J`, `K`, `L`, `M`). Reconstructed 3D world is composited under native-resolution HUD. |
| 10. True render-scale control | **Verified & working in-game** | Cobra's native Supersampling (SSAA < 1.0x) delivers true rendering workload reduction. Automatically detected via scene depth dimensions with zero manual configuration. |
| 11. AMD FSR upscaling | **Verified & working in-game** | Native D3D11 FidelityFX FSR 3.1.2 backend integrated in `AmdUpscalerBackend`. Verified in-game: supports FSR Native AA (1.0x SSAA) and FSR Super Resolution (<1.0x SSAA) with auto-exposure, inverted reversed-Z, and fail-open lifecycle. |
| 12. Native-resolution HUD | **Verified in-game (Stage 2 + Elite 4.5)** | Clean pre-HUD 3D scene color (`s_clean_hdr_scene_texture`) fed to upscaler. Cockpit HUD draws redirect live into 3-layer native `UiLayer` (`hdr`/`ldr`/`mult`) with tonemap re-issue (`T(H)` + inline black-floor read), Elite 4.5 shader hashes, station light flare temporal stabilization (`flare_stab.h`, #32), and TPDF IGN bloom dithering (`tonemap_dither.h`) before 8-bit output. |
| 13. D3D11/D3D12 interoperability | **Verified in-game (Wave 4 unified bridge)** | `D3D11D3D12Bridge` (unified shared `ID3D12Device` registry across FSR 4 / XeSS / FG, shared NT handles, shared fences, direct `MotionPass` UAV writes) and `D3D12ProxyPresenter` (child `WS_CHILD` Flip-model D3D12 swapchain overlay, resize/lifecycle hardening, RenderDoc safety guard). Measured in-game D3D12 copy overhead ~0.08 ms at 2560×1440. |
| 14. AMD Frame Generation | **Verified & working in-game (`v0.8.0+`)** | `AmdFsrFgBackend` integrates official AMD FidelityFX Frame Generation DX12 (`ffxConfigure` + `ffxDispatch` PrepareV2/FG with `amd_fsr_fg_logic.h` version negotiation), premultiplied `RGBA16F` UI packing (`FgUiPackPass`), and `FgRuntime`. Verified in Elite Dangerous Odyssey (`2x` scaling, `0.08 ms` bridge copy, automatic menu/loading stand-down). |
| 15. NVIDIA Streamline / DLSS Frame Generation | **Verified in-game (`v0.8.2+`, capability-gated)** | `NvidiaStreamlineFgBackend` integrates official Streamline v2.14.16 (`slInit`, `Reflex`, `PCL`, `DLSS-G`) with dynamic adapter capability probing. Fixed on-foot HUD ghosting (#50) and skinned on-foot viewmodel / cockpit geometry ghosting (#51, `DilateMvec=0`, PCL marker parity); fails open cleanly on unsupported GPUs (`eErrorNoSupportedAdapterFound` on RTX 3060). |
| 16. Intel XeSS, AMD FSR 4 & DittoSR upscaling | **Verified (except Intel Arc XMX)** | **AMD FSR 4.1.2** (`Fsr4Engine`, contributed by **DoctorEvil**) verified in-game on Radeon RX 7000/9000; **DittoSR 0.7.0** (`DittoSrPass`) implemented natively on D3D11 SM 5.0; **Intel XeSS 3.0.2** (`IntelXessEngine`, dynamic `libxess.dll` over `D3D11D3D12Bridge`, DP4a cross-vendor + XMX on Intel Arc) verified on DP4a (Intel Arc XMX awaiting hardware validation). |
| 17. Low-Latency, Frame Pacing & Stability | **17.1-17.5 implemented and unit-tested** | `17.1` (`PRES-01` default-on D3D11 Flip Model on Windows 10 1607+/11 + `ALLOW_TEARING` with auto-bypass on older Windows/Wine/RenderDoc, `PLAT-03` `SetMaximumFrameLatency` vtable hook with Wine/RenderDoc bypass), `17.2` (`LatencyManager` single-owner pacing arbiter, VRR Auto-Cap, loading/menu/occluded/`< 15 FPS` stand-down, F7 `0.1% Low` / `p99` / MAD `Jitter` telemetry), `17.3` (`ILatencyBackend`, standalone NVAPI Reflex D3D11, AMD Anti-Lag 2 DX11 via `ffx_antilag2_dx11.h`, F5 UI controls, `DEV=1` flash indicator), `17.4` (FG-coupled Anti-Lag 2 DX12, Streamline `InputSample`/`slReflexGetState`, opt-in `WaitableSwapChain`), and `17.5` (D3D12-only Intel XeLL) are implemented and CTest-verified. Live Windows in-game validation (PresentMon / GPUOpen FLM / AMD OSD) remains pending (`docs/phase-17-low-latency-framework-research.md`). |
| 18. Neural Rendering (DLSS-NR) & G-Buffer Reconstruction | **18.1 Live DXBC-Verified; 18.2–18.3b Implemented** | Read-only G-Buffer tracker + `DEV=1` Debug Views (`18.1`, live-verified on Elite 4.5.x Pass 23–24 DXBC: `RTV0` = `.r` perceptual roughness + `.gb` Lambert Azimuthal normal, `RTV1` = albedo, `RTV2` = `F0` + AO, 100% green `|N| in [0.99, 1.01]`), cross-vendor D3D11 reactive masking (`18.2a`, `[GBuffer] ReactiveMask=1`), opt-in pre-lighting Geometric Specular AA on `RTV0.r` (`18.2b`, `[GBuffer] GeometricSpecularAA=0`), and direct user-staged **DLSS 5 NR (`nvngx_dlssnr.dll`, NGX Feature 18)** integration (`18.3b`, `GBufferUnpackPass` + lazy `D3D11D3D12Bridge` NR slots + `UpscalerManager::evaluate()` `Render`/`Upscaled` pre-`UiLayer` hook points + `[NeuralRendering]` config & gated `Neural Rendering` tab, default `Enabled=0`); 5 CTest targets passing, awaiting live RTX 20–50 runtime probe (`docs/phase-18-dlss5-nr-abi-spec.md`). |
| 19. Third-party mod compatibility (ReShade, EDHM, 3Dmigoto) | **Implemented (`19.1`–`19.4` on `feat/phase-19`; pending live Windows/Proton validation)** | Hardened `[Proxy] ChainDxgiDll` + `ReShadeDisableLoadingCheck` + `AutoDiscoverProxy`, pre-load self-chain & DXGI re-entrancy guards (`src/system_dll.h`, `src/dxgi_proxy.cpp`), cooperative `ChainD3D11Dll` (`src/d3d11_proxy.cpp`), `nvapi64.dll` System32 isolation (`src/mod_compat.*`), unified HUD classifier + `ContextShadowState::isDepthWriteZero()` + EDHM Tier-1 & `VIS-04` structural HUD protection + custom `[HUD]` shader allowlists (`src/edhm_hud_compat.h`, `src/context_census.cpp`, `src/ui_layer.cpp`), read-only `d3dx.ini` diagnostics, `F5 -> Debug` Mod Ecosystem card + `HUD & Visuals` EDHM controls (`src/ui.cpp`), and `parse_issue_logs.py` `--- Mod Ecosystem ---` parsing. |

---

## Available diagnostics and controls

- **F5 Overlay (Tabbed & Themed):** Toggles the Dear ImGui menu (`Upscaling & FPS`, `HUD & Visuals`, `Appearance`, plus `Tuning` & `Debug` when `DEV=1`). Exposes Upscaler Backend (`Native`, `NVIDIA DLSS / DLAA`, `AMD FSR 3.1.2`, `AMD FSR 4.1.2`, `DittoSR`, `Intel XeSS`, `TAA`, `Modded TAA`), Quality Mode (`Native AA`, `Quality`, `Balanced`, `Performance`, `Ultra Performance`), NVIDIA DLSS Preset (`Auto`, `E`, `J`, `K`, `L`, `M`), `Smooth Bloom Gradients (Dither)` (`BloomDither`), `Rotating Station Motion Vectors`, `Optimized Stations (Hangar Culling)` / `Skip Sun Shadow Cascade in Hangar`, `Texture MIP Bias Offset`, Frame Generation (`Off`, `AMD FSR Frame Generation`, `NVIDIA DLSS-G` with capability-driven availability/multiplier, `Dilate Motion Vectors`, VSync warning, Rendered vs Presented FPS, Total Generated, D3D12 Copy ms), `Game FPS Limiter`, `VRR Auto-Cap (Below Display Hz)` with live computed cap readout, `Stand-Down Pacing on Loading / Menus`, `Low Latency` (`Off`, `On`, `On + Boost` auto-labeled `NVIDIA Reflex` / `AMD Anti-Lag 2` or disabled with reason), `[Windows-Only]` `D3D11 Flip Model (Borderless)` + `Flip Buffers` (`2`/`3`) & `Max Frame Latency` (`Game Default`, `1..3`), `DEV=1` `Reflex Flash Indicator` + pacing/queue diagnostics, `Loading Screen Dancer` (Elite 4.5-compatible), `Discord Rich Presence` (`Enabled`, `ShowDetails`), `Updates` (status, download button, `DEV=1` 7s popup preview), 5 UI/HUD presets + Kawase frosted blur (`ui_theme.cpp`, `UiBlurPass`), RenderDoc controls, Elite `Custom.*.fxcfg` auto-sync (preserving `<SSAAMultiplier>` on default `Mode=0` while disabling in-game AA/FSR1), asynchronous GPU timings, and `CameraTrace` / comparison diagnostics. When hidden, passes through all inputs to the game without interference.
- **Startup Update Popup (`F1`):** Displays a themed 7-second notification banner once depth discovery completes (or 15 s fallback) when a newer release exists on GitHub or Nexus Mods (`[Update] Nexus=0|1`); pressing `F1` while visible dismisses the popup and opens the download page.
- **Performance Telemetry HUD (F7 / F5):** Real-time on-screen HUD displaying FPS, `1% Low`, `0.1% Low`, `p99`, MAD `Jitter`, `Pacing` chip (`Flip/MPO` vs `BitBlt` / `D3D12 Flip`, active latency mode `Reflex` / `Reflex+Boost` / `Anti-Lag 2`, `MaxLat=1..3`, `VRR Cap`), optional driver latency breakdown (`Sim / Q / GPU ms` when available), `Presented FPS (+FG)`, active Frame Gen backend/state, game frametime, upscaler frametime, total frametime, multi-curve rolling 120-sample frametime history graph (Game: White, Upscaler: Cyan, Total: Orange with 60 FPS / 30 FPS reference lines), current GPU adapter name, GPU usage %, and dedicated VRAM usage (GB & %). Numerical values are formatted with leading space padding for flicker-free reading, with 66.66 ms (~15 Hz) rate-limited display updates. Configurable anchor position (8 positions or manual drag), toggleable in F5 menu or via F7 hotkey, persisted in `edpe.ini`.
- **Multi-Backend Comparison Benchmark:** Automated sequential capture across all upscaler backends with 5-second warmup per backend. Saves uncompressed comparison frames to `edpe-captures/comparison/` with optional HUD overlay & GPU reconstruction time stamp.
- **Developer Mode Toggle (`DEV=0` / `DEV=1`):** Configurable in `edpe.ini`; defaults to `0` (clean gamer interface hiding diagnostic tabs/tools and gating F9 / debug views).
- **Non-blocking readback:** Staging textures mapped with `D3D11_MAP_FLAG_DO_NOT_WAIT`, completely preventing render thread stalls.
- **Logging:** Detailed execution log written to `edpe.log` beside the executable.

---

## Next milestone

Phases 13–16 are implemented and verified in-game (aside from Intel Arc XMX hardware validation for XeSS and Blackwell MFG testing):
- `D3D11D3D12Bridge`, `D3D12ProxyPresenter`, and `FgRuntime` run over a unified shared `ID3D12Device` with direct `MotionPass` UAV writes (`0.08 ms` D3D12 copy at 2560×1440).
- `AmdFsrFgBackend` (`2x`, API version negotiation) and `NvidiaStreamlineFgBackend` (`Reflex`/`PCL`/`DLSS-G` with `#50`/`#51` ghosting fixes and clean fail-open on RTX 3060) are integrated.
- AMD FSR 4.1.2, native D3D11 DittoSR 0.7.0, and Intel XeSS 3.0.2 (DP4a) are integrated behind `IUpscalerBackend`, alongside Waves 1–4 CPU/GPU optimizations and `station_opt` hangar culling.

The immediate next steps are:
1. Validate **Intel XeSS XMX** path on Intel Arc hardware (and NVIDIA Blackwell MFG as hardware is available).
2. Proceed to **Phase 17 (`17.1`–`17.5` — Low-Latency, Frame Pacing & Stability: D3D11 Flip Model `PRES-01`, `SetMaximumFrameLatency` `PLAT-03`, VRR/stand-down pacing & F7 jitter telemetry, standalone NVAPI Reflex & AMD Anti-Lag 2 DX11 `PRES-02`, and FG-coupled Anti-Lag 2 DX12)** plus **P1** items in `docs/elite_dangerous_optimization_roadmap.md`.

---

## Not yet demonstrated

- Intel XeSS **XMX** kernel execution on physical Intel Arc GPUs (universal DP4a path is implemented and unit-tested).
- Live NVIDIA DLSS-G Multi Frame Generation (`3x`/`4x`) on RTX 50+ Blackwell hardware (`eErrorNoSupportedAdapterFound` on RTX 3060 test GPU).
- Live in-game Windows validation of Phase `17.1`–`17.3` (PresentMon `PresentMode`/`RenderQueue`/`MsUntilDisplayed`, GPUOpen FLM end-to-end click latency, AMD `Alt+Shift+L` Anti-Lag 2 OSD, multi-scene Alt-Tab/F5 stress) and planned Phase `17.4`–`17.5` (FG-coupled Anti-Lag 2 DX12, Streamline `InputSample`/`slReflexGetState`, `D3D11D3D12Bridge` stutter audit, opt-in `WaitableSwapChain`, D3D12-only Intel XeLL); plus DLSS-NR (Phase 18) and hash-resilient EDHM/3Dmigoto HUD detection + full ReShade pipeline ordering (Phase 19).

---

## D3D11 / DXGI Injection — VERIFIED

- `dxgi.dll` exports `EdpeCreateDXGIFactory`, `EdpeCreateDXGIFactory1`, `EdpeCreateDXGIFactory2`, and `EdpeD3D11CreateDevice`
- `dxgi.dll` shim observes `IDXGIFactory::CreateSwapChain` and `IDXGISwapChain::Present`
- Present hook logs first-Present (2560×1440, `R8G8B8A8_UNORM`), device/context pointers
- `Insert` key reaches original WndProc when menu hidden; `F5` toggles Dear ImGui overlay
- No black screen on game launch with EDPE loaded; 3D world and HUD display normally

---

## Dear ImGui Overlay — VERIFIED

- Win32 + DirectX 11 backends
- `F5` toggles menu visibility; `Insert` passes through when hidden
- Overlay title: `EDPE — Elite Dangerous Performance Enhanced`
- Exposes Upscaler selector (`Native`, `NVIDIA DLAA`), live GPU timing (`~0.3 ms`), jitter diagnostics, and runtime temporal convention tuning controls

---

## Depth — VERIFIED IN-GAME (DSV #2)

Per `docs/render-pipeline-observations.md` (2026-09-23 census, 2026-10-15 in-game decode):

- Swapchain: 2560×1440, `DXGI_FORMAT_R8G8B8A8_UNORM`, 1 sample
- **DSV #2 verified:** `depth-dsv2-*.bmp` decoded from `DXGI_FORMAT_R32G8X24_TYPELESS` via contrast mapping $z / (z + 0.001)$ yields pure monochrome geometry across the frame (values 35 to 177, average 90.7).
- **Z-direction:** Reversed-Z confirmed with clear value 0.0 and $B = 0.025$ ($z_{\text{view}} = B / z_{\text{raw}}$).
- **Clean sampling point:** Captured after scene-MRT pass before UI drawing.

---

## Emissive / Illumination Buffer (MRT RTV3 First Exit) — VERIFIED IN-GAME

Per `docs/render-pipeline-observations.md` (2026-10-15 in-game visual analysis & 2026-10-16 pipeline order verification):

- **Buffer:** MRT RTV3, `DXGI_FORMAT_R11G11B10_FLOAT`.
- **Pipeline timing finding (2026-10-16):** At its first unbind (`RTV3 first exit`), `RTV3` holds only the emissive/glow pass (black non-emissive background, bright lamps/instruments up to 254.0). Immediately *after* `first exit`, Cobra rebinds `RTV3` and executes the deferred lighting pass from the jittered G-buffer (`RTV0..2` + `Depth`), followed by tone-mapping into the `R8G8B8A8_UNORM` swapchain backbuffer.
- **Implication:** Full-scene reconstruction at native resolution must run after deferred lighting and tone-mapping complete (or on the final composited scene before UI), never at `RTV3 first exit`.

---

## Camera / Projection — VERIFIED IN-GAME

- Elite's 5376-byte constant buffer (CB0) parsed via `parseEliteCamera()` (`src/elite_camera.h`)
- Validated fields: `worldFromView[12]`, `scaleX`, `scaleY`, `depthB`
- Primary scene camera (`s_camera_now`) latched once per frame on the first valid CB0 `Unmap`, preventing later per-frame dynamic CB0 discards (~28 maps/frame) from overwriting the main 3D camera state.

---

## Projection Jitter — VERIFIED IN-GAME WITH DLAA (Phase 5)

- Halton sequence (base 2, base 3), frame-indexed: `jitter = (halton(frame+1,2)-0.5, halton(frame+1,3)-0.5)`
- Output: `pixelX, pixelY` in render-pixel units; `ndcX = 2*pixelX/width`, `ndcY = -2*pixelY/height`
- Target injection site: Words 1080–1095 of the 5376-byte dynamic CB0 intercepted during `Map`/`Unmap`.
- **Fail-open behavior:** Jitter stands down automatically whenever temporal reconstruction is inactive (`UpscalerBackend::None` or `UpscaleMode::Native`).

---

## Motion Vectors — VERIFIED IN-GAME (Phase 6)

- `MotionPass` renders to `DXGI_FORMAT_R16G16_FLOAT` render-target using current+previous camera constants and reversed-Z depth
- Output: per-pixel current→previous displacement in render-resolution pixels
- Consumed by NGX DLAA with `MVLowRes` and unit scale (`1.0f, 1.0f`).

---

## NGX / NVIDIA DLAA — VERIFIED IN-GAME (Phase 8)

- **SDK & Project ID:** Official NVIDIA NGX / DLSS SDK (`v310.9.16`) initialized with EDPE-owned GUID `48d353f3-d07b-4048-876b-09f8622f5a27` via `NVSDK_NGX_D3D11_Init_with_ProjectID` (never EDVR's ID).
- **Feature Configuration:** 2560×1440 (`input == output`), `NVSDK_NGX_PerfQuality_Value_DLAA`, flags `MVLowRes | DepthInverted` (LDR backbuffer path), DLAA render preset hinted to Preset K (`11`).
- **Evaluation Site:** `ContextCensusOnPresent` copies the finished `R8G8B8A8_UNORM` swapchain backbuffer to persistent `s_dlaa_input`, evaluates NGX DLAA into `s_dlaa_output`, and copies the reconstructed frame back to `backbuffer` before `UiOnPresent` renders Dear ImGui.
- **Measured Performance & Quality:** ~0.3 ms GPU evaluation time at 2560×1440; stable anti-aliasing without subpixel jitter vibration.

---

## AMD FidelityFX FSR 3.1.2 — VERIFIED IN-GAME (Phase 11)

- **SDK:** AMD FidelityFX FSR 3.1.2 Direct3D 11 native backend (`FidelityFX-SDK-DX11`, pinned commit `9b04fa4`, dynamic CRT `/MD`). Fetched and built via `tools/fetch_ffx_dx11.py`.
- **Backend Architecture:** `AmdUpscalerBackend` implements `IUpscalerBackend` with PIMPL isolation (`Impl`) so FidelityFX host headers are not leaked to external compilation units.
- **Feature Configuration:** Supports both FSR Native AA (`input == output`) and Super Resolution (`input < output`). Configured with `FFX_FSR3UPSCALER_ENABLE_HIGH_DYNAMIC_RANGE`, `FFX_FSR3UPSCALER_ENABLE_DEPTH_INVERTED`, `FFX_FSR3UPSCALER_ENABLE_DEPTH_INFINITE`, and `FFX_FSR3UPSCALER_ENABLE_AUTO_EXPOSURE`.
- **Execution & Dispatch:** Scratch memory managed via `ffxGetScratchMemorySizeDX11` and `ffxGetInterfaceDX11`. Dispatches compute pass to internal staging UAV texture, then copied to backbuffer before UI composite pass.
- **Fail-Open Behavior:** Reverts safely to native presentation if FFX initialization or dispatch fails. Cleanly resets history and destroys context on resolution resize or shutdown. Unit tested in `temporal_inputs_test`.

---

## Cockpit Holographic HUD Mask & UI Composition — IMPLEMENTED (Phase 12, Stage 1 & 2)

- **Root Cause Solved:** Deriving `uiMask` solely from `|gameBackbuffer - lowResWorld|` failed for the cockpit holographic HUD because Pass 35 draws directly into HDR color before bloom and tonemapping. The difference was ~0, leaving `uiMask = 0`, causing the HUD to be reconstructed through DLSS/FSR without motion vectors (causing blur and ghosting).
- **Verified Shader Pairs (Pass 35 / 50 in `gameplay.rdc`, 30 draws):**
  - `VS=0x81216C77F90DEDD6, PS=0xAB82734FE19EFB9D` (12 draws: icons, text, gauges)
  - `VS=0x2CECEC3065EF0D4A, PS=0xA4D03619D631B186` (16 draws: holographic panels, center radar)
  - `VS=0x5559BD94B6852E83, PS=0xEA02FAC2BD6C643C` (1 draw: target ship 3D hologram)
  - `VS=0x5559BD94B6852E83, PS=0xE95634B0F61D218F` (1 draw: player ship 3D hologram)
  - Canopy glass: `0xF512712C40D93C12 / 0x4A71EB0D34E9F2EF`, `0x8C091FFD08644E02 / 0x70F56E2EB7032E1A`
- **Per-Frame Draw Interception:**
  - Armed per-frame while reconstruction is active (`edpe::UpscalerManager::instance().isReconstructionActive()`).
  - Hooks remain installed across frames without vtable thrashing or per-frame hooking overhead.
  - Hot-path gated by `s_hud_mask_active_pass` and `motion_pair_active` (single CPU branch for non-HUD draws).
- **HUD Mask Generation:**
  - Matched HUD draws are replayed into `s_hud_mask_rtv` (`R11G11B10_FLOAT`, native output swapchain resolution) using the game's bound HUD shaders, an alpha/additive blend filter, and subpixel projection unjittering on the viewport (`TopLeftX = -jitterX`, `TopLeftY = +jitterY`).
  - Cleared once per frame on entry to RTV0 deferred lighting/HUD.
- **UI Composite Pass Integration:**
  - Mask SRV bound as 4th SRV (`t3`).
  - In `ui_composite_shader.h`, clean pre-HUD scene color (`s_clean_hdr_scene_texture`) is fed to DLSS/FSR, and native-resolution unjittered HUD (`tHudMask`) is composited directly onto the reconstructed frame via emissive addition without blurry `cGame` cutout blending (resolving Issue #7).
  - Non-blocking staging readback every 300 frames logs `EDPE: HUD mask coverage=<percent>% frame=<n>`.

---

## D3D11/D3D12 Interop & Frame Generation — VERIFIED IN-GAME (Phases 13–15, `v0.8.0`)

- **Phase 13 (Bridge & Child Flip Presenter):**
  - `D3D11D3D12Bridge` shares D3D11 textures (depth, `R16G16_FLOAT` motion vectors, HUD-less color, packed UI) into D3D12 using shared NT handles (`CreateSharedHandle`) and shared fences (`ID3D12Fence`/`ID3D11Fence`).
  - `D3D12ProxyPresenter` overlays a click-through `WS_CHILD` Flip-model D3D12 swapchain synced with the game's window (`DXGI_SWAP_EFFECT_FLIP_DISCARD`), recovering across `ResizeBuffers` and toggling cleanly back to native D3D11 `Present` when FG is off or bypassed.
  - Safe failure guards: bypasses cleanly under in-process Windows `renderdoc.dll` (cross-API present risk) and exclusive fullscreen, while supporting Wine/vkd3d-proton system `d3d12.dll` + Vulkan debug markers (`VK_EXT_debug_utils`).
- **Phase 14 (AMD FSR Frame Generation — Verified In-Game):**
  - `AmdFsrFgBackend` integrates official AMD FidelityFX Frame Generation DX12 (`ffxConfigure` + `ffxDispatch` PrepareV2/FG), coupled with `FgUiPackPass` (`src/fg_ui_pack_pass.cpp`) packing HDR/LDR/multiply UI layers into premultiplied `R16G16B16A16_FLOAT`.
  - `FgRuntime` (`src/fg_integration.cpp`) + `ContextCensusGetFgSnapshot()` synchronize completed rendered frames into `FrameGenerationManager` (`src/fg_backend.cpp`), resetting temporal FG history (`Stand down (menu/loading)`) during pause/menus/loading.
  - Verified live in *Elite Dangerous Odyssey* (NVIDIA GeForce RTX 3060, 2560×1440, alongside NVIDIA DLAA): active `AMD FSR Frame Generation (2x)` output scaling with `0.08 ms` D3D12 copy time, no F5 menu crash, and working menu stand-down.
- **Phase 15 (NVIDIA Streamline / DLSS-G — Capability-Gated Prototype):**
  - `NvidiaStreamlineFgBackend` (`src/nvidia_sl_fg_backend.cpp`) loads official NVIDIA Streamline v2.14.16 (`slInit`, `Reflex`, `PCL`, `DLSS-G`), queries adapter capabilities dynamically without hardcoded GPU lists, and surfaces unsupported reasons directly in the F5 menu.
  - Hardware capability probe verified on RTX 3060 (`Reflex=eOk`, `PCL=eOk`, `DLSS_G=eErrorNoSupportedAdapterFound (6)`), failing open cleanly.

---

## Phase 16: Intel XeSS 3.0.2, AMD FSR 4.1.2 & DittoSR 0.7.0 — VERIFIED (Except Intel Arc XMX)

- **Phase 16A — Intel XeSS 3.0.2 (`IntelXessEngine`):**
  - `IntelXessEngine` (`src/intel_xess_engine.cpp/.h`, `src/xess_logic.h`, `tools/fetch_xess_runtime.py`) dynamically loads official `libxess.dll` (XeSS SDK 3.0.2) and executes over the unified `D3D11D3D12Bridge` with zero-copy direct `MotionPass` UAV writes, inverted reversed-Z depth (`XESS_INIT_FLAG_INVERTED_DEPTH`), and clean fail-open if `libxess.dll` is absent or initialization fails.
  - Supports universal **DP4a** across NVIDIA, AMD, and Intel GPUs (including Proton/`vkd3d-proton`) and **XMX** on Intel Arc (XMX hardware validation pending). Unit-tested via `xess_logic`.
- **Phase 16B — AMD FSR 4.1.2 (Verified In-Game, contributed by DoctorEvil):**
  - `Fsr4Engine` (`src/amd_fsr4_engine.cpp/.h`) dispatches AMD's signed `amd_fidelityfx_loader_dx12.dll` + `amd_fidelityfx_upscaler_dx12.dll` (FidelityFX SDK v2.4.0, fetched via `tools/fetch_fsr4_runtime.py`) over `D3D11D3D12Bridge`, with optional Agility SDK `D3D12/D3D12Core.dll` and system D3D12 runtime fallback.
  - Selects the highest `4.x` provider exposed by the AMD runtime (`fsr4_logic.h`), refuses to run `3.x` under the FSR 4.1.2 label, guards provider calls via `guarded_call.h`, releases FSR 4 shared textures/context when inactive to save VRAM, and falls back seamlessly to native D3D11 FSR 3.1.2 on HDR input or evaluation failures.
  - Unit & smoke tested via `fsr4_logic`, `guarded_call`, and `amd_fsr4_engine`.
- **Phase 16C — DittoSR 0.7.0 (Implemented Natively on D3D11 SM 5.0):**
  - `DittoSrPass` (`src/dittosr_pass.cpp/.h`, `src/dittosr_shader.h`) and `DittoSrUpscalerBackend` run DittoSR's 4 compute passes (`convert`, `motion` [fused at 1x Native AA], `upscale` [with optional anti-shimmer and temporal clip box], and perceptual `CAS`/`RCAS` `sharpen`) directly on Elite Dangerous's D3D11 device — zero D3D12 interop copy overhead and zero external DLLs.
  - Wired into `UpscalerBackend::DittoSr` (`Backend=6`), `edpe.ini` `[DittoSR]`, `F5` UI controls (`Preset`, `Frame Weight`, `Sharpness`, `Sharpen Filter`, `Anti-Shimmer`, `10-bit History`, `DEV=1` debug views), `F7` HUD, reactive mask / emissive pipeline, and comparison capture.
  - Unit & WARP GPU tested via `dittosr_pass` and statically validated for Wine/Proton via `tests/check_linux_shaders.py`.

---

## v0.9.0 Performance, Visual & Quality-of-Life Subsystems — VERIFIED

- **Waves 1–4 Optimization Audit (`docs/v0.8.2-optimizations.md`):**
  - **CPU/Hook & Shader Cache:** Cached process/Wine/RenderDoc probes, lock-free `FgRuntime::onPresent` Off fast path, `ContextShadowState` (`VSSetShader` + `OMSetDepthStencilState` state shadowing avoiding per-draw getter locks), disk DXBC `ShaderCache` (`%LOCALAPPDATA%\EDPE\shader_cache\`), and build-time FXC precompilation of `MotionPass` shaders (`tools/compile_motion_shaders.py`).
  - **GPU/VRAM & Unified Interop:** `UiBlurPass` direct backbuffer SRV / scissor fallback, `D3D11_USAGE_DYNAMIC` + `WRITE_DISCARD` buffers, packed TAA aux (`R8G8B8A8_UNORM`) and DittoSR `stab_` (`R8G8_UNORM`), inline 4-corner black-floor reads replacing `cs_black_floor`, lazy VRAM allocation & release on backend switch, unified shared `ID3D12Device` registry across FSR 4 / XeSS / FG, and direct `MotionPass` writes into shared D3D11 UAVs.
  - **Measured Windows Live Profile (post-Waves 1–3, 2026-12-06, RTX 3060, 1440p DLSS Performance):** ~0.34 ms/frame total median CPU hook overhead (`map` 0.147 ms, `om` 0.034 ms, `draw` 0.014 ms, `defVp` 0.003–0.005 ms, `upscaleHook` 0.145 ms) and ~0.30 ms/frame median EDPE GPU pass overhead (`depthCopy` 0.025 ms, `motion` 0.142 ms, `colorPrep` 0.018 ms, `uiComp` 0.116 ms) excluding DLSS eval (2.282 ms).
- **Optimized Stations (`station_opt`):**
  - Build-gated engine culling (`src/station_opt.cpp`, `src/station_opt_hooks.cpp`, `[Optimizations] OptimizedStations=1`, `OptimizedStationSunShadows=1`) for Elite 4.5 build 337337: culls exterior geometry and skips the D16 sun shadow cascade / deferred sun lighting pass while sealed inside a closed hangar (stations, outposts, fleet carriers), with automatic undock teardown and SEH fault guard. Tested via `station_opt`.
- **Visual Stabilization & Dithering:**
  - `flare_stab.h` (#32): temporally stabilizes station light flares and glare quads across builds (`<= 4.4` and `4.5+`). Tested via `flare_stab`.
  - `tonemap_dither.h`: triangular-PDF Interleaved Gradient Noise (TPDF IGN) bloom dithering before 8-bit output (`[Upscaler] BloomDither=1`, pure-black zero preserved). Tested via `tonemap_dither`.
- **UX, Release Packaging & Patch Maintenance:**
  - `DiscordRpc` (`src/discord_rpc.cpp`): optional Discord Rich Presence IPC client with `F5` toggles (`[Discord] Enabled=1`, `ShowDetails=0`), tested via `discord_rpc`.
  - `UpdateChecker` (`src/update_checker.cpp`) & dual release packaging (`.github/workflows/release.yml`): checks GitHub Releases or Nexus Mods (`[Update] CheckForUpdates=1`, `Nexus=0|1`), displays a themed 7-second startup popup (`F1` opens download page), and ships separate `EDPE(<tag>).zip` archives for GitHub and Nexus Mods plus `EDPE(<tag>)-DEBUG.zip` (`dxgi.pdb`/`dxgi.map`), tested via `update_checker`.
  - Elite game-update maintenance docs and scripts: `docs/game_update_checklist.md`, `tools/findedpeoffsets.java` (Ghidra RVA/struct verifier), and `tools/remap_dxbc_hashes.py`.

---

## v0.10.0 Tier 1 and Tier 2 optimization wave (live-verified)

Every Tier 1 and Tier 2 candidate in `docs/game-optimization-opportunities.md` was tested live on Windows 11 (RTX 3060, 2560x1440 Native DLAA and 720p DLSS Performance) against its `GO / NO-GO` gate:

- `GPU-01` (implemented, default on): Four SM 5.0 shader replacements (`FastVolumetricSpots` `-0.44 ms`, `FastClusteredIbl` `-0.34 ms`, `FastSsao` `-0.15 ms`, `DeferredLightCulling` `-0.11 ms`) cut `DefLight+SSAO` by `-1.01 ms` combined with no visual artifacts (`PID 10996`).
- `GPU-06` (implemented, default on): `FastRingVolumetrics` saves `-1.54 ms` (`-72%`) at 1440p Native DLAA and `-0.80 ms` (`-73%`) at 720p DLSS Performance with no artifacts. `FastCockpitGlass` replaces 16-gather bicubic MSM with 4-gather bilinear MSM. `FastRingSprites` (`0x59A23EE4E4F29063`) measured `0.00 ms` (`NO-GO`) and was removed.
- `GPU-02` (implemented, default on): `[Optimizations] StateFilter=1` filters `92.7%` to `94.7%` of redundant `PSSetSamplers` binds (roughly 1,170 to 1,380 calls per frame). It works with RTSS and disables itself when a chained DXGI proxy is detected.
- `GPU-05` (implemented, default on): The Phase 1 probe (`PID 3308`, 43/43 windows) showed Pass 06 Cascade 2 accounts for `38.6%` median draws and `53.6%` median `DirShd` GPU time (`0.31` to `0.47 ms`). Phase 2 (`CopyResource` + `SV_Depth` restore, near-stationary `1/4` cadence with settle cooldown) verified `GO` on `PID 15640`, saving `-0.21` to `-0.30 ms` GPU and about 75% of C2 draws when stationary, with `0 ms` copy overhead and no flicker in flight (`fb=0`).
- `CPU-01` (implemented): Fixed `Unmap5376` per-frame `memoSameProj` under jitter, added `lateHit` memoization, ABA-safe `BS` shadow tracking, and a lock-free `WeaponMotionTracker` fast path (`PID 6012` vs `10996`: `u5376` `-68.4%`, `CPU map` `-53.6%`).
- `VIS-02` (implemented, default on `[Quality] ShadowAtlasPrecision=2`): Verified in `R32` (`D32F`) mode on Windows 11 (`PID 9528`, RTX 3060, 21,552 frames) and Linux/Proton DXVK (RX 9070 XT RADV `PID 1044`, 126,320 frames; AMD BC-250 RADV `PID 596`/`628`, ~198k frames combined) with `0` errors or copy mismatches and `companionRS=0`. Exposed as `Sun Shadow Precision` (`0` = 16-bit Vanilla, `1` = `D24S8`, `2` = `D32F`) under `F5 > Upscaling & FPS`.
- `FG-01` and `PLAT-04` (implemented, unit-tested): Coalesced `D3D11D3D12Bridge::waitAllGpuIdle()` across resize bursts, reused the `D3D12ProxyPresenter` HWND across FG toggles, added `[Linux] VramHeadroomMB` (`IDXGIAdapter3::QueryVideoMemoryInfo`), and added a D3D12-to-D3D11 shared texture fallback.
- Ruled `NO-GO`: `GPU-03` (`EnvRad` measured `0.04` to `0.14 ms` with zero 1 Hz spikes on `PID 16732`) and `MEM-01` / `GPU-04` Phase 2 (`PID 17844`, 34,331 frames in Scene E: `0` `edpe=1` spikes, `GPU-04` `UpdateSubresource` at only `3.00/f` / `~0.0025 ms/f`; actual stutters are Cobra's blocking `Map(READ)` at `71.9%` and `CreateTex2D` at `25.8%`). The Phase 1 `DEV=1` probe stays in `src/stutter_probe.h`.
- UI and defaults (`edpe.ini`, `src/ui.cpp`): All eight verified `[Optimizations]` toggles default to `1` (`true`) and sit inside a `DEV=1`-only `ImGui::CollapsingHeader("Pipeline & Shader Optimizations")` so the default menu stays uncluttered.

---

## Failure Behavior — IMPLEMENTED & TESTED

- **Upscaler / Frame Generation failure:** disable affected backend, disable jitter/proxy swapchain, restore original frame, Present normally
- **Never:** black-screen Elite because one EDPE subsystem fails
- **Forbidden in hot path:** blocking GPU readback, `Map()` on full-resolution textures, blocking `GetData` loops, per-frame NGX feature recreation
- **Async timing:** disjoint timestamp queries (`D3D11_QUERY_TIMESTAMP_DISJOINT` + start/end timestamps) measure GPU upscale cost without blocking the render thread
- **Fail-open enforcement:** Automated unit tests in `temporal_inputs_test` (null resource fallback, invalid scale fallback) and `temporal_math_test` (corrupted matrix rejection fail-open) verify safe fallbacks.

---

## Build / Test Summary

| Target | Status | Notes |
|--------|--------|-------|
| `dxgi.dll` | ✅ Built and deployable | CMake + MSVC x64 (`/GL`+`/LTCG`); staged in `build/stage/` |
| `temporal_math` | ✅ Unit test | Halton sequences, 5360/5376B `SceneCbLayout`, Cobra RVA/`UNWIND_INFO` validation, NDC estimator, camera delta |
| `camera_delta` | ✅ Unit test | CPU delta math, event flags, rate limiting, and scene reset observation |
| `camera_trace` | ✅ Unit test | CameraTrace telemetry framing and diagnostics |
| `motion_stage2` | ✅ Unit test | Stage 2 compute motion math and conventions |
| `station_motion` | ✅ Unit test | Rotating starport `t33` instance pool and 3x3 Kabsch SVD solver |
| `station_opt` | ✅ Unit + WARP test | Optimized Stations hangar culling state machine, hook gating, and D16 depth-stencil canonicalization |
| `capture_format` | ✅ Unit test | Half-float, float11/10 unpacker, reversed-Z depth contrast, motion BGR, Reinhard tone mapping |
| `cb_map_bounce` | ✅ Unit test | `VirtualAlloc` + `PAGE_NOACCESS` WC-BAR bounce pool and `cb1` width filtering |
| `gpu_vendor` | ✅ Unit test | GPU vendor classification with DXVK/Proton spoof guard |
| `clip_cursor_state` | ✅ Unit test | Cursor clipping save/restore isolation |
| `context_state_shadow` | ✅ Unit test | Immediate-context VS/DS state shadow tracking and invalidation |
| `sampler_bias` | ✅ Unit + D3D11 test | Lock-free `MipLODBias` and 16x anisotropy sampler remapping |
| `atomic_file` | ✅ Unit test | Wine-safe atomic file writes (`edpe.ini`, config persistence) |
| `shader_cache` | ✅ Unit test | Disk DXBC cache 128-bit key, header, and atomic persistence |
| `frame_limiter` | ✅ Unit test | Async post-Present high-resolution waitable timer FPS limiter, VRR auto-cap math, and loading/menu/occluded stand-down |
| `d3d11_flip_model` | ✅ Unit test | D3D11 Flip Model (`PRES-01`) descriptor sanitization, `ResizeBuffers`/`ALLOW_TEARING` guards, fail-open retry, and Wine/RenderDoc bypass |
| `max_frame_latency` | ✅ Unit test | `IDXGIDevice1::SetMaximumFrameLatency` (`PLAT-03`) primary-device capture, secondary-device filtering, and `cobraLatency_` restoration |
| `pacing_arbitration` | ✅ Unit test | `LatencyManager` 4-branch zero-double-sleep state machine, `< 15 FPS` watchdog, and dynamic `PLAT-03` suppression |
| `perf_overlay_metrics` | ✅ Unit test | Zero-allocation 1000-sample `0.1% Low` FPS, `p99`, and MAD jitter computation without `1% Low` regressions |
| `latency_backend` | ✅ Unit + Mock test | `ILatencyBackend`, NVAPI Reflex D3D11 marker lifecycle, multithreaded `InputSample` teardown stress, `DXGI_PRESENT_TEST` skip, AMD Anti-Lag 2 DX11, and INI migration |
| `temporal_inputs` | ✅ Unit test | Scaling calculations, input validation, NVIDIA/AMD convention translations, fail-open manager |
| `upscaler_dejitter` | ✅ WARP GPU test | End-to-end subpixel dejitter and reconstruction verification |
| `motion_gpu` | ✅ WARP GPU test | GPU `MotionPass`, `WeaponMotion`, direct shared UAV outputs, and skinned NPC depth tolerance |
| `taa_motion_ghosting` | ✅ WARP GPU test | TAAv2 anti-ghosting and thin-feature lock verification |
| `residual_flow` | ✅ WARP GPU test | 5-pass sparse coarse-to-fine residual optical flow |
| `ui_composite` | ✅ WARP GPU test | Menu UI difference isolation and 3-layer cockpit holographic HUD mask blending |
| `hud_debug` | ✅ WARP GPU test | Cockpit HUD & UI Debug View modes (0–4) and null fallback safety |
| `sharpen_pass` | ✅ WARP GPU test | Standalone HDR/LDR post-upscale sharpening pass |
| `dxbc_fanout` | ✅ Unit test | DXBC shader hash analysis and `cb1` slot patching |
| `flare_stab` | ✅ WARP GPU test | Station light flare / glare temporal stabilization (#32) |
| `tonemap_dither` | ✅ WARP GPU test | TPDF IGN bloom dithering and pure-black preservation |
| `jitter_view_report` | ✅ Unit test | Jitter diagnostics report generation |
| `crash_logger` | ✅ Unit test | SEH crash minidump generation and stack capture |
| `system_info` | ✅ Unit test | OS, hardware, and Wine/Proton environment diagnostics |
| `discord_rpc` | ✅ Unit test | Discord Rich Presence JSON payload formatting and state transitions |
| `update_checker` | ✅ Unit test | SemVer comparison, GitHub/Nexus URL building, and 7s popup state machine |
| `ui_menu_size` | ✅ Unit test | ImGui menu window size, auto-fit, and position persistence |
| `loading_mesh` | ✅ WARP GPU test | Embedded EDPM loading-screen mesh baking and hologram replacement |
| `vtable_hook` | ✅ Unit test | `LiveCopy` vtable hook initialization, drift detection (`reclaimLive`), and unhook restoration |
| `renderdoc_support` | ✅ Unit test | RenderDoc In-App API loading, annotation state, and Wine/Vulkan debug markers |
| `d3d11_d3d12_bridge` | ✅ D3D11+D3D12 test | Shared NT handle textures, shared fences, and unified shared `ID3D12Device` handoff |
| `d3d12_presenter` | ✅ D3D12 test | Flip-model child HWND D3D12 proxy swapchain presentation and resize teardown |
| `fg_backend` | ✅ Unit test | `FrameGenerationManager` contracts, camera matrix math, menu stand-down, fail-open behavior |
| `amd_fsr_fg` | ✅ D3D12+FFX test | AMD FidelityFX Frame Generation DX12 lifecycle and evaluation |
| `amd_fsr_fg_logic` | ✅ Unit test | AMD FSR FG API version negotiation and persistent-failure logic |
| `fsr4_logic` | ✅ Unit test | FSR 4 provider selection, failure gate, and input mapping |
| `guarded_call` | ✅ Unit test | SEH guarded provider call error conversion |
| `amd_fsr4_engine` | ✅ D3D11+D3D12 smoke | FSR 4.1.2 engine lifecycle (skips cleanly if signed DLLs or RDNA3/4 hardware absent) |
| `dittosr_pass` | ✅ WARP GPU test | Native D3D11 SM 5.0 DittoSR 0.7.0 compute pipeline and preset validation |
| `xess_logic` | ✅ Unit test | Intel XeSS logic, input mapping, and fail-open lifecycle (no `libxess.dll` required) |
| `nvidia_sl_fg` | ✅ Streamline test | Streamline initialization and capability probe (`Reflex`/`PCL`/`DLSS-G`) |
| `fg_integration` | ✅ D3D11+D3D12 test | End-to-end `FgRuntime` proxy swapchain, pause stand-down, and `ResizeBuffers` recovery |
| `linear_blit_pass` | ✅ WARP GPU test | Fullscreen linear blit for borderless display-resolution scaling |
| `ngx_streamline_interop` | ✅ NGX+Streamline test | NGX + Streamline coexistence test *(built when both NGX and Streamline SDKs are present)* |
| `shader_opt` | ✅ Unit + WARP test | `GPU-01` & `GPU-06` SM 5.0 shader replacement compilation, toggle dispatch, and hash matching |
| `shader_dump_targets` | ✅ Unit test | Universal `[Overlay] DumpShaders` DXBC/ASM target filtering |
| `shadow_atlas_probe` | ✅ Unit test | `VIS-02` `DEV=1` D16 sun-shadow atlas probe state machine |
| `shadow_atlas_upgrade` | ✅ Unit test | `VIS-02` `R24G8`/`R32` descriptor promotion, companion RS, and copy-mismatch fail-open |
| `shadow_cascade_probe` | ✅ Unit test | `GPU-05` Phase 1 Pass 06 `C0/C1/C2/Other` viewport classification and 300f aggregation |
| `shadow_cascade_amortize` | ✅ Unit test | `GPU-05` Phase 2 adaptive `C2` amortization state machine, settle cooldown, and fail-open guards |
| `stutter_probe` | ✅ Unit test | `MEM-01` / `GPU-04` read-only `DEV=1` QPC spike aggregator and zero-collision eligibility audit |
| `amd_antilag2_dx12` | ✅ Unit test | Phase 17.4 FG-coupled AMD Anti-Lag 2 DX12 lifecycle and `maxFPS=0` ownership |
| `waitable_swapchain` | ✅ Unit test | Phase 17.4 opt-in borderless Waitable SwapChain timeout and watchdog guards |
| `intel_xell` | ✅ Unit test | Phase 17.5 D3D12-only Intel XeLL backend capability gating and fail-open lifecycle |
| `proxy_smoke` | ✅ Integration test | Verifies `dxgi.dll` load, Present hook, and input pass-through |
| `proxy_shader_probe` | ✅ Integration test | Shader bytecode interception verification |
| `proxy_alias_smoke` | ✅ Integration test | Verifies staged `dxgi.dll` loading |
| `check_linux_shaders.py` | ✅ Python CI check | Static Wine/`vkd3d-shader` HLSL compatibility checks (`--vkd3d` in Linux CI) |
| `test_compile_motion_shaders.py` | ✅ Python CI check | Build-time `MotionPass` FXC DXBC precompilation script tests |
| In-game captures (2026-10-15) | ✅ MEASURED IN-GAME | Full 2560×1440 captures of depth (DSV #2), emissive (RTV3), motion, color, and clean frame |
| In-game NVIDIA DLAA (2026-10-16) | ✅ VERIFIED IN-GAME | Stable 2560×1440 DLAA evaluation (~0.3 ms GPU time) with Halton (2,3) jitter, depth, and motion |
| In-game AMD FSR FG (2026-11-20) | ✅ VERIFIED IN-GAME | Active `2x` Frame Generation on RTX 3060 + NVIDIA DLAA (2560×1440, `0.08 ms` D3D12 copy, clean F5 overlay & menu stand-down) |
| Live Windows Profile (2026-12-06) | ✅ MEASURED IN-GAME | Post-Waves 1–3 telemetry (RTX 3060, 1440p DLSS Performance): ~0.34 ms CPU hooks, ~0.30 ms EDPE GPU passes + 2.28 ms DLSS |
| Standalone NGX probe | ✅ MEASURED | `tools/ngx_probe/` V1-V5 clean, 2 runs each |
| Overlay lifecycle in Elite | ✅ MEASURED | Clean init, non-interfering input, clean shutdown on swap chain destroy |

---

## Next Verified Milestones (per PLAN.md order)

1. **Phase 15–16 Hardware Validation:** Verify Intel XeSS **XMX** path on Intel Arc GPUs and live NVIDIA **Multi Frame Generation** (`3x`/`4x`) on RTX 50+ Blackwell hardware.
2. **Phase 17 — Low-Latency, Frame Pacing & Stability (`17.1`–`17.5`):** Native D3D11 Flip Model (`PRES-01`), `SetMaximumFrameLatency` (`PLAT-03`), VRR auto-cap & loading stand-down, F7 0.1% Low / jitter telemetry, standalone & FG-coupled NVIDIA Reflex / AMD Anti-Lag 2, and P2 Intel XeLL D3D12 research (`docs/phase-17-low-latency-framework-research.md`).
3. **Phase 18 — Neural Rendering (DLSS-NR) / G-Buffer Reconstruction (plus Phase 19 live validation):** Phase `18.1`–`18.2` G-Buffer DXBC audit, cross-vendor reactive/specular masking & Specular AA gate (plus `18.3` DLSS-NR via user-staged community repositories/libraries until official public SDK ships; DLSS-RR rejected, `docs/phase-18-nvidia-dlss-rr-research.md`), and live Windows/Proton validation of Phase 19 (`19.1`–`19.4` implemented on `feat/phase-19`; future P2 ReShade v6 `.addon64` FG bridge deferred).
4. **Game-Side Optimization Backlog (`docs/elite_dangerous_optimization_roadmap.md`):** Prioritized `PRES-*`, `VIS-*`, `GPU-*`, and `PLAT-*` items beyond `station_opt` and `tonemap_dither.h`.

---

## Design Principles (from AGENTS.md)

- Prefer graphics API observation over executable patching
- Keep hooks small; observe, update state, invoke isolated subsystem, call original
- Fail open: disable feature, restore original frame, Present normally
- Every subsystem answers: "Did it run? Which backend? What dimensions? What formats? What temporal conventions? Why did it fail? What did it cost?"
- Do not couple Elite hooks directly to NGX/FidelityFX unless unavoidable at small boundary
- Do not reuse EDVR's NGX Project ID
- Do not port EDVR's OpenVR/OpenXR runtime, HMD compositor, headset logic, VR foveation