# Uncompleted Roadmap Phases (13–19): Technical Research Overview & Synthesis

**Updated:** 2026-12-18 (initial research: 2026-11-14)
**Scope:** Phases 13–19 ([README.md](../README.md#roadmap), [PLAN.md](../PLAN.md))
**Target Baseline:** EDPE `feat/phase-17` (`dxgi.dll` D3D11 proxy + `[Proxy] ChainDxgiDll`, `SceneCbLayout` 5360/5376B across Elite 4.5.x builds `337337`/`337574`/`337764`, `TemporalFrameInputs`, `IUpscalerBackend` with DLSS SR, FSR 3.1.2/4.1.2, DittoSR 0.7.0, XeSS 3.0.2, TAA/TAAv2, Compute `MotionPass` + `ResidualFlowPass`, `UiLayer`, `D3D11D3D12Bridge`, `D3D12ProxyPresenter`, `FgRuntime`, `LatencyManager` + `ILatencyBackend` + `FrameLimiter`, `SamplerBiasManager`)
**Status:** Phases 13–16 `VERIFIED IN-GAME` (except Intel Arc XMX & Blackwell MFG hardware checks); Phase 17 `17.1–17.5 IMPLEMENTED & UNIT-TESTED`; Phase 18 `18.1–18.3 IMPLEMENTED & UNIT-TESTED (awaiting live in-game verification; DLSS-NR user-staged, DLSS-RR rejected)`; Phase 19 `PARTIAL (DXGI chaining shipped; 19.1–19.4 defined)`.

---

## 1. Purpose & Evidence Conventions

This document synthesizes comprehensive SDK, reverse-engineering, and open-source ecosystem research for every uncompleted phase in EDPE's roadmap (Phases **13 through 19**). Each phase has a dedicated deep-dive specification in `docs/`:

| Phase | Milestone | Document | Current Status in `README.md` |
|:---:|:---|:---|:---|
| **13** | D3D11 / D3D12 Interoperability (`D3D11D3D12Bridge` + `D3D12ProxyPresenter`) | [phase-13-d3d11-d3d12-interop-research.md](phase-13-d3d11-d3d12-interop-research.md) | `Verified in-game (v0.8.0)` |
| **14** | AMD FSR Frame Generation (`AmdFsrFgBackend` + `FgUiPackPass` + `FgRuntime`) | [phase-14-amd-fsr-frame-generation-research.md](phase-14-amd-fsr-frame-generation-research.md) | `Verified in-game (v0.8.0)` |
| **15** | NVIDIA Streamline / DLSS Frame Generation (`NvidiaStreamlineFgBackend`) | [phase-15-nvidia-streamline-dlssg-research.md](phase-15-nvidia-streamline-dlssg-research.md) | `Verified in-game (v0.8.2+, capability-gated; Blackwell MFG awaiting HW check)` |
| **16** | Intel XeSS 3.0.2, AMD FSR 4.1.2 & DittoSR 0.7.0 | [phase-16-intel-xess-research.md](phase-16-intel-xess-research.md) | `Verified (FSR 4.1.2, DittoSR 0.7.0 & XeSS DP4a verified; Arc XMX awaiting HW check)` |
| **17** | Low-Latency, Frame Pacing & Stability (`17.1`–`17.5`: Flip Model, opt-in Waitable SwapChain, `MaxFrameLatency`, `LatencyManager`, VRR/stand-down, F7 telemetry, NVAPI Reflex D3D11, Streamline `sl.reflex`/`sl.pcl` InputSample & telemetry, Anti-Lag 2 DX11/DX12, D3D12-only Intel XeLL) | [phase-17-low-latency-framework-research.md](phase-17-low-latency-framework-research.md) | `Implemented & Unit-Tested (17.1–17.5; in-game HW checks pending)` |
| **18** | Neural Rendering (`DLSS-NR`) & G-Buffer Reconstruction (`18.1`–`18.3`) | [phase-18-nvidia-dlss-rr-research.md](phase-18-nvidia-dlss-rr-research.md) | `Implemented & Unit-Tested (18.1–18.3; awaiting live in-game verification; DLSS-RR rejected)` |
| **19** | Third-Party Mod & Ecosystem Compatibility (`19.1`–`19.4`: `[Proxy] ChainDxgiDll` shipped; cooperative `ChainD3D11Dll`, EDHM Tier-1/`VIS-04`, `ReShadeDisableLoadingCheck`, `nvapi64.dll` isolation, FG/Phase 17 & Linux/Proton coexistence) | [phase-19-mod-compatibility-research.md](phase-19-mod-compatibility-research.md) | `Partial (DXGI chaining implemented)` |

All technical assertions in these documents follow `AGENTS.md` and `PLAN.md` classification tags:
* **`VERIFIED`**: Directly confirmed in EDPE's `v0.9.0` source code, RenderDoc captures, or in-game verification (`STATUS.md`).
* **`SDK-DOCUMENTED`**: Verified directly against official vendor headers or programming guides (`NVIDIA-RTX/Streamline` v2.14.16, `NVIDIA/DLSS`, `GPUOpen-LibrariesAndSDKs/FidelityFX-SDK`, `GPUOpen-LibrariesAndSDKs/AntiLag2-SDK`, `intel/xess`).
* **`REFERENCE-CODE`**: Verified by inspecting public open-source implementations (`Siegfried-Origin/EDAA`, `optiscaler/OptiScaler`, `optiscaler/fakenvapi`, `characterecho-sean/edvr-unofficial-patch`).
* **`EXPERIMENTAL` / `MEASURED`**: Proposed EDPE designs and metrics requiring standalone harness + in-game validation before production adoption.
* **`UNVERIFIED / NDA-GATED`**: Announced vendor capabilities lacking public SDK headers, guides, or redistribution-authorized runtimes.

---

## 2. Verified EDPE `v0.9.0` Baseline Entering Phases 17–19

EDPE already satisfies the foundational prerequisites mandated by `AGENTS.md` before entering D3D12 interop, XeSS, Low Latency, or Frame Generation:

1. **`VERIFIED` Scene & Temporal Inputs (`src/temporal_inputs.h`, `src/context_census.cpp`):**
   * Reversed-Z scene depth `DSV #2` (`DXGI_FORMAT_R32G8X24_TYPELESS`, $B=0.025$, clear `0.0`).
   * Primary 3D camera matrices parsed once per frame via `SceneCbLayout` from 5360-byte (Elite 4.5.x builds `337337` / `337574` / `337764`) or legacy 5376-byte (`<= 4.4`) `cb1` (`src/elite_camera.h`) with Halton `(2,3)` subpixel jitter injection.
   * Current-to-previous render-pixel motion vectors in `DXGI_FORMAT_R16G16_FLOAT` (`motionJittered = false`, `motionIsLowRes = true`), including analytical rotational skybox motion.
2. **`VERIFIED` Native-Resolution HUD & World Separation (`src/ui_layer.h`, `src/ui_layer.cpp`):**
   * `s_clean_hdr_scene_texture` captures the pre-HUD linear world (`R11G11B10_FLOAT`) and `UiLayer` redirects cockpit HUD draws into `hdrLayerTex_` (`R16G16B16A16_FLOAT`), `ldrLayerTex_` (`R8G8B8A8_UNORM`), and `multLayerTex_` (`R8G8B8A8_UNORM`), compositing via `UiLayer::composite` / `UiLayer::compositeToRtv`.
   * **Strategic Implication:** Unlike middleware injectors such as `OptiScaler` that must heuristically guess where the HUD was drawn (`HUDFix`), EDPE **already owns a true HUD-less reconstructed world surface and separated UI overlay layers**, directly satisfying the hardest prerequisite for both AMD FSR FG (Phase 14) and NVIDIA DLSS-G (Phase 15).
3. **`VERIFIED` Multi-Backend Upscaler Boundary (`src/upscaler_backend.h`):**
   * `IUpscalerBackend` isolates NVIDIA NGX (`NvidiaUpscalerBackend`), AMD FSR 3.1.2 / 4.1.2 (`AmdUpscalerBackend` / `Fsr4Engine`), Intel XeSS 3.0.2 (`IntelXessEngine`), DittoSR 0.7.0 (`DittoSrPass`), and Native TAA / TAAv2 (`TaaUpscalerBackend`) behind `UpscalerManager`, with fail-open fallback and async timestamp queries.
4. **`VERIFIED` Hooking & Input Safety (`src/dxgi_proxy.cpp`, `src/d3d11_proxy.cpp`, `src/vtable_hook.h`, `src/system_dll.h`, `src/dxgi_observer.cpp`, `src/input_hook.cpp`):**
   * EDPE runs as `dxgi.dll`, bypasses redirected `d3d11.dll` (e.g., EDHM/3Dmigoto) via `LoadSystemDll` (`src/system_dll.h#L9-L26`), `chooseSystemD3D11` (`src/vtable_hook.h#L45-L72`), and `resolveRealSystemD3D11` (`src/d3d11_proxy.cpp#L177-L193`), and isolates `WndProc` and `DirectInput8` when the Dear ImGui menu (`F5`) is active.

---

## 3. Cross-Phase Dependency Graph & Recommended Execution Order

```mermaid
flowchart TD
    V09["EDPE v0.9.0 Shipped Baseline (Phases 0-16)<br/>D3D11 SR (DLSS/FSR3/Ditto/TAAv2) + D3D11D3D12Bridge (FSR4/XeSS3/FSR-FG/DLSS-G) + UiLayer"] --> P17["Phase 17 (17.1-17.5): Low-Latency, Flip Model & Pacing<br/>PRES-01, PLAT-03, VRR Auto-Cap, NVAPI Reflex, Anti-Lag 2, P2 XeLL"]
    V09 --> P18_1["Phase 18.1: Read-Only Cobra G-Buffer & DXBC Audit (RTV0..3)"]
    V09 --> P19["Phase 19 (19.1-19.4): Cooperative d3d11.dll, EDHM Tier-1/VIS-04 & ReShade"]

    P18_1 --> P18_2["Phase 18.2: Cross-Vendor Native D3D11 G-Buffer<br/>18.2a Reactive/Specular Masking + 18.2b Specular AA Gate"]
    P18_1 --> P18_3["Phase 18.3: NVIDIA DLSS-NR (sl.dlss_nr)<br/>User-Staged Community Libs / Official SDK (DLSS-RR rejected)"]
```

### Recommended Milestone Order (Minimal Risk, Highest Immediate User Value)

| Step | Phase Scope | Rationale |
|:---:|:---|:---|
| **1** | **Phase 17A** (Standalone D3D11 Reflex + Anti-Lag 2 DX11) | Requires **zero** D3D12 interop; immediately slashes HOTAS/mouse latency in GPU-bound stations/planets and establishes `ILatencyBackend` + frame-marker hooks required *before* FG (`AGENTS.md`). Note: `Intel XeLL` (`libxell.dll`) is D3D12-only and deferred to **Phase 17B**. |
| **2** | **Phase 19** (`19.1`–`19.4`: Proxy Chaining + Cooperative `d3d11.dll` + EDHM HUD Fallback) | Adds cooperative `ChainD3D11Dll` forwarding, hardens `UiLayer`'s 28 `(vsHash, psHash)` pairs against EDHM pixel-shader overrides, isolates `nvapi64.dll` for Phase 17.3 Reflex, and coordinates ReShade / Special K / RTSS / Linux `vkBasalt` across `No-FG` and `D3D12ProxyPresenter` FG. |
| **3** | **Phase 13A + Phase 16** (Compute D3D11↔D3D12 Bridge + Intel XeSS) | Validates zero-copy NT Shared Handles + `ID3D11Fence`/`ID3D12Fence` synchronization **without** touching DXGI swapchain ownership yet (proven in Elite by `Siegfried-Origin/EDAA`). Delivers Intel XeSS (both native Arc `libxess_dx11.dll` and cross-vendor `libxess.dll` DP4a). |
| **4** | **Phase 18** (`18.1`–`18.3` DLSS-NR & G-Buffer Reconstruction) | Audits Cobra `RTV0..3` DXBC (`18.1`), ships cross-vendor native D3D11 G-Buffer reactive/specular masking & evaluates pre-lighting Geometric Specular AA (`18.2`), and prepares `GBufferFrameInputs` for NVIDIA DLSS-NR (`sl.dlss_nr`, initially loaded from user-staged community repositories/libraries until official public SDK ships; DLSS-RR rejected). |
| **5** | **Phase 13B** (D3D12 Flip-Model Proxy Swapchain) | Isolates and measures the hardest piece of D3D11 FG: presenting a D3D12 Flip-model swapchain for a D3D11 game (`OptiScaler` `Dx11wDx12SC` pattern), measuring copy cost, resize stability, and HDR/tearing pacing *before* loading FG DLLs. |
| **6** | **Phase 14** (AMD FSR Frame Generation via `ffx_api`) | Prototype cross-vendor FG (works on RTX/GTX/RDNA/Arc with FSR 3.1.6 and RDNA4 ML FG with FSR 4.0) using EDPE's clean `s_clean_hdr_scene_texture`, 3-layer `UiLayer` (`packedUiColorAndAlpha` or `presentCallback`), and `ffx_antilag2_dx12.h`. |
| **7** | **Phase 15** (NVIDIA Streamline `sl.dlss_g` + `sl.reflex`) | Integrate Streamline v2.14+ using **`sl::PreferenceFlags::eUseManualHooking`** (`slUpgradeInterface` / `slGetNativeInterface`) so EDPE's `dxgi.dll` proxy avoids fighting `sl.interposer.dll`, adding capability-driven 2x/3x/4x & Dynamic MFG. |

---

## 4. Target Backend-Neutral Extensions (for Future `src/` Implementation)

Per `AGENTS.md` and `PLAN.md` §2, Elite-specific observation remains strictly isolated from vendor backends:

```cpp
// Current src/temporal_inputs.h (master, Phases 7-16 shipped)
enum class UpscalerBackend : uint32_t {
    None = 0,
    NvidiaDlss = 1,
    AmdFsr = 2,             // FSR 3.1.2 (D3D11) / FSR 4.1.2 (D3D12 bridge)
    Taa = 3,                // Modded TAA (EDPE TAAv2 multi-pass pipeline)
    BasicTaa = 4,           // Classic single-pass TAA
    DittoSr = 5,            // DittoSR 0.7.0 (native D3D11 SM 5.0)
    IntelXess = 6           // Intel XeSS 3.0.2 (D3D12 bridge, XMX / DP4a)
};

// Independent Frame Generation contract (Phases 14 & 15, PLAN.md §2)
enum class FrameGenerationBackend : uint32_t {
    Off = 0,
    AmdFsrFg = 1,           // Phase 14 (ffx_api FSR 3.1 / 4 FG)
    NvidiaDlssG = 2         // Phase 15 (Streamline sl.dlss_g)
};

struct FrameGenerationInputs {
    // Shared D3D12 handles (bridged from EDPE D3D11 via Phase 13 NT handles)
    ID3D12Resource* hudlessColor = nullptr;         // Reconstructed world BEFORE UiCompositePass
    ID3D12Resource* finalBackbuffer = nullptr;      // Post-UI composited backbuffer (fallback/reference)

    // Option A (DLSS-G kBufferTypeUIColorAndAlpha & FSR RegisterUiResourceDX12):
    // Packed on D3D11 from hdrLayerTex_ + ldrLayerTex_ + multLayerTex_ via packPremultipliedUiForFgCs:
    ID3D12Resource* packedUiColorAndAlpha = nullptr; // Native-res premul R8G8B8A8_UNORM

    // Option B (FSR presentCallback exact 3-layer D3D12 port of kUiLayerCompositePsHlsl):
    ID3D12Resource* uiHdrLayer = nullptr;           // hdrLayerTex_ (R16G16B16A16_FLOAT, .a = transmittance)
    ID3D12Resource* uiLdrLayer = nullptr;           // ldrLayerTex_ (R8G8B8A8_UNORM)
    ID3D12Resource* uiMultLayer = nullptr;          // multLayerTex_ (R8G8B8A8_UNORM, panel backdrop darkening)

    ID3D12Resource* depth = nullptr;                // Reversed-Z depth (R32_FLOAT copy from DSV #2)
    ID3D12Resource* motionVectors = nullptr;        // Current->prev render-pixel MVs (R16G16_FLOAT)

    uint32_t renderWidth = 0;
    uint32_t renderHeight = 0;
    uint32_t outputWidth = 0;
    uint32_t outputHeight = 0;

    float jitterX = 0.0f;
    float jitterY = 0.0f;
    float frameTimeMs = 0.0f;
    uint64_t frameIndex = 0;                        // Monotonic +1; jump or reset=true resets FG
    bool reset = false;
    bool isHdr = false;

    CameraProjection cameraNow{};
    float viewSpaceToMeters = 1.0f;
};

// Independent Low-Latency contract (Phase 17.1-17.5; authoritative spec in docs/phase-17-low-latency-framework-research.md)
enum class LatencyBackendKind : uint32_t {
    None = 0,
    NvidiaReflexD3D11 = 1,      // Phase 17.3 (nvapi64.dll)
    NvidiaStreamlineReflex = 2, // Phase 17.4 (delegated to NvidiaStreamlineFgBackend)
    AmdAntiLag2D3D11 = 3,       // Phase 17.3 (ffx_antilag2_dx11.h -> atidxx64.dll)
    AmdAntiLag2D3D12 = 4,       // Phase 17.4 (ffx_antilag2_dx12.h -> amdxc64.dll)
    IntelXeLLD3D12 = 5          // Phase 17.5 / P2 Research (libxell.dll, D3D12-only)
};

enum class LatencyMode : uint32_t {
    Off = 0,
    On = 1,
    OnBoost = 2
};
```

---

## 5. Open-Source Reference & Licensing Matrix

Per `AGENTS.md` ("Licensing: inspect the license, record provenance, do not redistribute proprietary SDK material contrary to license terms"):

| Reference / SDK | License | Redistribution / Integration Guidance for EDPE |
|:---|:---|:---|
| `NVIDIA-RTX/Streamline` headers/docs (`v2.14.16`) | MIT (integration headers/samples); **NVIDIA Proprietary** (`sl.*.dll`) | Headers (`sl.h`, `sl_dlss_g.h`, `sl_reflex.h`, `sl_dlss_d.h`) are MIT. Runtime `sl.*.dll` binaries follow NVIDIA Streamline license & must be verified via `sl::security::verifyEmbeddedSignature` or user-staged. |
| `NVIDIA/DLSS` (`nvngx_dlss.dll`) & Community NR Libs | NVIDIA RTX SDKs Proprietary / External | Retain EDPE's dedicated NGX Project ID `48d353f3-d07b-4048-876b-09f8622f5a27`. Never reuse EDVR's Project ID. Never bundle proprietary or community-sourced NR DLLs in git/releases — load only as user-staged external libraries with fail-open. |
| `GPUOpen-LibrariesAndSDKs/FidelityFX-SDK` (`2.4.0`) | **MIT** (samples/headers); **AMD Binary-Only** (`amd_fidelityfx_*_dx12.dll`) | Headers/samples are MIT; pre-built signed ML provider DLLs (`amd_fidelityfx_upscaler_dx12.dll`, `amd_fidelityfx_denoiser_dx12.dll`) carry an AMD binary-only, no-reverse-engineering redistribution license. Preserve AMD copyright notice. |
| `NVIDIA-RTX/NRD` (`REBLUR`/`RELAX`/`SIGMA`) | **NVIDIA RTX SDKs Proprietary** | Proprietary SDK license (not MIT/Apache); rejected for Phase 18 due to pre-lighting demodulated signal mismatch with Cobra. |
| `GPUOpen-LibrariesAndSDKs/AntiLag2-SDK` | **MIT** | Header-only (`ffx_antilag2_dx11.h`, `ffx_antilag2_dx12.h`), zero extra binary dependencies; talks to `atidxx64.dll` / `amdxc64.dll` in driver. |
| `intel/xess` (`v3.0.2`) | **MIT** (C headers); **Intel Simplified Software License** (`libxess.dll`, `libxess_dx11.dll`) | Delay-load DLLs cleanly (`__HrLoadAllImportsForDll` / `LoadLibraryExW`) so missing runtime DLLs fail open without breaking startup. |
| [`Siegfried-Origin/EDAA`](https://github.com/Siegfried-Origin/EDAA) | **MIT** | Open-source Elite Dangerous ReShade addon on GitHub with verified D3D11↔D3D12 XeSS bridge ([`addon/src/xess.cpp`](https://github.com/Siegfried-Origin/EDAA/blob/master/addon/src/xess.cpp)) and Elite HUD/shadow discoveries. Safe to study and adapt with MIT attribution. |
| `optiscaler/fakenvapi` | **MIT** | Reference for NVAPI↔Anti-Lag 2 / XeLL / LatencyFlex marker mapping and FG frame-type swapchain private data. |
| `optiscaler/OptiScaler` | **GPL-3.0** | **Reference study only — DO NOT copy source code verbatim** into a permissive/non-GPL target without relicensing the project under GPL-3.0. Study architectural behaviors (`Dx11wDx12SC`, `LoadReShade`, `ManualHooking` interactions, known driver pitfalls). |
| `characterecho-sean/edvr-unofficial-patch` | **GPL-3.0** | Reference study only (`docs/third-party/EDVR-LICENSE.txt`). Already referenced for `LoadLibraryExW` EDHM recursive trap (`src/system_dll.h`, `docs/phase-19-mod-compatibility-research.md`). |
| `crosire/reshade` & `bo3b/3Dmigoto` (`EDHM`) | BSD-3-Clause (ReShade), MIT/GPL-mixed (`3Dmigoto`) | Interoperate via documented environment variables (`RESHADE_DISABLE_LOADING_CHECK`), DLL proxy chaining, and shader/RTV state hygiene rather than binary coupling. |
