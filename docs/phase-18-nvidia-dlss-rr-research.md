# Phase 18 Technical Analysis & Roadmap: Neural Rendering (DLSS-NR) & G-Buffer Reconstruction

**Date:** 2026-12-15
**Base Commit:** `ebe4b8e` (`v0.9.0`, `master`)
**Scope:** Phase 18 ([PLAN.md](../PLAN.md) §1 & §4; [README.md](../README.md#roadmap); [STATUS.md](../STATUS.md); `AGENTS.md` shared temporal inputs, vendor isolation, fail-open, and Linux/Proton shader invariants)
**Prerequisites (Shipped in `master`):** Phase 2/3 (Cobra 4-MRT G-Buffer & `DSV #2`), Phase 4 (`SceneCbLayout` 5360/5376B), Phase 6 (`MotionPass` `OutMotion`/`OutDepth`/`OutClass`/`OutReactive`), Phase 8/9 (`NgxContext` DLAA/DLSS SR), Phase 12 (`UiLayer` 3-layer HUD isolation), Phase 13 (`D3D11D3D12Bridge`), Phase 15 (`NvidiaStreamlineFgBackend` v2.14.16), Phase 16 (FSR 4.1.2, DittoSR 0.7.0, XeSS 3.0.2)
**Status:** `IMPLEMENTED & UNIT-TESTED (18.1–18.3; AWAITING LIVE IN-GAME VERIFICATION)`
- **Actionable Cross-Vendor Track (`PURSUE` / `RESEARCH GATE`):** G-Buffer DXBC verification (`18.1`), cross-vendor G-Buffer-guided reactive/specular masking (`18.2a`), and pre-lighting Geometric Specular Anti-Aliasing (`18.2b`) — native D3D11 compute, zero external DLLs, all GPUs (NVIDIA/AMD/Intel), Windows + Linux/Proton. Also prepares the verified `GBufferFrameInputs` foundation needed for future Neural Rendering.
- **Primary Neural Rendering Target (`EXPERIMENTAL — USER-STAGED COMMUNITY RUNTIME`):** **NVIDIA DLSS-NR (DLSS 5 — 3D-Guided Neural Rendering, `sl.dlss_nr` / `kFeatureDLSS_NR`)** (`18.3`) — declared in Streamline v2.14.0–2.14.16 changelog (RTX 50 Series), while official public SDK headers/runtime remain NDA-gated as of December 2026. Until official public NVIDIA SDK binaries ship, EDPE will support **user-staged runtime loading from community repositories/libraries** (dynamic `LoadLibraryExW` + fail-open; never bundled in the EDPE git repo or GitHub/Nexus release archives).
- **Explicitly Rejected Denoisers / Ray Reconstruction (`REJECT`):** **NVIDIA DLSS-RR (`nvngx_dlssd.dll` / `sl.dlss_d.dll`)**, **AMD FSR Ray Regeneration 1.2.1 (`amd_fidelityfx_denoiser_dx12.dll`)**, **Legacy FidelityFX Denoiser (`ffx_denoiser`)**, **NVIDIA NRD (`REBLUR`/`RELAX`/`SIGMA`)**, **Intel XeSS 3.0.2** (no denoiser), and **Intel OIDN** (offline spatial). Cobra is a purely rasterized D3D11 renderer with zero DXR rays — ray-tracing denoisers offer no viable quality/cost upside over EDPE's existing temporal upscalers (`DLSS SR Preset K/M`, `FSR 4.1.2`, `XeSS 3.0.2`).

---

## 1. Codebase Audit & Current Cobra G-Buffer Baseline

### 1.1 Stale & Inaccurate Claims Audited Against `master` (`ebe4b8e`) (`VERIFIED`)

The previous revision of this document (`2026-11-14`) conflated EDPE's roadmap target (**NVIDIA DLSS-NR / Neural Rendering**) with **NVIDIA DLSS-RR (Ray Reconstruction / `dlssd`)**, and predated Phases 13–16, Elite Dangerous 4.5.0.0 ("Law & Disorder", build 337337), removal of `F8` debug hotkeys, Streamline v2.14.16's `sl.dlss_nr` announcement, and the Issue #54 NGX shutdown analysis. All discrepancies resolved across the repository:

| Document & Location | Outdated / Conflicting Statement | Verified Reality in `master` (`ebe4b8e`) | Resolution |
| :--- | :--- | :--- | :--- |
| `docs/phase-18-nvidia-dlss-rr-research.md:1-85` | Treated Phase 18 as an **NVIDIA DLSS-RR (`nvngx_dlssd.dll`)** feasibility probe and assumed `DLSS-NR` was merely a misnomer for `DLSS-RR`. | EDPE's intended neural target is **NVIDIA DLSS-NR (DLSS 5 — 3D-Guided Neural Rendering, `sl.dlss_nr`)**, announced in Streamline v2.14.0+ (`kFeatureDLSS_NR`), currently **NDA-gated** with no public runtime. **DLSS-RR** makes no sense for Cobra's purely rasterized D3D11 renderer (no DXR rays). | Reject **DLSS-RR** explicitly; refocus Phase 18 on cross-vendor G-Buffer reconstruction (`18.1`–`18.2`) and official **DLSS-NR (`sl.dlss_nr`)** readiness (`18.3`). |
| `docs/phase-18-nvidia-dlss-rr-research.md:4,25` | Referenced outdated `PLAN.md §44` and treated Phase 13 (`D3D11D3D12Bridge`) and Phase 15 (Streamline) as future prerequisites. | `PLAN.md` was reorganized (Phase 18 is in §4); `D3D11D3D12Bridge` (`src/d3d12_bridge.h`), `D3D12ProxyPresenter`, and `NvidiaStreamlineFgBackend` (Streamline v2.14.16) are **already shipped and verified** in `master`. | Update prerequisites to reflect shipped Phases 13–16 and Streamline v2.14.16 bridge readiness. |
| `docs/phase-18-nvidia-dlss-rr-research.md:42,79`, `docs/roadmap-research-overview.md:38` | Assumed a single **5376-byte (1344-float)** `CB0` layout (`cam@932`, `proj@1080`). | `src/elite_camera.h:11-57` implements `SceneCbLayout` supporting both **5360-byte (1340-float)** `cb1` (Elite 4.5.0.0+ build 337337, runtime-detected `cam@928/932`, `proj@1076`) and legacy **5376-byte** (`<= 4.4`, `cam@932`, `proj@1080`). | Reference `SceneCbLayout` (`5360/5376B`) everywhere. |
| `docs/phase-18-nvidia-dlss-rr-research.md:73` | Referenced **`F8` Dev mode** for capturing snapshots and outdated `STATUS.md` line numbers (`lines 24–43`, `line 49`). | `F8` debug hotkeys were removed; developer diagnostics live behind `DEV=1` in `edpe.ini` and `F5 -> Debug -> Debug View` (`docs/phase-17-low-latency-framework-research.md:80`, `STATUS.md:48,52`). | Replace `F8` references with `DEV=1` + `F5 -> Debug -> Debug View`. |
| `docs/roadmap-research-overview.md:93-101` | Listed `UpscalerBackend` as `None=0..IntelXess=4, NvidiaDlssRR=5`. | `src/temporal_inputs.h:13-21` defines `None=0`, `NvidiaDlss=1`, `AmdFsr=2`, `Taa=3`, `BasicTaa=4`, `DittoSr=5`, `IntelXess=6`. | Sync `docs/roadmap-research-overview.md` to actual `src/temporal_inputs.h` values and remove `NvidiaDlssRR`. |
| `docs/phase-18-nvidia-dlss-rr-research.md` (entire doc) | Omitted NGX/Streamline shutdown crash/hang lessons, Linux/Proton `vkd3d-shader` rules, and all cross-vendor/AMD/Intel alternatives. | `src/ngx_context.h:13` documents >20s `Shutdown1` hangs; Issue #54 (`v0.8.3`, `0xBAD00004`) required `cleanupPartialInit` (`src/ngx_context.cpp:430-440`); Streamline forbids mid-session `slShutdown()` (`src/nvidia_sl_fg_backend.cpp:504,565,1295`); `AGENTS.md:44-49` mandates strict `vkd3d-shader` rules. | Add lifecycle hardening, `vkd3d-shader` checklist, and full cross-vendor alternatives evaluation. |

### 1.2 Cobra 4-MRT G-Buffer & Scene Resource Map (`VERIFIED` vs. `EXPERIMENTAL`)

Grounded in [`docs/render-passes.md`](render-passes.md), [`docs/renderdoc-pipeline-analysis.md`](renderdoc-pipeline-analysis.md#L35-L65), [`src/elite_camera.h`](../src/elite_camera.h#L11-L57), [`src/motion_pass.h`](../src/motion_pass.h#L35-L37), and [`src/ui_layer.h`](../src/ui_layer.h):

| Resource | Format & Pipeline Stage | Evidence Tag | Verified Facts vs. Remaining Gaps |
| :--- | :--- | :---: | :--- |
| **`MRT RTV0`** (Roughness + View-Space Normals) | `DXGI_FORMAT_R10G10B10A2_TYPELESS` / `UNORM` (`bind=0xA8`, `UAV=1`, Passes 09–10) | `VERIFIED` | **DXBC-verified on live Elite 4.5.x Pass 23–24 shaders (`eid_1281_CS`..`eid_1461_CS`):** `.r` (10-bit) = **Perceptual Roughness** `r = clamp(rtv0.r, 0.05, 1.0)` with GGX `alpha = r^2`, `alpha^2 = r^4`; `.gb` (10+10-bit) = **Lambert Azimuthal Equal-Area (Spheremap)** view-space unit normal (`fenc = gb*4-2`, `f = dot(fenc,fenc)`, `g = sqrt(max(1 - f*0.25, 0))`, `N = (fenc*g, f*0.5 - 1)`). |
| **`MRT RTV1`** (Diffuse Albedo + Flags) | `DXGI_FORMAT_R8G8B8A8_TYPELESS` / `UNORM` (`bind=0xA8`, Passes 09–10) | `VERIFIED` | **DXBC-verified on live Elite 4.5.x:** `.rgb` = **Diffuse Albedo** (scaled by `1/pi` in lighting); `.a` = 8-bit material flags (`uint(a*255+0.5)`: bit 7 `128` = unlit/no-AO override, bit 6 `64` = monochrome F0, bit 5 `32` = two-sided normal flip). |
| **`MRT RTV2`** (Specular `F0` + AO) | `DXGI_FORMAT_R8G8B8A8_TYPELESS` / `UNORM` (`bind=0xA8`, `UAV=1`, Passes 09–10) | `VERIFIED` | **DXBC-verified on live Elite 4.5.x:** `.rgb` = **Specular Reflectance `F0`** (direct Schlick Fresnel input; dielectrics ~`0.039`, metals up to `0.573+`); `.a` = **Ambient Occlusion / Cavity** (`0.847..1.000`). |
| **`MRT RTV3`** (Emissive / Glow) | `DXGI_FORMAT_R11G11B10_FLOAT` (First exit after Pass 10; rebound for lighting) | `VERIFIED` | Verified in-game (`STATUS.md:109-115`): at first exit holds emissive/glow only (used by `MotionPass` for emissive reactive flagging); rebound for Pass 23–24 deferred lighting resolve. |
| **`DSV #2`** (Scene Depth & Stencil) | `DXGI_FORMAT_R32G8X24_TYPELESS` (`R32_FLOAT` SRV, stencil `0x80` cockpit) | `VERIFIED` | Reversed-Z, clear `0.0`, $B = 0.025$ ($z_{\text{view}} = B / z_{\text{raw}}$), `STATUS.md:98-105`. Canonicalized to `OutDepth` (`R32_FLOAT`) by `MotionPass`. |
| **`s_clean_hdr_scene_texture`** | `DXGI_FORMAT_R11G11B10_FLOAT` (Pre-HUD post-lighting HDR) | `VERIFIED` | Latched after deferred lighting before cockpit HUD (`UiLayer` 3-layer separation: `hdrLayerTex_`, `ldrLayerTex_`, `multLayerTex_`). |
| **`MotionPass` Outputs** | `OutMotion` (`R16G16_FLOAT`), `OutDepth` (`R32_FLOAT`), `OutClass` (`R8_UINT`), `OutReactive` (`R8_UNORM`) | `VERIFIED` | `prev - cur` render-pixel displacement (`motionJittered = false`, `motionIsLowRes = true`), `src/motion_pass.h:35-37`, `src/motion_pass.cpp:623-642`. |
| **`cb1` Scene Camera (`SceneCbLayout`)** | `5360B` (Elite 4.5+ build 337337, 1340 floats) / `5376B` (`<= 4.4`, 1344 floats) | `VERIFIED` | Auto-detected at runtime (`src/elite_camera.h:24-57`, `src/context_census.cpp:9891-9918`): `cam@928/932`, `proj@1076/1080`, `origin@1096/1100`, `rot@1104/1108`. |
| **Raw Pre-Lighting RT / SSR / Shadow Radiance** | Separate 1-spp diffuse/specular/shadow buffers | `VERIFIED` (Absent) | **Not exposed / not generated.** Cobra is a purely rasterized D3D11 deferred renderer with **no DXR rays**; Pass 23–24 resolves lighting directly into `R11G11B10_FLOAT`. |

---

## 2. Nomenclature, Licensing & Binary Rejection Policy (`SDK-DOCUMENTED`)

1. **Official NVIDIA Feature Distinction (`NVIDIA/DLSS` + `NVIDIA-RTX/Streamline` v2.14.16):**
   - **DLSS 5 — 3D-Guided Neural Rendering (`DLSS-NR` / `sl.dlss_nr`):** Announced by NVIDIA in September 2026 and listed in `NVIDIA-RTX/Streamline/changelog.txt` (Release `2.14.0`: *"Added support for DLSS 3D-Guided Neural Rendering with a new plugin: `sl.dlss_nr`"*). Designed to enhance lighting and material detail over rendered frames (including rasterized pipelines) using scene color, motion vectors, and 3D/G-Buffer guides with developer intensity/masking controls (RTX 50 Series). **Current SDK status (`UNVERIFIED / NDA-GATED`):** As of December 2026, public Streamline v2.14.16 packages declare `kFeatureDLSS_NR` without shipping the `sl.dlss_nr` plugin, headers, integration guide, or runtime DLL.
   - **DLSS Ray Reconstruction (`DLSS-RR` / `sl.dlss_d` / `nvngx_dlssd.dll`):** Feature ID `NVSDK_NGX_Feature_RayReconstruction = 13` (`NVIDIA/DLSS/include/nvsdk_ngx_defs.h`). A ray-tracing denoiser built for noisy 1-spp DXR workloads — **not** EDPE's target and explicitly **rejected** for Phase 18 (see §3.2).
2. **Runtime Staging & Redistribution Policy (`AGENTS.md` Licensing & Security):**
   - **Never bundle proprietary or community-sourced NR DLLs** into the EDPE git repository or GitHub/Nexus release packages.
   - Until NVIDIA publishes an official public `sl.dlss_nr` SDK runtime, Phase `18.3` loads NR libraries exclusively as **user-staged external binaries from community repositories/libraries** (opt-in dynamic loading via `LoadLibraryExW` with strict **fail-open** fallback to standard upscaling when absent or incompatible).
   - Every evaluated SDK must respect redistribution terms and preserve copyright notices.

---

## 3. Evaluation of Neural Rendering, Vendor Denoisers & Cross-Vendor Alternatives

### 3.1 NVIDIA DLSS-NR — DLSS 5 3D-Guided Neural Rendering (`sl.dlss_nr`) (`UNVERIFIED / NDA-GATED`)

- **Why It Fits Phase 18's Original Intent:** Unlike ray-tracing denoisers (DLSS-RR / FSR Ray Regeneration / NRD) that require noisy 1-spp DXR radiance buffers absent in Cobra, DLSS-NR (`sl.dlss_nr`) is positioned by NVIDIA as a 3D-guided neural rendering pass operating over a rendered frame using color, motion vectors, and G-Buffer/camera guides to improve lighting and material fidelity.
- **Architectural Readiness in EDPE `master` (`VERIFIED`):**
  - `D3D11D3D12Bridge` (Phase 13) and `NvidiaStreamlineFgBackend` (Phase 15, Streamline v2.14.16 with `sl::PreferenceFlags::eUseManualHooking`) already provide the D3D12 interop and Streamline lifecycle host.
  - `UiLayer` (Phase 12) already isolates cockpit holographic HUD draws from `s_clean_hdr_scene_texture`, preventing HUD distortion if a neural pass runs on the world buffer.
  - Completing Phase `18.1` (verified `RTV0..3` DXBC unpacking + `GBufferFrameInputs`) ensures all expected 3D guides (albedo, normals, roughness, depth, MVs, `SceneCbLayout` matrices) are already verified and vendor-neutral whenever the official SDK ships.
- **Interim Loading Strategy & Hard Constraints:**
  - **Interim community-sourced runtime:** Because Streamline v2.14.16 does not yet ship public `sl.dlss_nr` headers or runtime DLLs (official SDK is NDA-gated), Phase `18.3` will initially load NR libraries from **user-staged community repositories/libraries** at runtime (never bundled in EDPE releases), transitioning to official NVIDIA SDK binaries once publicly released.
  - **Fail-Open & Shutdown Rules (`VERIFIED` in EDPE):** Any Streamline / NR runtime integration must follow EDPE's existing Streamline safety rules (`src/nvidia_sl_fg_backend.cpp:504,565,1295`: unload feature only, never call mid-session `slShutdown()`/`FreeLibrary`), NGX partial-init cleanup lessons (Issue #54, `src/ngx_context.cpp:430-440`), and clean fallback to standard upscaling when user-staged DLLs are absent, mismatched, or unsupported.
- **Verdict:** **`EXPERIMENTAL (COMMUNITY-STAGED)`** (Phase `18.3` — user-staged community repositories/libraries until official public NVIDIA `sl.dlss_nr` SDK ships).

---

### 3.2 NVIDIA DLSS Ray Reconstruction (`nvngx_dlssd.dll` / `sl.dlss_d.dll`) (`SDK-DOCUMENTED` — **`REJECT`**)

- **Why DLSS-RR Makes No Sense in Elite Dangerous:**
  - Cobra is a **purely rasterized D3D11 deferred renderer** with **zero DXR rays** and zero stochastic 1-spp shadow, GI, or glossy reflection buffers.
  - Although `NVSDK_NGX_D3D11_DLSSD_Eval_Params` (`nvsdk_ngx_helpers_dlssd_d3d.h`) technically supports D3D11 (and `sl.dlss_d` supports D3D12), Cobra cannot supply `pInSpecularHitDistance` or `pInSpecularMotionVectors`, and would require synthesizing `pInSpecularAlbedo` (`EnvBRDFApprox2`) from G-Buffer estimates.
  - As documented in `NVIDIA-RTX/Streamline/docs/ProgrammingGuideDLSS_RR.md`, feeding rasterized SSR and pre-convolved cubemap reflections without specular hit distances causes DLSS-RR to misclassify reflections as surface-locked diffuse paint — producing **"plastic look" over-smoothing** on brushed metal or **smearing specular highlights** along geometry motion vectors, performing *worse* than EDPE's already-shipped **DLSS SR Transformer presets (`K`/`L`/`M`)**.
- **Deployment & Stability Overhead:** Proprietary NVIDIA RTX SDKs License (~40–60 MB `nvngx_dlssd.dll`), no automatic OTA updates under `NVSDK_NGX_ENGINE_TYPE_CUSTOM` without a registered numeric NVIDIA AppID, plus documented NGX shutdown hang risk (`src/ngx_context.h:13` >20 s in `Shutdown1`) and Issue #54 partial-init crash surface (`src/ngx_context.cpp:430-440`).
- **Verdict:** **`REJECT`** (wrong problem domain for a rasterized renderer; zero justification to invest engineering or UI complexity).

---

### 3.3 AMD FSR "Redstone" Ray Regeneration 1.2.1 & Legacy FidelityFX Denoiser (`SDK-DOCUMENTED` — **`REJECT`**)

1. **AMD FSR Ray Regeneration 1.2.1 (`GPUOpen-LibrariesAndSDKs/FidelityFX-SDK` v2.4.0 "Redstone", `amd_fidelityfx_denoiser_dx12.dll`):**
   - **Input Stage & DXR Dependency:** Decoupled ML denoiser (`Kits/FidelityFX/docs/techniques/denoising.md`) operating on **individual raw pre-lighting stochastic RT signals** (`ffxDispatchDescDenoiserDirectDiffuse`, `DirectSpecular`, `IndirectDiffuse`, `IndirectSpecular`, `DominantLight`, `AmbientOcclusion`, `SpecularOcclusion`, with specular ray length in `.a`). Cannot operate on Cobra's post-lighting composite HDR (`s_clean_hdr_scene_texture`).
   - **API & Hardware Requirements (`gpuopen.com/amd-fsr-sdk/`):** Strictly **DirectX 12 + Shader Model 6.6 + Windows 11**, and **AMD Radeon RX 9000 Series (RDNA 4) GPUs and above ONLY** (no Vulkan, no D3D11, no RDNA 2/3, no NVIDIA/Intel).
   - **License (`Kits/FidelityFX/docs/license.md`):** Samples/headers are MIT, while the pre-built signed `amd_fidelityfx_denoiser_dx12.dll` carries an AMD **binary-only, no-reverse-engineering redistribution license**.
   - **Verdict:** **`REJECT`**.

2. **Legacy AMD FidelityFX Denoiser (`ffx_denoiser` — Reflections / Shadows) & `ffx_sssr` (FidelityFX SDK 1.1.4):**
   - **Status & License (`gpuopen.com/amd-fidelityfx-sdk-1/`, `gpuopen.com/fidelityfx-denoiser/`):** Open-source **MIT**, deprecated to SDK 1.1.4 (May 2025).
   - **API & Input Requirements:** DX12/Vulkan only (no D3D11 backend) and requires **isolated raw reflection radiance + ray-length/variance** or **raw per-light shadow visibility masks** *before* deferred lighting composition — absent in Cobra without fragile pass-level interception.
   - **Verdict:** **`REJECT`**.

---

### 3.4 NVIDIA NRD — Real-Time Denoisers (`REBLUR`, `RELAX`, `SIGMA`) (`SDK-DOCUMENTED` — **`REJECT`**)

- **Source & Capabilities (`github.com/NVIDIA-RTX/NRD`):** Cross-vendor compute denoisers (`REBLUR`, `RELAX`, `SIGMA`) running across NVIDIA, AMD, and Intel GPUs.
- **License (`NVIDIA-RTX/NRD/master/LICENSE.txt`):** **Proprietary NVIDIA RTX SDKs License** (NOT MIT/Apache).
- **Cobra Fit Analysis:** Strictly requires **demodulated pre-lighting 1-spp radiance** (`NRD(diffuseRadiance / albedo) * albedo`, `NRD(specularRadiance / envBRDF) * envBRDF`) and ray hit distances (`REBLUR_FrontEnd_GetNormHitDist`). Feeding Cobra's composite post-lighting HDR buffer violates NRD's assumptions and destroys texture detail.
- **Verdict:** **`REJECT`**.

---

### 3.5 Intel XeSS SDK 3.0.2 & Intel Open Image Denoise (OIDN) (`SDK-DOCUMENTED` — **`REJECT`**)

1. **Intel XeSS SDK 3.0.2 (`github.com/intel/xess`, MIT headers + Intel Simplified Software License DLLs):** Ships **XeSS-SR** (already integrated in Phase 16), **XeSS-FG**, and **XeLL** (Phase 17.5). Contains **no real-time denoiser or neural rendering module**.
2. **Intel Open Image Denoise (OIDN, `github.com/RenderKit/oidn`, Apache-2.0):** Spatial-only U-Net denoiser (no native temporal motion-vector accumulation, no D3D11 compute path) designed for offline/interactive path tracing, with tens to hundreds of milliseconds per frame and severe temporal boiling in real-time gameplay.
- **Verdict:** **`REJECT`**.

---

### 3.6 Cross-Vendor Native D3D11 G-Buffer Methods (All GPUs + Linux/Proton) (`EXPERIMENTAL`)

While official `sl.dlss_nr` remains NDA-gated, native D3D11 compute passes built on Cobra's verified 4-MRT G-Buffer deliver immediate visual improvements on **NVIDIA, AMD, and Intel GPUs** across **Windows and Linux/Proton**, with **zero external DLLs**, **zero proprietary licensing**, and **trivial fail-open** — while building the exact `GBufferFrameInputs` foundation needed for Phase `18.3`.

#### Method 6A — G-Buffer-Guided Reactive & Specular Masking (`PURSUE` — Highest Immediate ROI)
- **Mechanism:** Extend `MotionPass` (`src/motion_pass.cpp`) or run a lightweight `[numthreads(8, 8, 1)]` pre-pass reading unpacked `RTV1` (normals), `RTV2` (roughness/metalness), and `RTV3` (emissive) to refine `OutReactive` (`R8_UNORM`) and optional `transparencyMask` in `TemporalFrameInputs` (translated to NVIDIA NGX `pInBiasCurrentColorMask` where applicable).
- **Target Artifacts:** High-gloss / low-roughness metallic surfaces (Coriolis station trusses, ship hulls, hangar SSR floors) and sharp normal-map discontinuities -> reduces specular ghosting and smearing across **DLSS SR, FSR 3.1.2/4.1.2, XeSS 3.0.2, DittoSR 0.7.0, and TAAv2**.
- **Cost & Risk:** ~0.05–0.15 ms at 1440p, 0–4 MB VRAM (reuses `OutReactive`); read-only on Cobra `RTV0..3`, instant toggle bypass.

#### Method 6B — Pre-Lighting Geometric Specular Anti-Aliasing (Tokuyoshi & Kaplanyan, 2019/2021) (`RESEARCH GATE`)
- **Primary Reference:** Y. Tokuyoshi & A. S. Kaplanyan, *"Improved Geometric Specular Antialiasing"* (I3D 2019) & *"Stable Geometric Specular Antialiasing with Projected-Space NDF Filtering"* (JCGT 2021).
- **Mechanism:** Estimates screen-space normal variance from `RTV1` via projected-space trace approximation ($\text{tr}(\Sigma) = \sigma^2(\|\Delta \bar{n}^\perp_u\|^2 + \|\Delta \bar{n}^\perp_v\|^2)$) and conservatively filters isotropic GGX roughness in `RTV2` **between Pass 10 exit and Pass 23–24 Deferred Lighting Resolve**:
  $$\bar{\alpha}^2 = \alpha^2 + \min\!\left(2\,\text{tr}(\Sigma),\;\kappa\right), \quad \kappa \approx 0.18$$
- **Target Artifacts:** Suppresses sub-pixel specular shimmering ("fireflies") on Coriolis trusses, orbital rings, ship hull seams, and rocky Odyssey terrain *before* lighting evaluates the GGX NDF.
- **Risks:** Requires 100% verified `RTV1`/`RTV2` DXBC decoding (`18.1`), depth-discontinuity gating so silhouettes do not bleed variance, and conservative $\kappa$ clamping to preserve crisp hangar/cockpit reflections.

#### Method 6C — Lightweight Edge-Aware Bilateral Spatiotemporal Denoise (`DEFER`)
- Post-lighting spatial filtering on `s_clean_hdr_scene_texture` risks softening brushed metal, rivets, and terrain micro-detail because albedo and lighting are already combined. Deferred unless a specific noisy pre-composite pass (e.g., Odyssey settlement shadows or hangar SSR) is isolated separately.

#### Mandatory Linux / Proton (`vkd3d-shader`) Compliance (`VERIFIED` Rule)
Per `AGENTS.md:44-49`, all native D3D11 compute shaders in Phase 18 MUST:
1. Compile via `edpe::d3dCompileOptFlags()` (`src/d3d_compile_flags.h`) — never raw `D3DCOMPILE_OPTIMIZATION_LEVEL3`.
2. Avoid `isfinite`, `isnan`, and `isinf` (use `abs(x) <= 3.402823e38`).
3. Avoid `[unroll]` on `SV_GroupIndex`-bounded loops or indexed local arrays.
4. Guard any `groupshared` (TGSM) array optimizations behind `#ifndef EDPE_NO_LDS` (or use zero-LDS `[numthreads(8,8,1)]` kernels).
5. Pass `python tests/check_linux_shaders.py` (and `--vkd3d` in Linux CI).

---

## 4. Comparative Evaluation Matrix & Verdicts

| Method / SDK | Cobra Raster Fit (No DXR) | Required Cobra Inputs (`VERIFIED` vs. `GAP`) | GPU & OS Coverage | Est. 1440p Cost (GPU / VRAM) | Visual Degradation Risk | License, Redistribution & OTA Risk | Verdict |
| :--- | :--- | :--- | :--- | :--- | :--- | :--- | :---: |
| **G-Buffer Reactive & Specular Masking** *(Native D3D11 CS)* | **High** (enhances all rasterized temporal upscalers) | `VERIFIED`: `RTV1`, `RTV2`, `RTV3`, `DSV #2`, `OutReactive`. `GAP`: `RTV1`/`RTV2` DXBC unpack (`18.1`). | **All GPUs** (NV/AMD/Intel); **Win + Linux/Proton** | ~0.05–0.15 ms / ~0–4 MB | **Low** (tunable mask weights; instant bypass) | **None** (100% EDPE code, 0 external DLLs) | **`PURSUE`** (`18.2a`) |
| **Geometric Specular AA** *(Tokuyoshi/Kaplanyan, Native D3D11 CS)* | **High** (designed for rasterized deferred GGX) | `VERIFIED`: `RTV1`, `RTV2`, `DSV #2`. `GAP`: `RTV1`/`RTV2` DXBC unpack + Pass 10->23 hook (`18.1`). | **All GPUs** (NV/AMD/Intel); **Win + Linux/Proton** | ~0.10–0.20 ms / ~4–8 MB | **Low–Medium** (over-roughening if $\kappa$ too high or depth edge unguarded) | **None** (100% EDPE code, 0 external DLLs) | **`RESEARCH GATE`** (`18.2b`) |
| **NVIDIA DLSS-NR (`sl.dlss_nr`)** *(DLSS 5 3D-Guided Neural Rendering)* | **Target Architecture** (designed for 3D-guided neural enhancement over rendered frames) | Expected: HDR color, depth, MVs, G-Buffer (`RTV0..2`), camera (`SceneCbLayout`). Exact contract `EXPERIMENTAL`. | **RTX 50 Series** (official); community libs per target | Unknown (`EXPERIMENTAL`) | Unknown (`EXPERIMENTAL`) | **User-staged only** (community repos/libs loaded externally; never bundled in EDPE releases; official SDK NDA-gated) | **`EXPERIMENTAL (COMMUNITY-STAGED)`** (`18.3`) |
| **Bilateral Spatiotemporal Denoise** *(Native D3D11 CS)* | **Medium** (post-lighting only without pass split) | `VERIFIED`: `s_clean_hdr_scene_texture`, `DSV #2`, `OutMotion`. `GAP`: no demodulated radiance. | **All GPUs**; **Win + Linux/Proton** | ~0.25–0.50 ms / ~16–32 MB | **High** (blurs brushed metal, rivets, terrain detail) | **None** (100% EDPE code) | **`DEFER`** |
| **NVIDIA DLSS-RR** *(`nvngx_dlssd.dll` / `sl.dlss_d.dll`)* | **Poor** (RT denoiser; Cobra has zero DXR rays & no `SpecularHitDist`/MVs) | Missing specular hit distances & specular MVs; requires `EnvBRDFApprox2` synthesis | NVIDIA RTX 20+; Win (Proton partial) | ~1.0–2.0 ms / ~150–300 MB | **Medium–High** ("plastic look" / smeared SSR vs. DLSS SR Preset K/M) | **Medium–High** (NVIDIA proprietary; ~40–60 MB DLL; no OTA without AppID; shutdown hang risk) | **`REJECT`** |
| **AMD FSR Ray Regeneration 1.2.1** *(`amd_fidelityfx_denoiser_dx12.dll`)* | **Incompatible** (requires raw pre-lighting RT signals + ray length) | Missing raw diffuse/specular/dominant-light RT buffers in Cobra | AMD RDNA 4 only; Win11 DX12 only | ~0.8–2.0 ms / ~100–250 MB | **High** (invalid input domain on composite HDR) | **Medium–High** (AMD binary-only, no-RE license; narrow HW) | **`REJECT`** |
| **AMD FidelityFX Denoiser 1.1.4** *(`ffx_denoiser` / `ffx_sssr`)* | **Low** (requires isolated raw SSR/shadow mask pre-lighting) | Missing isolated raw SSR radiance / shadow mask targets | Cross-vendor DX12/VK (no D3D11) | ~0.5–1.0 ms / ~32–64 MB | **High** without true pre-lighting signal split | **Low** (MIT, deprecated to SDK 1.1.4) | **`REJECT`** |
| **NVIDIA NRD** *(`REBLUR` / `RELAX` / `SIGMA`)* | **Incompatible** (requires demodulated pre-lighting 1-spp radiance) | Missing demodulated diffuse/specular/shadow buffers + hit dist | Cross-vendor compute (DX11/DX12/VK) | ~0.6–1.5 ms / ~64–128 MB | **High** (destroys albedo detail on composite HDR) | **Medium** (NVIDIA RTX SDKs proprietary — NOT MIT) | **`REJECT`** |
| **Intel XeSS SDK 3.0.2 / OIDN** | **N/A / Incompatible** (XeSS has no denoiser; OIDN is offline spatial) | OIDN lacks temporal MV support & D3D11 compute path | XeSS: no denoiser; OIDN: CPU/SYCL/CUDA/HIP | OIDN: 20–200+ ms (unusable) | **Severe** (temporal boiling + massive latency) | XeSS: MIT+ISSL; OIDN: Apache-2.0 | **`REJECT`** |

---

## 5. Vendor-Neutral Architectural Integration (`EXPERIMENTAL`)

Per `AGENTS.md` (Shared Temporal Inputs, Vendor Isolation, Fail-Open, and FG Independence), Cobra G-Buffer observation stays strictly inside EDPE's vendor-neutral core (`src/context_census.cpp` + `src/temporal_inputs.h`) with **zero** vendor SDK types leaking into Cobra hooks:

```mermaid
flowchart TD
    GB["Cobra G-Buffer Passes 09-10<br/>RTV0 (Albedo), RTV1 (Normals), RTV2 (Rough/Metal), RTV3 (Emissive), DSV #2"] --> Probe["EDPE G-Buffer Latch (ContextCensus)<br/>Zero-copy SRV handles + validity flags"]

    Probe --> SAA["Optional Pre-Lighting Pass (18.2b)<br/>Geometric Specular AA CS (RTV1+DSV2 -> filtered RTV2)"]
    SAA --> DefLight["Cobra Passes 23-24 Deferred Lighting -> s_clean_hdr_scene_texture"]
    Probe --> Prep["EDPE MotionPass + G-Buffer Reactive/Specular Mask (18.2a)<br/>Enriched OutReactive (R8_UNORM) + GBufferFrameInputs"]

    DefLight --> Inputs["TemporalFrameInputs + optional GBufferFrameInputs"]
    Prep --> Inputs

    Inputs --> SR["Existing IUpscalerBackend<br/>(DLSS SR, FSR 3.1.2/4.1.2, XeSS 3.0.2, DittoSR, TAAv2)"]
    Inputs -. "Phase 18.3 (User-Staged Community Libs / Official SDK)" .-> NR["D3D11D3D12Bridge -> Streamline / NR Runtime<br/>(DLSS-NR Neural Rendering, Fail-Open)"]

    SR --> UI["UiLayer / UiCompositePass -> FgRuntime -> Present"]
    NR -.-> UI
```

### Proposed Vendor-Neutral Struct Extension (`src/temporal_inputs.h`)

```cpp
// Optional vendor-neutral G-Buffer surface handles latched from Cobra Passes 09-10 (Phase 18).
// All pointers are non-owning per-frame views; backends MUST check gbuffer.isValid() and fail open.
struct GBufferFrameInputs {
    ID3D11Texture2D* albedoTex = nullptr;               // Cobra MRT RTV0 (R10G10B10A2_UNORM)
    ID3D11ShaderResourceView* albedoSrv = nullptr;
    ID3D11Texture2D* packedNormalsTex = nullptr;        // Cobra MRT RTV1 (R8G8B8A8_UNORM)
    ID3D11ShaderResourceView* packedNormalsSrv = nullptr;
    ID3D11Texture2D* materialTex = nullptr;             // Cobra MRT RTV2 (R8G8B8A8_UNORM: rough/metal)
    ID3D11ShaderResourceView* materialSrv = nullptr;
    ID3D11Texture2D* emissiveTex = nullptr;             // Cobra MRT RTV3 first-exit (R11G11B10_FLOAT)
    ID3D11ShaderResourceView* emissiveSrv = nullptr;

    bool validForCurrentFrame = false;                  // True only when latched on primary 3D scene pass
    bool normalsUnpacked = false;                       // Reserved if shared unpack pass runs upstream

    bool isValid() const {
        return validForCurrentFrame &&
               (packedNormalsTex != nullptr || packedNormalsSrv != nullptr) &&
               (materialTex != nullptr || materialSrv != nullptr);
    }
};
```

### `UpscalerBackend` Alignment (`VERIFIED`)
`src/temporal_inputs.h:13-21` defines `UpscalerBackend` `0..6` (`None=0`, `NvidiaDlss=1`, `AmdFsr=2`, `Taa=3`, `BasicTaa=4`, `DittoSr=5`, `IntelXess=6`). Phase `18.1`–`18.2` requires **no new `UpscalerBackend` enum value** (G-Buffer enhancements benefit all existing backends transparently), and **no `NvidiaDlssRR` value is planned**. Future official `sl.dlss_nr` (`18.3`) should sit behind an independent neural-rendering / post-world interface (analogous to `IFrameGenerationBackend`) rather than duplicating `IUpscalerBackend`.

---

## 6. Phased Execution Roadmap (`18.1`–`18.3`) & Measurable Go/No-Go Criteria

### Phase 18.1 (`P0`) — Read-Only Cobra G-Buffer & DXBC Channel Verification
- **Scope:** Zero gameplay mutation. Capture Elite 4.5+ (build 337337+) RenderDoc frames and disassemble Pass 23–24 deferred-lighting DXBC pixel shaders (`src/dxbc_hash.cpp` / `tools/rdoc_export.py`).
- **Deliverables:**
  1. Document exact bit/channel layout of `RTV0` (`R10G10B10A2_UNORM`), `RTV1` (`R8G8B8A8_UNORM`), and `RTV2` (`R8G8B8A8_UNORM`) in `docs/render-passes.md` and `docs/renderdoc-pipeline-analysis.md`.
  2. Extract and unit-test exact Cobra `RTV1` normal-unpacking math and `RTV2` roughness/metalness decoding ($\alpha = r^2$ vs. $r$).
  3. Capture `RTV0..2` + `s_clean_hdr_scene_texture` via `DEV=1` `F5 -> Debug -> Debug View` across **Coriolis station exterior**, **hangar interior**, and **Odyssey rocky settlement** to confirm zero cockpit HUD (`UiLayer`) or canopy glass contamination inside `RTV0..2`.
- **Go/No-Go Gate (`18.1`):** 100% deterministic normal unit-length verification (`|N| in [0.99, 1.01]` on opaque geometry) and confirmed roughness/metalness channel mapping across all 3 test scenes.

### Phase 18.2 (`P0`/`P1`) — Cross-Vendor Native D3D11 G-Buffer Enhancements
- **18.2a (`P0`) — G-Buffer-Guided Reactive & Specular Masking:**
  - Feed `RTV1`/`RTV2` into `MotionPass` (or opt-in `[Motion] GBufferReactiveMask=0|1` compute pass) to boost `OutReactive` on low-roughness metallic/SSR surfaces and grazing normal discontinuities.
  - **Go/No-Go Criteria:** GPU cost **`<= 0.15 ms`** at 2560×1440; measurably reduced specular ghosting/smearing on hangar SSR floors and Coriolis trusses across **DLSS SR, FSR 3.1.2/4.1.2, XeSS 3.0.2, and TAAv2**; zero `UiLayer` HUD/canopy contamination; green `python tests/check_linux_shaders.py --vkd3d`.
- **18.2b (`P1`, Research Gate) — Pre-Lighting Geometric Specular Anti-Aliasing:**
  - Prototype opt-in `[Visuals] GeometricSpecularAA=0|1` (Tokuyoshi/Kaplanyan projected-space roughness variance filter on `RTV2` between Pass 10 exit and Pass 23 deferred lighting).
  - **Go/No-Go Criteria:** GPU cost **`<= 0.20 ms`** at 2560×1440; zero D3D11 state-hazard warnings or flicker on resize/scene cuts; visible reduction in metallic shimmering on Coriolis trusses and Odyssey rocky terrain without over-roughening cockpit canopy or hangar reflections; clean fail-open bypass when `RTV1`/`RTV2` latch is absent.

### Phase 18.3 (`P1`/`P2`, User-Staged Community Runtime -> Official SDK) — NVIDIA DLSS-NR (`sl.dlss_nr`, DLSS 5) Integration
- **Runtime Sourcing:** Until NVIDIA publishes public `sl.dlss_nr` SDK binaries, EDPE loads NR libraries dynamically from **user-staged community repositories/libraries** placed alongside `dxgi.dll` (never bundled in git or GitHub/Nexus release archives), with seamless migration to official NVIDIA SDK binaries once released.
- **Integration Strategy:** Reuse `D3D11D3D12Bridge` (Phase 13), `NvidiaStreamlineFgBackend`'s Streamline v2.14+ host (`sl::PreferenceFlags::eUseManualHooking`, feature-only unload without mid-session `slShutdown()`), `UiLayer` pre-HUD world isolation, and `GBufferFrameInputs` verified in Phase `18.1`.
- **Go/No-Go Gate (`18.3`):** Capability-gated runtime probe, strict fail-open to standard upscaling when user-staged NR DLLs are missing/unsupported or fail initialization, zero HUD/cockpit text distortion, and verifiable visual/frametime telemetry across Coriolis exterior, hangar interior, and Odyssey settlement.
---

## 7. Implementation Summary (`feat/phase-18`, `18.1`–`18.3`)

- **Phase 18.1 (`P0`) — Read-Only G-Buffer Tracker & `DEV=1` Debug Views:**
  - Modules: `src/gbuffer_inputs.h`, `src/gbuffer_tracker.h/.cpp`, `src/gbuffer_debug_shader.h`, `src/gbuffer_debug_pass.h/.cpp`, wired into `src/context_census.h/.cpp` and `src/ui.cpp` (`F5 -> Debug -> Debug View` behind `DEV=1`: `RTV0` Albedo, `RTV1` Normals, `RTV2` Roughness/Metal, `RTV1` Normal `|N| in [0.99, 1.01]` Error).
  - Latches `RTV0..3` + `DSV #2` strictly at Pass 10 exit (before Pass 23 deferred lighting, Pass 30 canopy glass, and Pass 35 `UiLayer`) with `SceneCbLayout` (`5360/5376B`) tracking and `GBufferFrameInputs::isValidForFrame()`.
  - Unit test: `gbuffer_inputs` (`tests/gbuffer_inputs_test.cpp`).
- **Phase 18.2a (`P0`) — Cross-Vendor D3D11 G-Buffer Reactive & Specular Masking:**
  - Modules: `src/gbuffer_reactive_logic.h`, `src/gbuffer_reactive_shader.h`, `src/gbuffer_reactive_pass.h/.cpp` (`vkd3d-shader`-compliant `[numthreads(8,8,1)]` compute pass, zero external DLLs, monotonic `max(existingReactive, gbufferReactive)` enrichment of `OutReactive` for all upscalers).
  - Config (`edpe.ini` `[GBuffer]`): `ReactiveMask=1` (default ON), `ReactiveStrength=0.65`.
  - Unit test: `gbuffer_reactive_pass` (`tests/gbuffer_reactive_pass_test.cpp`).
- **Phase 18.2b (`P1`, Opt-In) — Pre-Lighting Geometric Specular AA:**
  - Modules: `src/specular_aa_logic.h`, `src/specular_aa_shader.h`, `src/specular_aa_pass.h/.cpp` (Tokuyoshi & Kaplanyan JCGT 2021 p. 47 Listing 5 projected-space normal variance roughness filter on `RTV0.r` triggered once per frame immediately before Pass 23 deferred lighting via `CS-DefLight` / `RTV-DefLight` after Pass 09 world, Pass 10 cockpit, and Pass 13 decals complete; symmetric 4-neighbor depth-edge gated using current-frame `DSV #2` snapshot, `kappa=0.18`, `sigma^2=1/(2*pi) ~= 0.15915494`, CS-only state save/restore, direct UAV write into live `RTV0` when unbound and UAV-capable with scratch+`CopyResource` fallback, clean fail-open when scratch allocation or `GBufferFrameInputs` fails).
  - Config (`edpe.ini` `[GBuffer]`): `GeometricSpecularAA=0` (default OFF), `SpecularAaStrength=0.16`.
  - Unit test: `specular_aa_pass` (`tests/specular_aa_pass_test.cpp`).
- **Phase 18.3b (`P0`/`P1`, `DEV=1` / Opt-In) — Direct User-Staged NVIDIA DLSS 5 Neural Rendering (`nvngx_dlssnr.dll`, NGX Feature 18):**
  - ABI & mapping specification: `docs/phase-18-dlss5-nr-abi-spec.md` (derived from `DLSS5oneclick` / `OptiScaler_DLSSNR` / `optiscaler-dlss5`; distinguishes `[VERIFIED-IN-SRC]` vs `[NEEDS-LIVE-PROBE]` items).
  - Modules:
    - `src/gbuffer_unpack_logic.h`, `src/gbuffer_unpack_shader.h`, `src/gbuffer_unpack_pass.h/.cpp` (`vkd3d-shader`-compliant D3D11 compute pass unpacking Cobra 4.5.x `RTV0..2` into `NormalRough` `R16G16B16A16_FLOAT`, `Albedo` `R8G8B8A8_UNORM`, and `Material` `R16G16B16A16_FLOAT`).
    - `src/d3d12_bridge.h/.cpp` (`NeuralRenderingBridgeSlots` lazily allocated only when `[NeuralRendering] Enabled=1`, zero VRAM overhead when off).
    - `src/nvidia_dlss_nr_backend.h/.cpp` & `src/dlss_nr_config_logic.h` (direct `_nvngx.dll` NGX Feature 18 proxy with dynamic `LoadLibraryExW` for `nvngx_dlssnr.dll`, driver capability vtable probe, `HookPoint::Render` pre-upscale / `HookPoint::Upscaled` post-upscale strictly before `UiLayer`, `cleanupPartialInit()`, zero mid-session `slShutdown()`/`FreeLibrary()`, `abandonForProcessExit()` in `FgRuntime::onProcessExit()`, Wine/Proton & missing-DLL fail-open).
    - Wired into `UpscalerManager::evaluate()` / `shutdown()` (`src/upscaler_backend.cpp`) and `F5 -> Debug` (`src/ui.cpp`) with DLL probe button and live telemetry. Zero bundled NR binaries; zero NVIDIA DLSS-RR code.
  - Config (`edpe.ini` `[NeuralRendering]`): `Enabled=0` (default OFF), `LibraryPath=`, `HookPoint=0` (`Render`), `DetailStability=1` (`Auto`), `Style=0`, `Preset=0`, `Intensity=1.00`, `LocalStructure=1.00`, `LocalTone=1.00`.
  - Unit tests: `gbuffer_unpack_pass` (`tests/gbuffer_unpack_pass_test.cpp`) and `nvidia_dlss_nr` (`tests/nvidia_dlss_nr_test.cpp`).

- **Live Audit Correction (Elite 4.5.x Hangar, `2026-12-18`):** Live `DEV=1` G-Buffer inspection confirmed that Cobra binds **World Normals on `RTV0`** (`DXGI_FORMAT_R10G10B10A2_TYPELESS`, view `UNORM`, `bind=0xA8`), **Albedo on `RTV1`** (`DXGI_FORMAT_R8G8B8A8_TYPELESS`, view `UNORM`, `bind=0xA8`), and **Roughness/Metal on `RTV2`** (`DXGI_FORMAT_R8G8B8A8_TYPELESS`, view `UNORM`, `bind=0xA8`, `UAV=1`) — correcting the earlier swapped `RTV0`/`RTV1` assumption from `docs/renderdoc-pipeline-analysis.md`.
