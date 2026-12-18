# Phase 18.3b ABI Specification: Direct User-Staged NVIDIA DLSS 5 Neural Rendering (`nvngx_dlssnr.dll`)

**Date:** 2026-12-18  
**Branch:** `feat/phase-18` (Phase `18.3b`)  
**Primary Open-Source References:**
- `faisalkindi/DLSS5oneclick` (`src/ngx.rs`, `src/installer.rs`, `src/reshade_ini.rs`)
- `Dagherbou/OptiScaler_DLSSNR` & `Skynizz/optiscaler-dlss5` (`OptiScaler/dlssnr/DlssNr_Proxy.cpp`, `OptiScaler/dlssnr/forwarder/dlssnr_forwarder.cpp`, `OptiScaler/shaders/dlssnr/DlssNr_Dx12.cpp`, `OptiScaler/dlssnr/DlssNr_Menu.cpp`, `OptiScaler/Config.h`)
- `NIGos/dlss5-bridge` (`README.md`) & `clshortfuse/renodx` (`renodx-dlss5` colour composition attribution)

**Evidence Tag Convention:**
- **`[VERIFIED-IN-SRC]`** — Directly verified in the public source code of the reference implementations above or in EDPE's live DXBC-verified Cobra 4.5.x codebase.
- **`[NEEDS-LIVE-PROBE]`** — Requires first live validation on target NVIDIA hardware (e.g. RTX 3060 with user-staged `nvngx_dlssnr.dll` `310.8.SF.0` and driver `>= 616.56`) before locking defaults.

---

## 1. Runtime Binary, Driver & Loading Contract

| Item | Specification | Tag |
| :--- | :--- | :---: |
| **Target DLL filename** | User-staged `nvngx_dlssnr.dll` (never bundled in EDPE git or release archives). Builds observed in the wild: `310.8.0.0` (NVIDIA original, Blackwell) and `310.8.SF.0` (ShortFuse repack enabling RTX 20/30/40 Turing/Ampere/Ada paths, identified via `StringFileInfo\...\FileVersion` containing `.SF`). | `[VERIFIED-IN-SRC]` |
| **Search order in EDPE** | 1. Explicit `[NeuralRendering] LibraryPath` (if non-empty). 2. `nvngx_dlssnr.dll` beside `dxgi.dll` / `EliteDangerous64.exe`. 3. Optional user staging subdirectory `dlssnr/nvngx_dlssnr.dll` beside `EliteDangerous64.exe`. Legacy custom adapter `sl.dlss_nr.dll` remains supported if explicitly set in `LibraryPath` and exporting `edpe_dlss_nr_*`. | `[VERIFIED-IN-SRC]` |
| **Driver & NGX Core prerequisites** | NVIDIA driver `>= 616.56` (`32.0.16.1656+`) and `HKLM\SOFTWARE\NVIDIA Corporation\Global\NGXCore` with `Installed == 1` and valid `FullPath` directory. Missing NGX Core returns `NVSDK_NGX_Result_FAIL_FeatureNotSupported` (`0xBAD00001`). | `[VERIFIED-IN-SRC]` |
| **NGX Feature ID** | **`18`** (`static_cast<NVSDK_NGX_Feature>(18)`). Explicitly NOT `13` (`NVSDK_NGX_Feature_RayReconstruction` / DLSS-RR, which is rejected in EDPE). | `[VERIFIED-IN-SRC]` |
| **Exported D3D12 NGX entry points** | `NVSDK_NGX_D3D12_Init_Ext`, `NVSDK_NGX_D3D12_CreateFeature`, `NVSDK_NGX_D3D12_EvaluateFeature`, `NVSDK_NGX_D3D12_ReleaseFeature`, `NVSDK_NGX_D3D12_PopulateParameters_Impl` (plus driver core `_nvngx.dll` `NVSDK_NGX_D3D12_GetCapabilityParameters`). | `[VERIFIED-IN-SRC]` |
| **SDK Version passed to `Init_Ext`** | `0x0000015` (decimal `21`). Passing an older SDK version (e.g. `0x15` vs `0x0F` / 15) can cause `FAIL_UnableToInitializeFeature` on cores initialized with an older version. | `[VERIFIED-IN-SRC]` |
| **Caller-path security gate** | `nvngx_dlssnr.dll` inspects the module owning its return address and requires that module's filename/path to contain `"nvngx.dll"` (e.g., driver core `_nvngx.dll`), rejecting direct calls from arbitrary modules (`dxgi.dll`) with `FAIL_PlatformError`. | `[VERIFIED-IN-SRC]` |
| **Invocation path in EDPE** | **Primary path (Driver Core `_nvngx.dll` proxy):** Initialize NGX D3D12 on `D3D11D3D12Bridge`'s `ID3D12Device` via `_nvngx.dll` with `PathListInfo` pointing to the directory containing user-staged `nvngx_dlssnr.dll`, fetch the core's capability parameter block (`NVSDK_NGX_D3D12_GetCapabilityParameters`), and invoke `NVSDK_NGX_D3D12_CreateFeature(cmdList, 18, params, &handle)` + `NVSDK_NGX_D3D12_EvaluateFeature(...)` through `_nvngx.dll` so `_nvngx.dll` satisfies the caller-path check. **Fallback / Verification:** Verify on RTX 3060 whether `_nvngx.dll` auto-discovers `nvngx_dlssnr.dll` from `PathListInfo` when EDPE also runs D3D11 NGX (`NgxContext`). | `[NEEDS-LIVE-PROBE]` |
| **NGX Parameter block & vtable slots** | Must use the driver core's **capability parameter block** (`GetCapabilityParameters`), NOT a freshly allocated empty block (fresh blocks lack internal snippet/preset callbacks and fail with `FAIL_UnableToInitializeFeature`). Driver vtable setters: `VT_SET_ULL = 0` (used for `ID3D12Resource*` pointers cast to `uint64_t`), `VT_SET_UINT = 3`, and `VT_SET_FLOAT` discovered once via round-trip probe (`0.3125f` written to slots `0..7` under `"DLSSNR.Probe"` and read back via typed getter at `slot + 8`, fallback slot `1`). | `[VERIFIED-IN-SRC]` |
| **Lifecycle & Shutdown Safety (Issue #54)** | Feature-only teardown (`ReleaseFeature(handle)` after GPU idle on resize/disable). Never call mid-session `NVSDK_NGX_D3D12_Shutdown1`, `slShutdown()`, or `FreeLibrary()` on `_nvngx.dll` / `nvngx_dlssnr.dll`. Always invoke `abandonForProcessExit()` on `DLL_PROCESS_DETACH`. | `[VERIFIED-IN-SRC]` |
| **Wine / Proton & non-NVIDIA policy** | Strict fail-open when `isWineOrProton == true`, DLL missing, NGX Core missing, or `CreateFeature(18)` / `EvaluateFeature` returns non-success (`!= 1`). | `[VERIFIED-IN-SRC]` |

---

## 2. Complete `DLSSNR.*` NGX Parameter Contract (`nvngx_dlssnr.dll` `310.8.x`)

### 2.1 Creation-Time Parameters (Read Once During `CreateFeature(18)`)

> **Critical invariant `[VERIFIED-IN-SRC]`:** `nvngx_dlssnr.dll` reads tuning parameters when building the feature handle. Changing `Width`, `Height`, `Hint.Render.Preset`, `Style`, `Intensity`, `LocalStructureStrength`, `LocalToneStrength`, `SkinStructureStrength`, `UseAutoMask`, or `UICorrection` requires setting them before `CreateFeature(18)` (and recreating the feature on change). Values MUST be written unconditionally (including `0`) because the driver capability block outlives the feature.

| Key | Type / VTable Slot | Value / Range | Tag |
| :--- | :--- | :--- | :---: |
| `DLSSNR.Enabled` | `uint` (`slot 3`) | `1u` | `[VERIFIED-IN-SRC]` |
| `DLSSNR.Width` | `uint` (`slot 3`) | Active NR working width (render width for `Render` hook point; output width for `Upscaled`) | `[VERIFIED-IN-SRC]` |
| `DLSSNR.Height` | `uint` (`slot 3`) | Active NR working height | `[VERIFIED-IN-SRC]` |
| `CreationNodeMask` | `uint` (`slot 3`) | `1u` | `[VERIFIED-IN-SRC]` |
| `VisibilityNodeMask` | `uint` (`slot 3`) | `1u` | `[VERIFIED-IN-SRC]` |
| `DLSSNR.Hint.Render.Preset` | `uint` (`slot 3`) | `0..3` (`0=Default`, `1..3=Model Preset 1..3`) | `[VERIFIED-IN-SRC]` |
| `DLSSNR.Style` | `uint` (`slot 3`) | `0=Default (standard)`, `1=Natural`, `2=Cinematic` | `[VERIFIED-IN-SRC]` |
| `DLSSNR.Intensity` | `float` (probed slot) | `[0.0, 2.0]`, default `1.0f` | `[VERIFIED-IN-SRC]` |
| `DLSSNR.LocalStructureStrength` | `float` (probed slot) | `[0.0, 2.0]`, default `1.0f` | `[VERIFIED-IN-SRC]` |
| `DLSSNR.LocalToneStrength` | `float` (probed slot) | `[0.0, 2.0]`, default `1.0f` | `[VERIFIED-IN-SRC]` |
| `DLSSNR.SkinStructureStrength` | `float` (probed slot) | `[-1.0, 2.0]`, default `-1.0f` (model default) | `[VERIFIED-IN-SRC]` |
| `DLSSNR.UseAutoMask` | `uint` (`slot 3`) | `0u` or `1u` (default `1u`) | `[VERIFIED-IN-SRC]` |
| `DLSSNR.UICorrection` | `uint` (`slot 3`) | `0u` when EDPE isolates HUD via `UiLayer` (no UI in scene color); `1u` if UI resources supplied | `[VERIFIED-IN-SRC]` |

### 2.2 Per-Frame Evaluate Parameters (Re-Written Every Frame)

Because the driver's capability parameter block may be shared with DLSS SR, **every** parameter below must be written before each `EvaluateFeature` call (`[VERIFIED-IN-SRC]`):

| Key | Type | Required / Optional | Expected D3D12 State & Format | Tag |
| :--- | :--- | :---: | :--- | :---: |
| `DLSSNR.Color` | `ID3D12Resource*` (`slot 0`) | **Required** | `NON_PIXEL_SHADER_RESOURCE`; single-mip (`MipLevels == 1`); `R16G16B16A16_FLOAT` or `R11G11B10_FLOAT` / `R8G8B8A8_UNORM` | `[VERIFIED-IN-SRC]` |
| `DLSSNR.Output` | `ID3D12Resource*` (`slot 0`) | **Required** | `UNORDERED_ACCESS`; single-mip (`MipLevels == 1`); matches `Color` format (`R16G16B16A16_FLOAT` preferred for UAV compatibility) | `[VERIFIED-IN-SRC]` |
| `DLSSNR.Depth` | `ID3D12Resource*` (`slot 0`) | **Required** | `NON_PIXEL_SHADER_RESOURCE`; single-mip; typed `R32_FLOAT` (Cobra `OutDepth`, reversed-Z) | `[VERIFIED-IN-SRC]` |
| `DLSSNR.MVec` | `ID3D12Resource*` (`slot 0`) | **Required** | `NON_PIXEL_SHADER_RESOURCE`; single-mip; `R16G16_FLOAT` (Cobra `OutMotion`, `prev - cur` in render pixels) | `[VERIFIED-IN-SRC]` |
| `DLSSNR.UI`, `DLSSNR.UIAlpha`, `DLSSNR.Backbuffer` | `ID3D12Resource*` (`slot 0`) | Optional (null in EDPE) | Set explicitly to `nullptr` (with 0 subrects) because EDPE runs NR strictly before `UiLayer` composition | `[VERIFIED-IN-SRC]` |
| `DLSSNR.DepthInverted` | `uint` | **Required** | `1u` for Cobra reversed-Z (`clear = 0.0`, `z_view = 0.025 / z_raw`) | `[VERIFIED-IN-SRC]` |
| `DLSSNR.Reset` | `uint` | **Required** | `1u` on first frame, camera cut, resize, or resume from menu/loading; `0u` otherwise | `[VERIFIED-IN-SRC]` |
| `DLSSNR.ColorSubrect*`, `DLSSNR.OutputSubrect*` | `uint` (`BaseX/Y/Width/Height`) | **Required** | `(0, 0, workW, workH)` | `[VERIFIED-IN-SRC]` |
| `DLSSNR.DepthSubrect*`, `DLSSNR.MVecSubrect*` | `uint` (`BaseX/Y/Width/Height`) | **Required** | `(0, 0, guideW, guideH)` (`renderW x renderH`) | `[VERIFIED-IN-SRC]` |
| `DLSSNR.MVecScaleX`, `DLSSNR.MVecScaleY` | `float` | **Required** | Scale converting MV texel units to NR working-resolution pixels: `(1.0f, 1.0f)` at `Render` hook point; `(float(outW)/renderW, float(outH)/renderH)` at `Upscaled` hook point. Sign convention (`prev - cur` vs `cur - prev`) matches DLSS SR (`OutMotion` already verified for NGX DLSS SR, verify sign under NR in live probe). | `[NEEDS-LIVE-PROBE]` |
| `DLSSNR.GlobalToneStrength` | *(not in DLL)* | Ignored | Confirmed absent from `nvngx_dlssnr.dll` `310.8.x` 61-name vocabulary (exists only in Streamline `sl.dlss_nr.dll`). Do not write. | `[VERIFIED-IN-SRC]` |

### 2.3 HDR Input Range & Single-Mip Requirement

- **Single-mip requirement (`[VERIFIED-IN-SRC]`):** `nvngx_dlssnr.dll` rejects multi-mip `Output` or `Depth` textures (`dlss5-d3d12-fix`). EDPE's `D3D11D3D12Bridge::createSharedTexture()` always allocates `MipLevels = 1`, satisfying this by construction.
- **HDR / Display-Referred Proxy (`[NEEDS-LIVE-PROBE]`):** `OptiScaler_DLSSNR` and `renodx-dlss5` note that `nvngx_dlssnr.dll` `310.8.x` was trained on display-referred/tonemapped inputs, while linear HDR inputs can still be passed or reversibly compressed around a white point. In EDPE, `s_clean_hdr_scene_texture` is linear HDR `R11G11B10_FLOAT` pre-HUD (at `Render` hook point), whereas post-upscale SDR/LDR output is display-referred `R8G8B8A8_UNORM` / `R16G16B16A16_FLOAT`. Live RTX 3060 testing must verify whether direct linear HDR input needs reversible white-point compression or runs cleanly at `Render` vs `Upscaled` hook points.

---

## 3. Runtime Control Parameters (`HookPoint`, `Passes`, `DetailStability`)

| EDPE `[NeuralRendering]` Key | Values & Default | Rationale & Source | Tag |
| :--- | :--- | :--- | :---: |
| `Enabled` | `0` (Off, default) / `1` (On) | Strict opt-in fail-open invariant (`AGENTS.md`). | `[VERIFIED-IN-SRC]` |
| `LibraryPath` | `""` (empty -> auto-locate `nvngx_dlssnr.dll`) | Supports user-staged `nvngx_dlssnr.dll` or custom path. | `[VERIFIED-IN-SRC]` |
| `HookPoint` | `0 = Render` (default, pre-upscale), `1 = Upscaled` (post-upscale) | Matches `DLSS5oneclick` `NRHookPoint=1` (`Render` = before DLSS upscale on far fewer pixels, ideal for RTX 20–50). Both execute strictly before `UiLayer`. | `[VERIFIED-IN-SRC]` |
| `DetailStability` | `0 = Off`, `1 = Auto`, `2 = Always` (default `1` or `2` under `Render`) | Matches `DLSS5oneclick` `NRDetailStability`: `Always` stabilizes fine geometry/foliage when running at `Render` resolution (`Auto` enables stability only on `Upscaled`). Maps to `DLSSNR.UseAutoMask` + G-Buffer stability gating. | `[VERIFIED-IN-SRC]` |
| `Passes` | `1` (default, clamped `1..1` initially; `OptiScaler_DLSSNR` warns multi-pass re-feed can hang/double cost) | Matches `DLSS5oneclick` `NRPasses=1`. | `[VERIFIED-IN-SRC]` |
| `Style` | `0 = Default`, `1 = Natural`, `2 = Cinematic` (default `0`) | Maps directly to `DLSSNR.Style`. | `[VERIFIED-IN-SRC]` |
| `Intensity` | `0.0 .. 2.0` (default `1.0`) | Maps directly to `DLSSNR.Intensity`. | `[VERIFIED-IN-SRC]` |
| `LocalStructure` | `0.0 .. 2.0` (default `1.0`) | Maps directly to `DLSSNR.LocalStructureStrength`. | `[VERIFIED-IN-SRC]` |
| `LocalTone` | `0.0 .. 2.0` (default `1.0`) | Maps directly to `DLSSNR.LocalToneStrength`. | `[VERIFIED-IN-SRC]` |
| `Preset` | `0 .. 3` (default `0`) | Maps directly to `DLSSNR.Hint.Render.Preset`. | `[VERIFIED-IN-SRC]` |

---

## 4. G-Buffer Guide Contract (`nvngx_dlssnr.dll` `310.8.x` vs. Future Official `sl.dlss_nr`)

- **`nvngx_dlssnr.dll` `310.8.x` (`[VERIFIED-IN-SRC]`):** The leaked `310.8.0.0` / `310.8.SF.0` binary consumes **Color, Depth, MotionVectors, and Output** (61 `DLSSNR.*` parameter keys; no G-Buffer normal/roughness/albedo keys exist in this build).
- **EDPE `GBufferUnpackPass` + `D3D11D3D12Bridge` Shared G-Buffer Slots (`[VERIFIED-IN-SRC]` + `[NEEDS-LIVE-PROBE]`):** EDPE unpacks Cobra's DXBC-verified 4-MRT G-Buffer into clean D3D12-shared textures (allocated lazily **only** when NR is active) to:
  1. Supply canonical world-space/view-space unit normals (`R16G16B16A16_FLOAT`), perceptual/linear roughness, diffuse albedo (`R8G8B8A8_UNORM`), and specular `F0`/AO to future official `sl.dlss_nr` / newer `nvngx_dlssnr.dll` builds without re-architecting the bridge.
  2. Provide deterministic G-Buffer validity gating (`GBufferFrameInputs::isValidForFrame()`) and sky-pixel (`depth <= 1e-6`) protection.
- **Coordinate System & Camera Matrix Convention (`[VERIFIED-IN-SRC]` in EDPE `src/elite_camera.h`):**
  - Cobra `RTV0.gb` stores **view-space** unit normals via Lambert Azimuthal Equal-Area projection (`N_view`).
  - `SceneCbLayout` (`cb1` 5360B on Elite 4.5+ / 5376B on `<= 4.4`) provides `worldFromView[12]` (3 rows x 4 floats, row-major upper-left 3x3 orthonormal rotation basis `R` mapping view-space direction to world-space direction: `N_world = normalize(R * N_view)`).
  - Exact world-space vs view-space handedness/sign for future official `sl.dlss_nr` normal guides is marked `[NEEDS-LIVE-PROBE]` until official NVIDIA headers ship.

---

## 5. Mapping Matrix: EDPE (Cobra 4.5.x) -> `nvngx_dlssnr.dll`

| Signal | EDPE Source (Cobra 4.5.x) | Conversion / Formula | Target Format & `nvngx_dlssnr.dll` Binding | Status |
| :--- | :--- | :--- | :--- | :---: |
| **Scene Color (Pre-HUD)** | `s_clean_hdr_scene_texture` (`R11G11B10_FLOAT`, render res) for `Render` hook; upscaler pre-HUD output for `Upscaled` hook | Copy/convert to single-mip shared D3D12 texture (`R16G16B16A16_FLOAT`, UAV-capable) strictly before `UiLayer` | `DLSSNR.Color` (SRV) -> `DLSSNR.Output` (UAV) | `[VERIFIED-IN-SRC]` |
| **Scene Depth** | `MotionPass` `OutDepth` (`R32_FLOAT`, reversed-Z, clear `0.0`, `B = 0.025`) | Zero-copy shared handle on `D3D11D3D12Bridge`; set `DLSSNR.DepthInverted = 1` | `DLSSNR.Depth` (`R32_FLOAT`, SRV) | `[VERIFIED-IN-SRC]` |
| **Motion Vectors** | `MotionPass` `OutMotion` (`R16G16_FLOAT`, `prev - cur` in render pixels, unjittered) | Zero-copy shared handle on `D3D11D3D12Bridge`; `MVecScale = (1, 1)` at `Render` or `(outW/renderW, outH/renderH)` at `Upscaled` | `DLSSNR.MVec` (`R16G16_FLOAT`, SRV) | `[NEEDS-LIVE-PROBE]` (sign parity) |
| **Normals + Roughness (Unpacked G-Buffer)** | `RTV0` (`R10G10B10A2_TYPELESS` -> `UNORM`): `.r` perceptual roughness `r = clamp(rtv0.r, 0.05, 1.0)`, `.gb` Lambert Azimuthal view-space normal | `fenc = gb*4 - 2; f = dot(fenc,fenc); g = sqrt(max(1 - f*0.25, 0)); N_view = normalize(float3(fenc*g, f*0.5 - 1)); N_world = normalize(R_worldFromView * N_view)`. Sky (`depth <= 1e-6`): `N = (0, 0, 1)`, `r = 1.0`. | Shared `R16G16B16A16_FLOAT` (`xyz = N_world`, `w = perceptualRoughness`) for future `sl.dlss_nr` / diagnostics | `[VERIFIED-IN-SRC]` (unpack) / `[NEEDS-LIVE-PROBE]` (official SDK key) |
| **Diffuse Albedo + Flags** | `RTV1` (`R8G8B8A8_TYPELESS` -> `UNORM`): `.rgb` diffuse albedo, `.a` material flags | Direct unpack into shared `R8G8B8A8_UNORM` (`rgb = saturate(albedo)`, `a = 1.0` on geometry / `0.0` on sky) | Shared `R8G8B8A8_UNORM` for future `sl.dlss_nr` | `[VERIFIED-IN-SRC]` (unpack) / `[NEEDS-LIVE-PROBE]` (official SDK key) |
| **Specular `F0` + AO + Linear Roughness** | `RTV2` (`R8G8B8A8_TYPELESS` -> `UNORM`: `.rgb = F0`, `.a = AO`) + `RTV0.r` | `alpha = r * r`, `metallic = saturate((max(F0.rgb) - 0.04) / 0.96)` -> packed `R16G16B16A16_FLOAT` (`r = r`, `g = alpha`, `b = metallic`, `a = ao`) | Shared `R16G16B16A16_FLOAT` material guide | `[VERIFIED-IN-SRC]` |
| **HUD / Canopy Isolation** | `UiLayer` (`hdrLayerTex_`, `ldrLayerTex_`, `multLayerTex_`) | NR executes strictly before `UiCompositePass`; `DLSSNR.UI = null`, `DLSSNR.UICorrection = 0` | Zero HUD contamination invariant | `[VERIFIED-IN-SRC]` |
| **Camera / Reset** | `SceneCbLayout` (`cb1` 5360B/5376B) + `onResize()` + `isPauseOrModalMenuActive` | Set `DLSSNR.Reset = 1` on first frame, cut, resize, or resume from menu/loading; skip NR during pause/loading screens | `DLSSNR.Reset` | `[VERIFIED-IN-SRC]` |

---

## 6. Live Probe Checklist (RTX 3060 + User-Staged `nvngx_dlssnr.dll`)

Items marked `[NEEDS-LIVE-PROBE]` to verify on the first live Elite Dangerous 4.5.x run with user-staged `nvngx_dlssnr.dll` (`310.8.SF.0`) and NVIDIA driver `>= 616.56`:
1. Confirm `_nvngx.dll` D3D12 `CreateFeature(18)` resolves `nvngx_dlssnr.dll` from `PathListInfo` while EDPE's D3D11 `NgxContext` (DLSS SR) is active in the same process.
2. Confirm `NVSDK_NGX_D3D12_EvaluateFeature` succeeds with `DLSSNR.DepthInverted = 1` and `OutMotion` (`prev - cur`) sign parity (no trailing/inverted ghosting on camera pan).
3. Confirm linear HDR (`R16G16B16A16_FLOAT` from `s_clean_hdr_scene_texture`) output stability at `HookPoint=0` (`Render`) vs `HookPoint=1` (`Upscaled`) without highlight flashing or black-crush.
4. Measure 1440p GPU pass cost (ms) on RTX 3060 at `HookPoint=0` (`Render`, 1 pass) vs `HookPoint=1` (`Upscaled`).
